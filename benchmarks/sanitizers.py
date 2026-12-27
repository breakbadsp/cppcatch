"""Opt-in runtime corroboration of curated CppCatch test cases only."""
import argparse
import re
from pathlib import Path
import subprocess
import tempfile

from corpora import fixtures
from run import measure


def check(group, sanitizer, rule, signature, compiler, binary, directory):
    case, = fixtures(group)
    row = measure(binary, case, 1, 30)
    if "error" in row:
        raise RuntimeError(row["error"])
    # Only no-argument, fully modelled examples. Never execute an input project.
    selected = [x for x in row["labels"] if x["want"] in (rule, "ok") and "()" in x["name"]]
    if {x["want"] for x in selected} != {rule, "ok"}:
        raise RuntimeError(f"{group} requires positive and safe cases")
    source = directory / (group + ".cpp")
    program = directory / group
    driver = ['#include <cstdlib>', f'#include "{case.source}"']
    if group == "bounds":
        driver.append("void SetIndex(int &i) { i = 0; }")
    if group == "races":
        driver.append("void UnknownSync() {}")
    driver.append("int main(int argc, char **argv) { switch (std::atoi(argv[1])) {")
    for i, label in enumerate(selected):
        function = label["name"].split("()")[0].split()[-1]
        if function == "SharedCounter::Separate":
            function = "counter.Separate"  # Exercise the alias of this and the global.
        driver.append(f"case {i}: {function}(); break;")
    driver.append("} }")
    source.write_text("\n".join(driver))
    subprocess.run([compiler, "-O0", "-g", "-std=c++20", "-pthread", "-w",
                    "-fno-omit-frame-pointer", "-fsanitize=" + sanitizer, source, "-o", program],
                   check=True, timeout=90)
    failures = []
    for i, label in enumerate(selected):
        bad = label["want"] == rule
        # A single schedule can miss a race. Retry only silent positive TSan probes.
        attempts = 5 if bad and sanitizer == "thread" else 1
        for attempt in range(1, attempts + 1):
            result = subprocess.run([program, str(i)], text=True, capture_output=True, timeout=15)
            if result.returncode or result.stderr.strip():
                break
        if attempt > 1:
            print(label["name"], "TSan attempts", attempt)
        static_ok = label["status"] == "complete" and label["observed"] == ([rule] if bad else [])
        runtime_ok = (result.returncode != 0 and re.search(signature, result.stderr) if bad
                      else result.returncode == 0 and not result.stderr.strip())
        if not (static_ok and runtime_ok):
            failures.append(label["name"])
            print(label["name"], label["observed"], result.returncode, result.stderr[:240])
    print(group, len(selected) - len(failures), "of", len(selected), "matched both checks")
    return len(failures)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--binary", type=Path, default=Path(__file__).resolve().parents[1]/"build/cppcatch")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        common = args.compiler, args.binary.resolve(), Path(folder)
        failed = check("bounds", "address", "CC009", "AddressSanitizer: [a-z-]+-buffer-(over|under)flow", *common)
        failed += check("races", "thread", "CC010", "ThreadSanitizer: data race", *common)
    raise SystemExit(int(bool(failed)))
