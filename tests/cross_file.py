"""Race traces keep call-site aliases, order, locks and definition locations across files."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


ACCESSORS = """inline int &Counter() { static int value = 0; return value; }
static inline int &PrivateCounter() { static int value = 0; return value; }
template<class T> int &PerType() { static int value = 0; return value; }
inline int &OtherCounter() { static int value = 0; return value; }
"""


CALLER = """#include "accessors.hpp"
#include <mutex>
#include <thread>
extern int shared;
extern std::mutex guard;
void Increment(int &);
void Increment(long &);
void IncrementWorker(int &);
void Store(int *);
int Load(const int &);
void Protected(int &, std::mutex &);
void Global();
void ProtectedGlobal();
void Missing(int &);
void Duplicate(int &);
void Unknown(bool, int &);
void Flip(bool &);
void Forward(int *);
void Cycle(int &);

void UpdateShared();
void UpdatePrivate();
void UpdateInt();
void SharedSpecialization() {
  std::jthread worker(UpdateInt);
  ++PerType<int>();
}
void SeparateSpecializations() {
  std::jthread worker(UpdateInt);
  ++PerType<long>();
}
void InlineShared() {
  std::jthread worker(UpdateShared);
  ++Counter();
}
void InlinePrivate() {
  std::jthread worker(UpdatePrivate);
  ++PrivateCounter();
}
void InlineDistinct() {
  std::jthread worker(UpdateShared);
  ++OtherCounter();
}
void Reference() {
  int x{};
  std::jthread worker([&] { Increment(x); });
  ++x;
}
void Pointer() {
  int x{};
  std::thread worker(Store, &x);
  ++x;
  worker.join();
}
void Read() {
  int x{};
  std::jthread worker([&] { Load(x); });
  Increment(x);
}
void GlobalConflict() {
  std::jthread worker(Global);
  ++shared;
}
void Distinct() {
  int x{}, y{};
  std::jthread worker(IncrementWorker, std::ref(x));
  Store(&y);
}
void Joined() {
  int x{};
  std::jthread worker(Store, &x);
  worker.join();
  Increment(x);
}
void Guarded() {
  int x{};
  std::mutex lock;
  std::jthread worker([&] { Protected(x, lock); });
  std::lock_guard held(lock);
  Increment(x);
}
void GuardedGlobal() {
  std::jthread worker(ProtectedGlobal);
  std::lock_guard held(guard);
  ++shared;
}
void DifferentLocks() {
  int x{};
  std::mutex a, b;
  std::jthread worker([&] { Protected(x, a); });
  Protected(x, b);
}
void Transitive() {
  int x{};
  std::jthread worker(Forward, &x);
  ++x;
}
void Recursive() {
  int x{};
  std::jthread worker(Cycle, std::ref(x));
  ++x;
}
void PrivateAddress() {
  std::jthread worker([] { int local{}; Store(&local); });
}
void Unavailable() {
  int x{};
  std::jthread worker([&] { Missing(x); });
  ++x;
}
void Ambiguous() {
  int x{};
  std::jthread worker(Duplicate, std::ref(x));
  ++x;
}
void Control(bool flag) {
  int x{};
  std::jthread worker([&] { Unknown(flag, x); });
  ++x;
}
void ChangedFlag() {
  bool flag = true;
  int x{};
  std::jthread worker([&] { Flip(flag); });
  if (flag) ++x;
}
"""

HELPERS = """#include "accessors.hpp"
#include <mutex>
void UpdateShared() { ++Counter(); }
void UpdateInt() { ++PerType<int>(); }
void UpdatePrivate() { ++PrivateCounter(); }
int shared{};
std::mutex guard;
void Increment(int &x) { ++x; }
void Increment(long &x) {}
void IncrementWorker(int &x) { ++x; }
void Store(int *p) { int &alias = *p; alias = 1; }
int Load(const int &x) { return x; }
void Protected(int &x, std::mutex &m) { std::lock_guard held(m); ++x; }
void Global() { ++shared; }
void ProtectedGlobal() { std::lock_guard held(guard); ++shared; }
static void Missing(int &x) { ++x; }
void Duplicate(int &x) { ++x; }
void Unknown(bool flag, int &x) { if (flag) ++x; }
void Flip(bool &flag) { flag = false; }
void Again(int &);
void Cycle(int &x) { Again(x); }
"""


SECOND = """void Duplicate(int &x) {}
void Store(int *);
void Forward(int *p) { Store(p); }
void Cycle(int &);
void Again(int &x) { Cycle(x); }
"""


def check(files):
    result = subprocess.run([sys.argv[1], "--json", *files, "--", "-std=c++20"],
                            capture_output=True, text=True, timeout=45)
    assert result.returncode == 1, (result.returncode, result.stderr, result.stdout[:1000])
    report = json.loads(result.stdout)
    assert not report["parse_error"]
    gaps = {"Recursive": "thread call limit", "Unavailable": "missing thread definition",
            "Ambiguous": "ambiguous thread definition", "PrivateAddress": "unresolved helper argument",
            "Control": "thread control flow", "ChangedFlag": "thread control flow"}
    checked = {"SharedSpecialization", "SeparateSpecializations",
               "InlineShared", "InlinePrivate", "InlineDistinct",
               "Reference", "Pointer", "Read", "GlobalConflict", "Distinct", "Joined",
               "Guarded", "GuardedGlobal", "DifferentLocks", "Transitive"}
    coverage = {row["name"]: row for row in report["race_coverage"]}
    assert coverage.keys() == checked | gaps.keys(), coverage
    for name, row in coverage.items():
        assert row["status"] == ("unsupported" if name in gaps else "checked"), row
        assert row["reason"] == gaps.get(name, ""), row
    findings = [item for item in report["findings"] if item["rule"] == "CC010"]
    expected = {"SharedSpecialization", "InlineShared", "Reference", "Pointer", "Read", "GlobalConflict", "DifferentLocks", "Transitive"}
    assert len(findings) == len(expected), findings
    for item in findings:
        path, line, _ = item["at"].rsplit(":", 2)
        assert Path(path).name == "caller.cpp", item
        function = CALLER.splitlines()[:int(line)]
        name = next(row.split()[1].split("(")[0] for row in reversed(function) if row.startswith("void "))
        assert name in expected, item
        expected.remove(name)
        assert any("helpers.cpp:" in note["at"] for note in item["notes"]), item
    return findings


with tempfile.TemporaryDirectory() as tmp:
    caller, helpers, second = [Path(tmp) / name for name in ("caller.cpp", "helpers.cpp", "other.cpp")]
    (Path(tmp) / "accessors.hpp").write_text(ACCESSORS)
    caller.write_text(CALLER)
    helpers.write_text(HELPERS)
    second.write_text(SECOND)
    assert check([caller, helpers, second]) == check([second, helpers, caller])
