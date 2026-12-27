"""Score CC010 on paired overlaps and controls, with ThreadSanitizer as the oracle.

Builds and runs only the curated pairs listed in race_pairs.json.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile

from corpora import ROOT

FLAGS = ["-std=c++20", "-pthread", "-w"]
RACE = b"ThreadSanitizer: data race"


def generate(sample):
    """Return the source and {function: (first line, last line, racy)}."""
    lines = sample["prelude"].splitlines()
    entries = {}
    for case in sample["cases"]:
        start = f"std::thread worker([&]{{{case['worker']}}});"
        join = "worker.join();"
        variants = {"Overlap": [start, case["racing"], join], "Joined": [start, join, case["racing"]]}
        if "distinct" in case:
            variants["Distinct"] = [start, case["distinct"], join]
        for variant, body in variants.items():
            name = case["name"] + variant
            if name in entries:
                raise ValueError(f"duplicate pair {name}")
            function = "\n".join([f"void {name}()", "{", case["setup"], *body, "}"]).splitlines()
            entries[name] = len(lines) + 1, len(lines) + len(function), variant == "Overlap"
            lines += function
    lines += ["#include <cstdlib>", "int main(int, char **argv) { switch (std::atoi(argv[1])) {"]
    lines += [f"case {i}: {name}(); break;" for i, name in enumerate(entries)] + ["} }"]
    return "\n".join(lines) + "\n", entries


def analyze(binary, source):
    command = [binary, "--json", source, "--", *FLAGS]
    reports = []
    for _ in range(2):
        result = subprocess.run(command, capture_output=True, text=True, timeout=90)
        if result.returncode not in (0, 1):
            raise ValueError(f"analyzer exit {result.returncode}: {result.stderr[:500]}")
        reports.append(json.loads(result.stdout))
    if reports[0] != reports[1]:
        raise ValueError("nondeterministic report")
    return reports[0]


def sanitize(compiler, source, entries, attempts):
    program = source.with_suffix(".tsan")
    subprocess.run([compiler, *FLAGS, "-O0", "-g", "-fsanitize=thread", source, "-o", program],
                   check=True, timeout=180)

    def attempt(name, number):
        result = subprocess.run([program, str(number)], capture_output=True, timeout=30,
                                env=dict(os.environ, TSAN_OPTIONS="symbolize=0"))
        if RACE in result.stderr:
            return 1
        if result.returncode or result.stderr:
            raise ValueError(f"{name} failed without a race: {result.stderr[:300]}")
        return 0

    # A few at a time, so that both threads of each program still get a core.
    with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) // 4)) as pool:
        runs = {name: [pool.submit(attempt, name, i) for _ in range(attempts)]
                for i, name in enumerate(entries)}
        return {name: sum(run.result() for run in batch) for name, batch in runs.items()}


def score(report, source, entries, runtime):
    coverage = {row["name"]: row for row in report["race_coverage"]}
    found = [int(line) for path, line, _ in (bug["at"].rsplit(":", 2) for bug in report["findings"]
             if bug["rule"] == "CC010") if Path(path) == source]
    rows = {}
    for name, (start, end, racy) in entries.items():
        entry = coverage.get(name, {"status": "absent", "reason": ""})
        hit = any(start <= line <= end for line in found)
        if hit:
            outcome = "hit" if racy else "false alarm"
        elif entry["status"] == "checked":
            outcome = "silent miss" if racy else "clean"
        else:
            outcome = "unsupported race" if racy else "unsupported control"
        rows[name] = dict(outcome=outcome, reason=entry["reason"])
        if runtime:
            rows[name]["tsan"] = runtime[name]
            if racy != bool(runtime[name]):
                rows[name]["oracle_mismatch"] = True
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, nargs="+", default=[ROOT / "build/cppcatch"],
                        help="analyzer builds to score on the same source")
    parser.add_argument("--pairs", type=Path, default=Path(__file__).with_suffix(".json"))
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--attempts", type=int, default=3, help="TSan runs per function, 0 skips it")
    parser.add_argument("--output", type=Path, default=ROOT / "build/race-pairs.json")
    args = parser.parse_args()
    result = {}
    failed = False
    with tempfile.TemporaryDirectory() as folder:
        for sample, content in json.loads(args.pairs.read_text()).items():
            text, entries = generate(content)
            source = Path(folder).resolve() / (sample + ".cpp")
            source.write_text(text)
            runtime = sanitize(args.compiler, source, entries, args.attempts) if args.attempts else {}
            for binary in args.binary:
                rows = score(analyze(binary.resolve(), source), source, entries, runtime)
                counts = Counter(row["outcome"] for row in rows.values())
                mismatches = [name for name, row in rows.items() if "oracle_mismatch" in row]
                result.setdefault(sample, {})[str(binary)] = dict(counts=dict(counts), functions=rows)
                failed |= bool(mismatches or counts["false alarm"] or counts["silent miss"])
                print(sample, binary.name, dict(sorted(counts.items())), "oracle mismatches", mismatches)
                reasons = Counter(row["reason"] for row in rows.values()
                                  if row["outcome"] == "unsupported race")
                print("  unsupported races", dict(reasons.most_common()))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
