"""Score CC001 to CC009 on paired defects and controls, with AddressSanitizer as the oracle.

Builds and runs only the curated pairs listed in memory_pairs.json.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from corpora import ROOT

FLAGS = ["-std=c++20", "-w"]
OPTIONS = "detect_leaks=1:alloc_dealloc_mismatch=1:detect_stack_use_after_scope=1:symbolize=0"
SIGNATURES = {"CC001": rb"use-after-(free|scope|return)|dynamic-stack|use-after-poison",
              "CC003": rb"attempting double-free", "CC004": rb"attempting free on address",
              "CC005": rb"alloc-dealloc-mismatch", "CC006": rb"detected memory leaks",
              "CC009": rb"(stack|heap|global)-buffer-(over|under)flow|dynamic-stack-buffer-overflow"
                       rb"|param-overlap|negative-size-param"}
WORKERS = max(1, (os.cpu_count() or 2) * 2 // 3)
# Clearing old stack contents lets the leak check see a pointer that was dropped.
DRIVER = """
#include <cstring>
#include <sanitizer/lsan_interface.h>
__attribute__((noinline, no_sanitize("address"))) void Wipe()
{ volatile char block[65536]; for (unsigned i = 0; i < sizeof block; ++i) block[i] = 0; }
__attribute__((noinline)) void Call(void (*f)()) { f(); }
int main(int, char **argv) { switch (std::atoi(argv[1])) {
"""


def functions(sample):
    """Return {name: (rule or '', body)} with the defect of each pair first."""
    rows = {}
    for case in sample["cases"]:
        for variant, rule in (("Bad", case["rule"]), ("Good", "")):
            name = case["name"] + variant
            if name in rows:
                raise ValueError(f"duplicate pair {name}")
            rows[name] = rule, case[variant.lower()]
    return rows


def write(path, prelude, rows, main=""):
    """Write one source file and return {name: (first line, last line)}."""
    lines = prelude.splitlines()
    spans = {}
    for name, (_, body) in rows.items():
        function = f"void {name}()\n{{\n{body}\n}}".splitlines()
        spans[name] = len(lines) + 1, len(lines) + len(function)
        lines += function
    path.write_text("\n".join([*lines, main]) + "\n")
    return spans


def analyze(binary, source):
    result = subprocess.run([binary, "--json", source, "--", *FLAGS], capture_output=True,
                            text=True, timeout=60)
    if result.returncode not in (0, 1):
        raise ValueError(f"analyzer exit {result.returncode}: {result.stderr[:500]}")
    return json.loads(result.stdout)


def place(bug):
    return int(bug["at"].rsplit(":", 2)[1])


def verdict(entry, found, rule):
    found = sorted(found)
    if not rule:
        outcome = "false alarm" if found else "clean" if entry["status"] == "complete" else "unproven control"
    elif rule in found:
        outcome = "hit"
    elif found:
        outcome = "other rule"
    else:
        outcome = "silent miss" if entry["status"] == "complete" else "unsupported defect"
    return dict(outcome=outcome, rules=found, status=entry["status"], reasons=entry["reasons"])


def judge(pool, binary, folder, prelude, rows):
    """Analyze every function together, then alone where a shared helper hides the culprit."""
    first = len(prelude.splitlines()) + 1
    source = folder / "all.cpp"
    spans = write(source, prelude, rows)
    write(folder / "prelude.cpp", prelude, {})
    reports = [pool.submit(analyze, binary, path) for path in (source, folder / "prelude.cpp")]
    report, alone = (job.result() for job in reports)
    entries = {row["name"]: row for row in report["functions"]}
    shared = {(bug["rule"], place(bug)) for bug in alone["findings"]}
    helpers = {(bug["rule"], place(bug)) for bug in report["findings"] if place(bug) < first} - shared
    found = {name: {bug["rule"] for bug in report["findings"] if start <= place(bug) <= end}
             for name, (start, end) in spans.items()}
    unclear = [name for name, (rule, _) in rows.items() if helpers and (not rule or rule not in found[name])]
    jobs = {}
    for name in unclear:
        path = folder / f"{name}.cpp"
        write(path, prelude, {name: rows[name]})
        jobs[name] = pool.submit(analyze, binary, path)
    for name, job in jobs.items():
        found[name] = {bug["rule"] for bug in job.result()["findings"]
                       if (bug["rule"], place(bug)) not in shared}
    return {name: verdict(entries[name], found[name], rule) for name, (rule, _) in rows.items()}


def sanitize(compiler, folder, prelude, rows):
    source, program = folder / "oracle.cpp", folder / "oracle"
    cases = "".join(f"case {i}: Call({name}); break;\n" for i, name in enumerate(rows))
    write(source, "#include <cstdlib>\n" + prelude, rows, DRIVER + cases + "} Wipe(); }")
    subprocess.run([compiler, *FLAGS, "-O0", "-g", "-fno-omit-frame-pointer", "-fsanitize=address",
                    source, "-o", program], check=True, timeout=180)

    def run(number, name):
        rule = rows[name][0]
        # A frame kept for use-after-return checks still holds the leaked pointer.
        options = OPTIONS + f":detect_stack_use_after_return={int(rule != 'CC006')}"
        result = subprocess.run([program, str(number)], capture_output=True, timeout=30,
                                stdin=subprocess.DEVNULL, env=dict(os.environ, ASAN_OPTIONS=options))
        if rule:
            return bool(result.returncode and re.search(SIGNATURES[rule], result.stderr))
        return not result.returncode and not result.stderr
    with ThreadPoolExecutor(WORKERS) as pool:
        jobs = {name: pool.submit(run, i, name) for i, name in enumerate(rows)}
        return [name for name, job in jobs.items() if not job.result()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, nargs="+", default=[ROOT / "build/cppcatch"],
                        help="analyzer builds to score on the same source")
    parser.add_argument("--pairs", type=Path, default=Path(__file__).with_suffix(".json"))
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--no-oracle", action="store_true", help="skip AddressSanitizer")
    parser.add_argument("--quiet", action="store_true", help="print totals without function names")
    parser.add_argument("--minimum-hits", type=int, default=0, help="fail a sample with fewer hits")
    parser.add_argument("--output", type=Path, default=ROOT / "build/memory-pairs.json")
    args = parser.parse_args()
    result = {}
    failed = False
    for sample, content in json.loads(args.pairs.read_text()).items():
        rows = functions(content)
        with tempfile.TemporaryDirectory() as temp, ThreadPoolExecutor(WORKERS) as pool:
            folder = Path(temp).resolve()
            mismatches = [] if args.no_oracle else sanitize(args.compiler, folder, content["prelude"], rows)
            failed |= bool(mismatches)
            print(sample, len(rows), "functions, oracle mismatches", mismatches)
            for binary in args.binary:
                verdicts = judge(pool, binary.resolve(), folder, content["prelude"], rows)
                counts = Counter(row["outcome"] for row in verdicts.values())
                result.setdefault(sample, {})[str(binary)] = dict(counts=dict(counts), functions=verdicts)
                failed |= bool(counts["false alarm"] or counts["hit"] < args.minimum_hits)
                print(" ", binary.name, dict(sorted(counts.items())))
                rules = Counter(rows[name][0] for name, row in verdicts.items() if row["outcome"] == "hit")
                total = Counter(rule for rule, _ in rows.values() if rule)
                print("   ", ", ".join(f"{rule} {rules[rule]}/{total[rule]}" for rule in sorted(total)))
                if not args.quiet:
                    for name, row in verdicts.items():
                        if row["outcome"] not in ("hit", "clean", "unproven control"):
                            print("   ", row["outcome"], name, row["rules"], row["reasons"])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
