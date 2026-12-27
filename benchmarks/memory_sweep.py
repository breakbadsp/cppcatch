"""Compare CC001 to CC009 with AddressSanitizer on every combination of a few memory shapes.

The lifetime group crosses an allocation, an alias, a release and a later use. The
text group crosses a destination, a source string and a copying operation. The index
group guards an unknown number before it reaches a buffer. Only these generated
programs are built and run.
"""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from corpora import ROOT

FLAGS = ["-std=c++20", "-w"]
PARTS = WORKERS = max(1, (os.cpu_count() or 2) * 2 // 3)
PRELUDE = """#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <sanitizer/lsan_interface.h>
#include <sys/wait.h>
#include <unistd.h>
struct Box { int *p; int n; };
struct Pair { int a, b; };
int *Same(int *p) { return p; }
void Delete(int *p) { delete p; }
void Clear(int *&p) { delete p; p = nullptr; }
void Give(int **p) { delete *p; *p = new int(3); }
void Read(const int *p) { int c = *p; }
"""
ALLOCATE = {
    "new": "int *p = new int(1);",
    "array": "int *p = new int[2]();",
    "malloc": "int *p = (int *)malloc(8); if (!p) return; p[0] = p[1] = 1;",
    "calloc": "int *p = (int *)calloc(2, 4); if (!p) return;",
    "nothrow": "int *p = new (std::nothrow) int(1); if (!p) return;",
    "raw": "int *p = (int *)::operator new(8); *p = 1;",
    "placed": "void *m = ::operator new(8); int *p = new (m) int(1);",
    "stack": "int o = 1; int *p = &o;",
    "placed on stack": "alignas(int) char m[8]; int *p = new (m) int(1);",
    "conditional": "int *p = nullptr; if (On()) p = new int(1); else p = new int(2);",
}
ALIAS = {
    "same": ("", "p"),
    "copy": ("int *q = p;", "q"),
    "reference": ("int *&q = p;", "q"),
    "address": ("int **h = &p;", "(*h)"),
    "member": ("Box b{p, 1};", "b.p"),
    "member copy": ("Box c{p, 1}; Box b = c;", "b.p"),
    "member assigned": ("Box b{}; b.p = p;", "b.p"),
    "nested": ("struct { int k; Box b; } n{}; n.b.p = p;", "n.b.p"),
    "heap member": ("std::unique_ptr<Box> u(new Box{p, 1}); Box *b = u.get();", "b->p"),
    "helper": ("int *q = Same(p);", "q"),
    "offset": ("int *q = p + 1; --q;", "q"),
    "element": ("int *a[2]; a[1] = p;", "a[1]"),
    "copied bytes": ("int *q; memcpy(&q, &p, sizeof q);", "q"),
}
RELEASE = ["", "delete {A};", "delete[] {A};", "free({A});", "::operator delete({A});",
           "Delete({A});", "Clear({A});", "Give(&{A});", "if (On()) delete {A};",
           "if (!On()) delete {A};", "{ std::unique_ptr<int> s({A}); }",
           "for (int i = 0; i < 1; ++i) delete {A};"]
USE = ["", "int v = *p;", "*{A} = 2;", "Read(p);", "delete p;", "p = nullptr; delete p;",
       "{A} = nullptr; delete p;", "if (On()) *p = 2;", "p = new int(5); delete p;"]
DESTINATION = {
    "stack": ("char d[8]; d[0] = 0;", ""), "zeroed": ("char d[8]{};", ""),
    "started": ('char d[8] = "ab";', ""),
    "heap": ("char *d = new char[8]; d[0] = 0;", "delete[] d;"),
    "malloc": ("char *d = (char *)malloc(8); if (!d) return; *d = '\\0';", "free(d);"),
    "calloc": ("char *d = (char *)calloc(8, 1); if (!d) return;", "free(d);"),
    "interior": ("char m[12]{}; char *d = m + 4;", ""),
}
SOURCE = {
    "literal": 'const char *s = "{X}";', "array": 'char s[] = "{X}";',
    "filled": "char s[16]; memset(s, 'A', {L}); s[{L}] = '\\0';",
    "loop": "char s[16]; for (int i = 0; i < {L}; ++i) s[i] = 'A'; s[{L}] = 0;",
    "zeroed": 'char s[16]{}; memcpy(s, "{X}", {L});',
    "duplicate": 'std::unique_ptr<char, void (*)(void *)> u(strdup("{X}"), free); char *s = u.get(); if (!s) abort();',
    "bare": "char s[{L}]; memset(s, 'A', {L});",
    "cut": "char s[16]; memset(s, 'A', 15); s[15] = 0; s[{L}] = 0;",
}
TEXT = ["strcpy(d, s);", "strncpy(d, s, 8);", "strncpy(d, s, 9);", "strncpy(d, s, strlen(s) + 1);",
        "strcat(d, s);", "strncat(d, s, 6);", "strcpy(d, s); strcat(d, \"z\");",
        "strncpy(d, s, 7); d[7] = 0; int n = strlen(d); d[n] = 'c';",
        "strncpy(d, s, 8); int n = strlen(d);", "memcpy(d, s, strlen(s) + 1);", "memcpy(d, s, 8);",
        'snprintf(d, 8, "%s", s);', 'int n = snprintf(d, 8, "%s", s); d[n] = 0;',
        'sprintf(d, "%s", s);', 'sprintf(d, "%s%d", s, 7);', 'sprintf(d, "<%s>", s);',
        "int i = 0; while (s[i]) { d[i] = s[i]; ++i; } d[i] = 0;",
        "char *w = d; const char *r = s; while ((*w = *r)) { ++w; ++r; }",
        "for (size_t i = 0; i <= strlen(s); ++i) d[i] = s[i];",
        "char *e = strdup(s); if (e) { e[strlen(s)] = 'x'; free(e); }",
        "char *e = new char[strlen(s)]; strcpy(e, s); delete[] e;",
        "char *e = new char[strlen(s) + 1]; strcpy(e, s); delete[] e;",
        "puts(s);", "strcpy(d + 4, s);", "memmove(d, d + 1, 7); strcpy(d, s);",
        "memset(d, 'q', 8); d[7] = 0; strcat(d, s);"]
LENGTHS = [3, 6, 7, 8]
GUARD = ["", "if (n < 4)", "if (n >= 0)", "if (n >= 0 && n < 4)", "if (n > 0 && n <= 4)", "if (n >= 4)",
         "if (!(n < 0 || n > 3))", "if (n < 0 || n > 3) return;", "if (n > 9) return; if (n >= 4)",
         "if (n < 0) n = 0; if (n > 3) n = 3;", "if (n == 4)", "if (n != 2) return;", "if (n) return;",
         "switch (n) { case 0: case 3: break; default: return; }", "if (n < 0) return; n %= 4;", "n &= 3;",
         "n = n < 0 ? 0 : n > 3 ? 3 : n;", "unsigned u = n; if (u >= 4) return;", "if (n > 3u) return;",
         "if (-1 >= n || 4 <= n) return;", "if ((n >= 0) && !(n >= 4))", "if (n + 1 > 4 || n < 0) return;",
         "bool ok = n >= 0 && n < 4; if (!ok) return;", "if (n < 5) return; if (n > 4)", "n = n * 0;"]
INDEX = ["a[n] = 1;", "int v = a[n];", "*(a + n) = 1;", "int *p = &a[0]; p += n; *p = 2;", "a[n - 1] = 1;",
         "for (int i = 0; i < n; ++i) a[i] = 1;", "for (int i = n; i < 4; ++i) a[i] = 1;",
         "while (n-- > 0) a[n] = 1;", "int i = 0; do { a[i] = 1; } while (++i < n);",
         "for (int i = 0; i <= n; i += 2) a[i] = 1;", "memset(a, 0, n * 4);", "short s = n; a[s] = 1;",
         "long k = n; a[k] = 1;", "unsigned char c = n; a[c] = 1;", "a[3 - n] = 1;", "a[n / 2] = 1;"]
ARRAY = {"stack": ("int a[4]{};", ""), "heap": ("int *a = new int[4]();", "delete[] a;"),
         "member": ("struct { int a[4]; } o{}; int *a = o.a;", "")}
VALUES = [0, 1, 3, 4, 5, 9, -1, 260]


def candidates():
    for allocation, alias, release, use in itertools.product(ALLOCATE, ALIAS, RELEASE, USE):
        binding, name = ALIAS[alias]
        body = f"{ALLOCATE[allocation]} {binding} {release} {use}".replace("{A}", name)
        yield "lifetime", f"{allocation}, {alias}, {release} {use}", body
    for target, source, length, operation in itertools.product(DESTINATION, SOURCE, LENGTHS, TEXT):
        setup, cleanup = DESTINATION[target]
        text = SOURCE[source].replace("{X}", "A" * length).replace("{L}", str(length))
        yield "text", f"{target}, {source} {length}, {operation}", f"{setup} {text} {operation} {cleanup}"
    for array, guard, index in itertools.product(ARRAY, GUARD, INDEX):
        setup, cleanup = ARRAY[array]
        # A guard that returns early would leak the heap buffer.
        check = guard.replace("return;", f"{{ {cleanup} return; }}")
        yield "index", f"{array}, {guard} {index}", f"int n = Number(); {setup} {check} {{ {index} }} {cleanup}"


def runs(body):
    return len(VALUES) if "Number()" in body else 4 if "On()" in body else 1


def write(source, bodies):
    lines = PRELUDE.splitlines()
    # The analyzer cannot see the value, so both branches stay possible for it.
    lines += ["bool On();", "int Number();"]
    first = len(lines) + 1
    lines += [f"void F{n}() {{ {body} }}" for n, body in enumerate(bodies)]
    source.write_text("\n".join(lines) + "\n")
    table = ", ".join(f"F{n}" for n in range(len(bodies)))
    driver = source.with_suffix(".driver.cpp")
    driver.write_text("\n".join([
        f'#include "{source}"', "unsigned answers;",
        f"int Number() {{ const int values[] = {{{', '.join(map(str, VALUES))}}}; return values[answers]; }}",
        "bool On() { const bool on = answers & 1; answers >>= 1; return on; }",
        f"void (*const kCases[])() = {{{table}}};",
        # Two calls are the most any case makes, so four runs cover every path.
        # The leak check is the slow part, so only cases that allocate pay for it.
        f"const bool kAllocates[] = {{{', '.join(str(int(bool(re.search('new|alloc|strdup', body)))) for body in bodies)}}};",
        f"const unsigned kRuns[] = {{{', '.join(str(runs(body)) for body in bodies)}}};",
        # Old stack contents and vector registers can still hold a pointer that was dropped.
        "__attribute__((noinline)) void Wipe() { volatile char b[32768]; for (auto &c : b) c = 0;",
        "Box empty{}; Box copy = empty; }",
        "int main() { freopen(\"/dev/null\", \"w\", stdout);",
        "for (auto &run : kCases) {",
        'std::fprintf(stderr, "#%d\\n", int(&run - kCases));',
        "for (unsigned n = 0; n < kRuns[&run - kCases]; ++n)",
        "if (const auto child = fork(); child == 0) { answers = n; run(); if (kAllocates[&run - kCases]) { Wipe(); __lsan_do_recoverable_leak_check(); } _exit(0); }",
        "else if (child < 0 || waitpid(child, nullptr, 0) != child) { return 2; } } }"]) + "\n")
    return first


# A null dereference has no rule, so those cases are left out of the score.
REPORTS = [("null", b"SEGV"), ("CC003", b"attempting double-free"), ("CC004", b"attempting free on address"),
           ("CC005", b"alloc-dealloc-mismatch"), ("CC006", b"detected memory leaks"),
           ("CC001", b"use-after-"), ("CC009", b"buffer-overflow|buffer-underflow|param-overlap")]


def truth(program):
    # A frame on the heap would keep a dropped pointer visible to the leak check. ASan
    # treats an operator new of another size as a mismatch, which is not a rule here.
    options = ("detect_leaks=1:symbolize=0:detect_stack_use_after_return=0"
               ":new_delete_type_mismatch=0:alloc_dealloc_mismatch=1")
    result = subprocess.run([program], capture_output=True, timeout=300,
                            env=dict(os.environ, ASAN_OPTIONS=options))
    if result.returncode:
        raise ValueError(f"sweep program failed: {result.stderr[-300:]}")
    current, found = -1, defaultdict(set)
    for line in result.stderr.splitlines():
        if re.fullmatch(rb"#\d+", line):
            current = int(line[1:])
        elif b"ERROR: " in line:
            found[current].add(next((rule for rule, text in REPORTS if re.search(text, line)), "other"))
    return found


def verdicts(binary, source, first, count):
    result = subprocess.run([binary.resolve(), "--json", source, "--", *FLAGS],
                            capture_output=True, text=True, timeout=300)
    if result.returncode not in (0, 1):
        raise ValueError(f"analyzer exit {result.returncode}: {result.stderr[:500]}")
    report = json.loads(result.stdout)
    status = {int(row["at"].rsplit(":", 2)[1]): (row["status"], row["reasons"]) for row in report["functions"]}
    # A finding in a shared helper names its callers only in the notes.
    found = defaultdict(set)
    for bug in report["findings"]:
        for at in [bug["at"], *(note["at"] for note in bug["notes"])]:
            if (line := int(at.rsplit(":", 2)[1])) >= first:
                found[line].add(bug["rule"])
    return [(found.get(n, set()), *status[n]) for n in range(first, first + count)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, nargs="+", default=[ROOT / "build/cppcatch"])
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--stride", type=int, default=1, help="run every n-th case, 1 for all")
    parser.add_argument("--offset", type=int, default=0, help="first case of the stride")
    parser.add_argument("--show", type=int, default=20, help="mismatches to print per build")
    args = parser.parse_args()
    cases = list(candidates())[args.offset::args.stride]
    size = -(-len(cases) // PARTS)
    parts = [cases[start:start + size] for start in range(0, len(cases), size)]
    with tempfile.TemporaryDirectory() as folder, ThreadPoolExecutor(WORKERS) as pool:
        sources = [Path(folder).resolve() / f"sweep{i}.cpp" for i in range(len(parts))]
        first = [write(source, [body for _, _, body in part]) for source, part in zip(sources, parts)]

        def oracle(source):
            program = source.with_suffix(".asan")
            subprocess.run([args.compiler, *FLAGS, "-O0", "-fsanitize=address",
                            source.with_suffix(".driver.cpp"), "-o", program], check=True, timeout=300)
            return truth(program)
        runs = [pool.submit(oracle, source) for source in sources]
        pending = [[pool.submit(verdicts, binary, source, line, len(part))
                    for source, line, part in zip(sources, first, parts)] for binary in args.binary]
        actual = {i * size + n: rule for i, run in enumerate(runs) for n, rule in run.result().items()}
        results = [[verdict for job in jobs for verdict in job.result()] for jobs in pending]
    print(len(cases), "cases,", len(actual), "defects under ASan", dict(sorted(Counter(rule for rules in actual.values() for rule in rules).items())))
    failed = False
    for binary, rows in zip(args.binary, results):
        shown = 0
        for group in ("lifetime", "text", "index"):
            counts = Counter()
            for n, ((kind, name, _), (found, status, reasons)) in enumerate(zip(cases, rows)):
                if kind != group:
                    continue
                expected = actual.get(n, set())
                if "null" in expected:
                    outcome = "null dereference"
                elif not expected:
                    outcome = "false alarm" if found else "clean" if status == "complete" else "unproven control"
                elif expected & found:
                    outcome = "hit"
                elif found:
                    outcome = "other rule"
                elif kind == "index":
                    # Only some values are wrong, and nothing says that they occur.
                    outcome = "unproven index"
                else:
                    outcome = "silent miss" if status == "complete" else "unsupported defect"
                counts[outcome] += 1
                if outcome in ("false alarm", "silent miss"):
                    failed = True
                    shown += 1
                    if shown <= args.show:
                        print("  ", outcome, name, sorted(expected), sorted(found), reasons)
            print(binary.name, group, dict(sorted(counts.items())))
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
