"""Compare CC001 to CC009 with AddressSanitizer on every combination of a few memory shapes.

The lifetime group crosses an allocation, an alias, a release and a later use. The
text group crosses a destination, a source string and a copying operation. The index
group guards an unknown number before it reaches a buffer, and the input group does
the same with a number that is read from outside the program. The search group keeps a
pointer that a library function found in a string. The shared group changes a global
array in one function and uses it in another. The parts group ends and replaces one
member of an object. The checks group allocates after one check on a number or a
length and releases after another. Only these generated programs are built and run.

The input and checks groups receive their values as parameters. A call without a
visible body would make every one of their functions partial, and a partial function
can never count as a silent miss.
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
char g[16];
void Empty() { g[0] = 0; }
void Fill() { strcpy(g, "abcdefgh"); }
void Append(const char *s) { strcat(g, s); }
char *Global() { return g; }
struct Item { int a, b; Item(int n) : a(n), b(n) {} ~Item() {} };
struct Slot { alignas(Item) unsigned char s[sizeof(Item)]; int has; };
struct Two { Item first, second; int last; };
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
GROUPS = "lifetime", "text", "index", "input", "search", "shared", "parts", "checks"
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
         "member": ("struct { int a[4]; } o{}; int *a = o.a;", ""),
         "heap member": ("struct O { int a[4]; }; O *o = new O{}; int *a = o->a;", "delete o;")}
INPUT = {
    "atoi": "int n = atoi(word);", "strtol": "long n = strtol(word, nullptr, 10);",
    "strtoul": "size_t n = strtoul(word, nullptr, 10);",
    "sscanf": 'int n; if (sscanf(word, "%d", &n) != 1) return;',
    "unsigned sscanf": 'unsigned n; if (sscanf(word, "%u", &n) != 1) return;',
}
INPUT_GUARD = GUARD + ["if (n >= 0 && n < sizeof(int[4]) / sizeof(int))", "if ((unsigned)n < 4)",
                       "if ((size_t)n >= 4) return;", "size_t u = n; if (u < 4)", "if (n == 0)",
                       "switch (n) { case 0: break; default: return; }", "const int z = number; if (n >= 0 && n < z && z <= 4)",
                       "if (n / 4 == 0)", "if (n >= 0 && n / 4 < 1)", "if ((n & ~3) == 0)", "if (n & ~3) return;",
                       "if (n >> 2 == 0)", "if (n >> 3) return;", "if (n >= 0 && n * sizeof(int) < sizeof(int[4]))",
                       "if (abs((int)n) < 4)", "if ((n >= 0) & (n < 4))", "if (n + 1 < 5)", "if (n + 1 > 4) return;",
                       "if (4 - n > 0 && n >= 0)", "double e = n; if (e >= 0 && e < 4)", "if (n >= 0 && n < 4.5)",
                       "__int128 k = n; if (k >= 0 && k < 4)", "__int128 k = (__int128)n * 2; if (k >= 0 && k < 10)"]
INPUT_INDEX = INDEX + ["int k = n + 1; if (k > 0 && k < 4) a[k] = 1;", "a[n == 2] = 1;", "a[!!n] = 1;",
                       "bool k = n; a[k] = 1;", "a[(unsigned char)n & 3] = 1;", "a[(unsigned)n % 4] = 1;",
                       "int k = n / 2; if (n >= 0 && n <= 7) a[k] = 1;", "int k = n * 3; if (n >= 0 && n <= 1) a[k] = 1;",
                       "if (n >= 0 && n <= 3) a[4 - n] = 1;"]
# Pairs of these decide whether memory is allocated and whether it is released.
SUBJECT = {"int": "int n = number;", "unsigned": "unsigned n = number;", "input": "int n = atoi(word);",
           "length": "const char *w = name; size_t n = strlen(w);"}
CHECKS = ["n > 3", "n >= 4", "n + 1 > 4", "n < 1", "!n", "n == 0", "n != 4", "n & 1", "n & 4", "(n >> 2) & 1", "n % 2",
          "n / 4", "n * 2 > 7", "(unsigned)n < 4", "(int)n < 0", "(signed char)n < 0", "(unsigned char)n > 127",
          "abs((int)n) > 3", "n > 0 && n < 5", "!(n <= 0 || n >= 5)", "(n & 5) == 5", "(n & ~3) != 0"]
LENGTH_CHECKS = ["strlen(w) > 3", "strlen(w) >= 4", "strlen(w) + 1 > 4", "!*w", "std::string(w).size() > 3",
                 "!std::string_view(w).empty()"]
STORE = {"stack": ("char b[16]; char *d = b;", ""), "heap": ("char *d = (char *)malloc(16); if (!d) return;", "free(d);"),
         "member": ("struct { char d[16]; } o; char *d = o.d;", ""), "global": ("char *d = g;", "")}
FILL = ['strcpy(d, "ab:cd");', 'strcpy(d, "abcdefgh:jklm");', 'strcpy(d, "12:34567890");', 'd[0] = 0;']
FIND = ["char *q = strchr(d, ':');", "char *q = strrchr(d, 'c');", 'char *q = strstr(d, ":");',
        "char *q = strpbrk(d, \":,\");", "char *q = (char *)memchr(d, ':', 3);", "char *q = nullptr; long v = strtol(d, &q, 10);",
        "char *q = strchr(d, ':'); if (q) ++q;", "char *q = d;"]
# Searches that never succeed in the string at the given position of FILL.
ABSENT = {(1, 4), (2, 1), *((3, find) for find in (0, 1, 2, 3, 4, 6))}
FOUND = ["if (q) *q = 0; strcat(d, \"123456789\");", "if (q) *q = 0; strcat(d, \"12345\");", "if (!q) strcat(d, \"12\");",
         "if (q) strcpy(q, \"xy\");", "if (q && *q == ':') *q = 0; strcat(d, \"1234567\");", "int n = strlen(d); d[n] = 0;",
         "strcat(d, \"12345678\"); if (q) *q = 1;", "if (q) free(q);", "free(d); if (q) *q = 1; return;",
         "free(d); if (q) free(d); return;", "if (q) d = nullptr;", "if (q == d) return;", "if (q) q[0] = q[1];"]
SHARED = ["Fill();", "Empty();", "Append(\"1234\");", "Outside();", "strcpy(g, \"abcdefghijkl\");", "g[0] = 0;", "g[4] = 0;",
          "strcat(g, \"12345\");", "strcpy(Global(), \"abcde\");", "if (On()) Empty(); else Fill();"]
PARTS_OF = {
    "slot": ("Slot o; new (o.s) Item(1); o.has = 1; Item *p = reinterpret_cast<Item *>(o.s);", "o.has", ""),
    "heap slot": ("Slot *h = new Slot; new (h->s) Item(1); h->has = 1; Item *p = reinterpret_cast<Item *>(h->s);", "h->has", "delete h;"),
    "member": ("alignas(Two) char m[sizeof(Two)]; Two *t = new (m) Two{1, 2, 3}; Item *p = &t->first;", "t->last", ""),
    "second": ("alignas(Two) char m[sizeof(Two)]; Two *t = new (m) Two{1, 2, 3}; Item *p = &t->second;", "t->first.a", ""),
}
PART_USE = ["p->~Item();", "p->~Item(); {O} = 0;", "p->~Item(); int v = {O};", "p->~Item(); new (p) Item(2); p->a = 1;",
            "p->~Item(); if (On()) new (p) Item(2); {O} = 4;", "{O} = 2; if ({O}) { p->~Item(); {O} = 0; } if ({O}) p->a = 1;"]
RESIZE = [
    'char *a = (char *)malloc(4); if (!a) return; strcpy(a, "{X}"); char *b = (char *)realloc(a, {N}); if (!b) { free(a); return; } strcat(b, "defg"); free(b);',
    'char b[8] = "abcdef"; memmove(b, b + {M}, 7 - {M}); strcat(b, "{X}yz");',
    'char b[8] = "abcdef"; memmove(b + {M}, b, 7 - {M}); b[7] = 0; strcat(b, "{X}");',
    'char b[{N}]; int k = sscanf("abcdefghijk", "%{N}c", b);', 'char b[{N}]; int k = sscanf("abcdefghijk", "%{N}s", b);',
    'char b[{N}]; int k = sscanf("abcdefghijk", "%5c", b);', 'int *p = new int(1); int n = {N}; *(unsigned char *)&n = 0; if (!n) delete p; else free(malloc(1));',
    'struct { int a; char n[4]; int z; } o{}; char *q = o.n; int *a = (int *)(q - 4); *a = {N};',
]
# Two of these pass a check on a truncated number or on a product that wraps. The last one
# makes an unsigned product wrap. In a signed one that would be undefined.
VALUES = [0, 1, 2, 3, 4, 5, 9, -1, -2, -3, 260, -5, -252, 4294967292, 200, 4294967296, 4611686018427387905,
          2147483650]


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


    for source, array, guard, index in itertools.product(INPUT, ARRAY, INPUT_GUARD, INPUT_INDEX):
        if array == "member":
            # Without a red zone around it the runtime misses the wilder indices. The heap
            # member has one.
            continue
        # How the number arrives and where the array lives have no effect on each other.
        if array != "stack" and source != "atoi":
            continue
        if source != "atoi" and (INPUT_GUARD.index(guard) + INPUT_INDEX.index(index)) % 2:
            continue
        setup, cleanup = ARRAY[array]
        check = guard.replace("return;", f"{{ {cleanup} return; }}")
        body = f"{INPUT[source]} {setup} {check} {{ {index} }} {cleanup}"
        yield "input", f"{source}, {array}, {guard} {index}", body
    for store, fill, find, use in itertools.product(STORE, FILL, FIND, FOUND):
        if (FILL.index(fill), FIND.index(find)) in ABSENT and re.search(r"if \(q\) (free|d =)|^free", use):
            # The defect is in code that never runs, which ASan cannot confirm.
            continue
        setup, cleanup = STORE[store]
        body = f"{setup} {fill} {find} {use} {cleanup}"
        yield "search", f"{store}, {fill} {find} {use}", body
    for steps in itertools.product(SHARED, repeat=3):
        yield "shared", " ".join(steps), " ".join(steps)
    for part, use in itertools.product(PARTS_OF, PART_USE):
        setup, other, cleanup = PARTS_OF[part]
        yield "parts", f"{part}, {use}", f"{setup} {use} {cleanup}".replace("{O}", other)
    for subject, setup in SUBJECT.items():
        checks = CHECKS
        if subject == "length":
            # No text is long enough to have a negative length.
            checks = [check for check in CHECKS if check != "(int)n < 0"] + LENGTH_CHECKS
        for first, second in itertools.product(checks, repeat=2):
            body = f"{setup} int *p = nullptr; if ({first}) p = new int(1); if ({second}) delete p;"
            yield "checks", f"{subject}, {first} then {second}", body
    for operation, text, size, shift in itertools.product(RESIZE, ["a", "abc"], [4, 7, 8, 12], [1, 3]):
        body = operation.replace("{X}", text).replace("{N}", str(size)).replace("{M}", str(shift))
        yield "parts", body, body


def runs(body):
    if re.search(r"Number\(\)|\b(number|word|name)\b", body):
        return len(VALUES) - ("unsigned n" not in body)
    return 8 if body.count("On()") > 2 else 4 if "On()" in body else 1


def write(source, bodies):
    lines = PRELUDE.splitlines()
    # The analyzer cannot see the value, so both branches stay possible for it.
    lines += ["bool On();", "int Number();", "void Outside();"]
    first = len(lines) + 1
    lines += [f"void F{n}(int number, const char *word, const char *name) {{ {body} }}" for n, body in enumerate(bodies)]
    source.write_text("\n".join(lines) + "\n")
    table = ", ".join(f"F{n}" for n in range(len(bodies)))
    driver = source.with_suffix(".driver.cpp")
    driver.write_text("\n".join([
        f'#include "{source}"', "unsigned answers;",
        f"long long Any() {{ const long long values[] = {{{', '.join(map(str, VALUES))}}}; return values[answers]; }}",
        "int Number() { return int(Any()); }",
        "const char *Word() { static char word[24]; snprintf(word, sizeof word, \"%lld\", Any()); return word; }",
        "const char *Name() { const int sizes[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 129, 130, 131, 132, 133, 134, 135}; static char name[200];",
        "  memset(name, 'n', sizeof name); name[sizes[answers]] = 0; return name; }",
        "void Outside() { g[0] = 0; }",
        "bool On() { const bool on = answers & 1; answers >>= 1; return on; }",
        f"void (*const kCases[])(int, const char *, const char *) = {{{table}}};",
        # Each answer is one bit of the run number, and runs() allows for every call.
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
        "if (const auto child = fork(); child == 0) { answers = n; run(Number(), Word(), Name()); if (kAllocates[&run - kCases]) { Wipe(); __lsan_do_recoverable_leak_check(); } _exit(0); }",
        "else if (child < 0 || waitpid(child, nullptr, 0) != child) { return 2; } } }"]) + "\n")
    return first


# A null dereference has no rule, so those cases are left out of the score.
REPORTS = [("null", b"SEGV"), ("CC003", b"attempting double-free"), ("CC004", b"attempting free on address"),
           ("CC005", b"alloc-dealloc-mismatch"), ("CC006", b"detected memory leaks"),
           ("CC001", b"use-after-"), ("CC009", b"buffer-overflow|buffer-underflow|param-overlap|negative-size-param")]


def truth(program):
    # A frame on the heap would keep a dropped pointer visible to the leak check. ASan
    # treats an operator new of another size as a mismatch, which is not a rule here.
    options = ("detect_leaks=1:redzone=2048:symbolize=0:detect_stack_use_after_return=0"
               ":new_delete_type_mismatch=0:alloc_dealloc_mismatch=1")
    result = subprocess.run([program], capture_output=True, timeout=300,
                            env=dict(os.environ, ASAN_OPTIONS=options))
    if result.returncode:
        raise ValueError(f"sweep program failed: {result.stderr[-300:]}")
    current, found = -1, defaultdict(set)
    for line in result.stderr.splitlines():
        if re.fullmatch(rb"#\d+", line):
            current = int(line[1:])
        elif b"out of bounds for type" in line or b"pointer index expression" in line:
            # A wild index can skip the red zone of the array it misses, or wrap back into it.
            found[current].add("CC009")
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
    parser.add_argument("--group", nargs="+", choices=GROUPS, default=GROUPS)
    parser.add_argument("--stride", type=int, default=1, help="run every n-th case, 1 for all")
    parser.add_argument("--offset", type=int, default=0, help="first case of the stride")
    parser.add_argument("--show", type=int, default=20, help="mismatches to print per build")
    args = parser.parse_args()
    cases = [case for case in candidates() if case[0] in args.group][args.offset::args.stride]
    size = -(-len(cases) // PARTS)
    parts = [cases[start:start + size] for start in range(0, len(cases), size)]
    with tempfile.TemporaryDirectory() as folder, ThreadPoolExecutor(WORKERS) as pool:
        sources = [Path(folder).resolve() / f"sweep{i}.cpp" for i in range(len(parts))]
        first = [write(source, [body for _, _, body in part]) for source, part in zip(sources, parts)]

        def oracle(source):
            program = source.with_suffix(".asan")
            subprocess.run([args.compiler, *FLAGS, "-O0", "-fsanitize=address,array-bounds,pointer-overflow",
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
        for group in args.group:
            counts = Counter()
            for n, ((kind, name, _), (found, status, reasons)) in enumerate(zip(cases, rows)):
                if kind != group:
                    continue
                expected = actual.get(n, set())
                if kind == "input":
                    # A wild index can miss every red zone.
                    expected = {"CC009" if rule == "null" else rule for rule in expected}
                if "null" in expected:
                    outcome = "null dereference"
                elif not expected:
                    outcome = "false alarm" if found else "clean" if status == "complete" else "unproven control"
                elif expected & found:
                    outcome = "hit"
                elif found:
                    outcome = "other rule"
                elif status == "complete":
                    outcome = "silent miss"
                else:
                    # Only some indices are wrong, and nothing says that they occur.
                    outcome = "unproven index" if kind in ("index", "input") else "unsupported defect"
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
