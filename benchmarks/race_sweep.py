"""Compare CC010 with ThreadSanitizer on every combination of a few ways to share an int.

Each generated function crosses one storage class, one way to name the object, one
capture list, one worker access and one overlapping parent access. Only these
generated programs are built and run.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from corpora import ROOT
from race_pairs import FLAGS, RACE

PRELUDE = """#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
struct S { int x{}; int y{}; int a[2]{}; };
void Set(int &v) { v = 1; }
void Read(const int &v) { int c = v; }
void Via(int *p) { ++*p; }
void Val(int v) { int &r = v; ++r; }
void Nest(int &v) { Set(v); int l = v; int &k = l; ++k; }
"""
# {T} is the target, {E} the worker's expression for it, {N} the captured name.
STORAGE = {"local": ("int o{};", "o"), "static": ("static int o;", "o"), "global": ("", "G{n}"),
           "field": ("S s;", "s.x"), "static field": ("static S s;", "s.x"),
           "global field": ("", "GS{n}.x"), "element": ("int a[2]{};", "a[1]"),
           "static element": ("static int a[2];", "a[1]")}
NAMES = {"direct": ("", "{T}", ""), "reference": ("int &r = {T};", "r", "r"),
         "const reference": ("const int &r = {T};", "r", "r"),
         "second reference": ("int &q = {T}; int &r = q;", "r", "r"),
         "pointer": ("int *p = &{T};", "*p", "p"), "const pointer": ("int *const p = &{T};", "*p", "p")}
CAPTURES = ["&", "=", "{N}", "&{N}", "=, &{N}", "&, {N}"]
WRITES = ["++{E};", "Set({E});", "int &k = {E}; ++k;", "Nest({E});", "Via(&{E});"]
READS = ["int c = {E};", "Read({E});", "const int &k = {E}; int c = k;", "Val({E});",
         "int l = {E}; int &k = l; ++k;"]
PARENT = ["++{T};", "int c = {T};"]

PARTS = 8


def candidates():
    for storage, name, capture, worker, parent in itertools.product(STORAGE, NAMES, CAPTURES,
                                                                    WRITES + READS, PARENT):
        declaration, target = STORAGE[storage]
        binding, expression, captured = NAMES[name]
        if not captured and "{N}" in capture:
            continue  # There is no separate name to capture.
        if name == "const reference" and worker in WRITES:
            continue  # Does not compile.
        body = (f"{declaration} {binding} std::thread w([{capture}]() mutable {{ {worker} }}); "
                f"{parent} w.join();")
        body = body.replace("{E}", expression).replace("{N}", captured).replace("{T}", target)
        yield f"{storage}, {name}, [{capture}], {worker} {parent}", body


def write(source, bodies):
    lines = PRELUDE.splitlines()
    first = len(lines) + 1
    lines += [f"int G{n}; S GS{n}; void F{n}() {{ {body} }}".replace("{n}", str(n))
              for n, body in enumerate(bodies)]
    table = ", ".join(f"F{n}" for n in range(len(bodies)))
    # TSan misses races on stack slots that an earlier case used, so each case gets a fresh child.
    lines += [f"void (*const kCases[])() = {{{table}}};",
              "int main(int, char **argv) {",
              "for (int n = std::atoi(argv[1]); n < std::atoi(argv[2]); ++n) {",
              'std::fprintf(stderr, "#%d\\n", n);',
              "if (const auto child = fork(); child == 0) { kCases[n](); _exit(0); }",
              "else if (child < 0 || waitpid(child, nullptr, 0) != child) { return 2; } } }"]
    source.write_text("\n".join(lines) + "\n")
    return first


def racy(program, start, end):
    result = subprocess.run([program, str(start), str(end)], capture_output=True, timeout=300,
                            env=dict(os.environ, TSAN_OPTIONS="symbolize=0"))
    if result.returncode:
        raise ValueError(f"sweep program failed: {result.stderr[-300:]}")
    current, found = -1, set()
    for line in result.stderr.splitlines():
        if re.fullmatch(rb"#\d+", line):
            current = int(line[1:])
        elif RACE in line:
            found.add(current)
    return found


def verdicts(binary, source, first, count):
    result = subprocess.run([binary.resolve(), "--json", source, "--", *FLAGS],
                            capture_output=True, text=True, timeout=300)
    if result.returncode not in (0, 1):
        raise ValueError(f"analyzer exit {result.returncode}: {result.stderr[:500]}")
    report = json.loads(result.stdout)
    status = {int(row["at"].rsplit(":", 2)[1]): row["status"] for row in report["race_coverage"]}
    found = {int(bug["at"].rsplit(":", 2)[1]) for bug in report["findings"] if bug["rule"] == "CC010"}
    return ["hit" if n in found else status.get(n, "absent") for n in range(first, first + count)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, nargs="+", default=[ROOT / "build/cppcatch"])
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--retries", type=int, default=200,
                        help="extra TSan runs for each finding that TSan has not confirmed")
    args = parser.parse_args()
    failed = False
    cases = list(candidates())
    # Compiling dominates, because every lambda instantiates std::thread again.
    size = -(-len(cases) // PARTS)
    parts = [range(start, min(start + size, len(cases))) for start in range(0, len(cases), size)]
    with tempfile.TemporaryDirectory() as folder:
        sources = [Path(folder).resolve() / f"sweep{i}.cpp" for i in range(len(parts))]
        first = [write(source, [cases[n][1] for n in part]) for source, part in zip(sources, parts)]
        programs = [source.with_suffix(".tsan") for source in sources]
        with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) * 2 // 3)) as pool:
            builds = [pool.submit(subprocess.run, [args.compiler, *FLAGS, "-O0", "-fsanitize=thread",
                                                   source, "-o", program], check=True, timeout=300)
                      for source, program in zip(sources, programs)]
            pending = [[pool.submit(verdicts, binary, source, line, len(part))
                        for source, line, part in zip(sources, first, parts)] for binary in args.binary]
            for build in builds:
                build.result()
            results = [[verdict for job in jobs for verdict in job.result()] for jobs in pending]
        # Two programs at a time, so that both threads of a case have a core.
        with ThreadPoolExecutor(2) as pool:
            passes = [(part, pool.submit(racy, program, 0, len(part)))
                      for program, part in zip(programs, parts) for _ in range(3)]
            truth = {part[n] for part, job in passes for n in job.result()}
        for n in sorted({n for row in results for n, v in enumerate(row) if v == "hit"} - truth):
            part, local = divmod(n, size)
            attempts = next((i for i in range(1, args.retries + 1)
                             if racy(programs[part], local, local + 1)), 0)
            print("TSan needed", attempts or f"more than {args.retries}", "more runs for", cases[n][0])
            truth |= {n} if attempts else set()
    print(len(cases), "cases,", len(truth), "racy under TSan")
    for binary, row in zip(args.binary, results):
        counts = Counter(("race " if n in truth else "safe ") + v for n, v in enumerate(row))
        print(binary.name, dict(sorted(counts.items())))
        for n, verdict in enumerate(row):
            if (verdict == "checked") if n in truth else (verdict == "hit"):
                failed = True
                if len(args.binary) == 1:
                    print("  silent miss" if n in truth else "  false alarm", cases[n][0])
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
