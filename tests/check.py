"""End-to-end checks for the CLI, typed lowering, and diagnostic evidence."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "benchmarks"))
from corpora import fixture_labels

binary, compiler = sys.argv[1:]
fixtures = Path(__file__).with_name("cases.cpp").resolve()


def run(*args, expected=0):
    result = subprocess.run([binary, *args], text=True, capture_output=True, timeout=30)
    assert result.returncode == expected, (args, result.returncode, result.stderr, result.stdout[:2000])
    return result


def line(item):
    return int(item["at"].rsplit(":", 2)[1])


def check_suite(fixtures):
    rows = fixtures.read_text().splitlines()
    expected = {start: (end, want) for start, end, want, _ in fixture_labels(fixtures)}
    args = ["--json", str(fixtures), "--", "-std=c++20"]
    result = run(*args, expected=1)
    assert result.stdout == run(*args, expected=1).stdout
    report = json.loads(result.stdout)
    assert not report["parse_error"]
    coverage = {line(item): item for item in report["functions"]}
    assert coverage.keys() == expected.keys(), (coverage.keys() ^ expected.keys())
    actual = {}
    for bug in report["findings"]:
        assert bug["notes"], bug
        assert line(bug) not in actual, bug
        actual[line(bug)] = bug["rule"]
    assert all(any(start <= i <= end for start, (end, _) in expected.items()) for i in actual)
    for number, (end, want) in expected.items():
        found = [rule for i, rule in actual.items() if number <= i <= end]
        item = coverage[number]
        status = item["status"]
        outcome, _, reason = want.partition(":")
        reason, _, rule = reason.partition("+")
        if outcome in {"partial", "skipped"}:
            assert reason and item["reasons"] == [reason] and status == outcome, item
            assert found == ([rule] if rule else []), (item, found)
        else:
            assert status == "complete" and (found or ["ok"]) == [want], (number, rows[number-1], item, found)


def check_cli(directory):
    source = directory / "sample.cpp"
    source.write_text("int Local() { int x = 1; return x; }\n")
    database = [{"file": str(source), "directory": str(directory),
                 "arguments": [compiler, "-std=c++20", "-c", str(source)]}]
    (directory / "compile_commands.json").write_text(json.dumps(database))
    clean = run("-p", directory, source)
    assert "0 findings, 1 functions" in clean.stdout
    source.write_text("int Broken() {\n  int* p = new int{5};\n  int* q=p;\n  delete p;\n  return *q;\n}\n")
    bad = run("-p", directory, source, expected=1)
    for fragment in [":5:", "CC001", ":2:", "storage acquired", ":4:", "storage released"]:
        assert fragment in bad.stdout, bad
    source.write_text("int BadSyntax( {")
    invalid = run("--json", source, "--", "-std=c++20", expected=2)
    assert json.loads(invalid.stdout)["parse_error"] and "error:" in invalid.stderr


def check_passive(directory):
    source = directory / "reader.cpp"
    other = directory / "other.cpp"
    other.write_text("int Read(); int Caller() { return Read(); }\n")
    source.write_text("""#include "cop_config.hpp"
#include <cop_feature.hpp>
#include "cop_config.hpp"
int Read() {
  int *p = new int{4};
  delete p;
#ifdef COP_FIXED
  return 4;
#else
  return *p;
#endif
}
""")
    paths = [directory / name for name in ("reader.o", "reader.d", "reader.dia", "reader.json")]
    for path in paths:
        path.write_text("untouched")
    fragments = directory / "fragments"
    outputs = ["-c", "-o", str(paths[0]), "-MMD", "-MF", str(paths[1]),
               "--serialize-diagnostics", str(paths[2]), "-MJ", str(paths[3]),
               "-gen-cdb-fragment-path", str(fragments)]
    db = [{"file": str(source), "directory": str(directory),
           "arguments": ["/not-installed/c++", "-std=c++20", *outputs, str(source)]}]
    (directory / "compile_commands.json").write_text(json.dumps(db))
    result = run("-p", directory, source, expected=2)
    assert "CC001" in result.stdout and "1 partial" in result.stdout, result
    assert "cop_config.hpp" in result.stderr and "cop_feature.hpp" in result.stderr
    result = run("--json", other, source, "--", "-std=c++20", *outputs, expected=2)
    report = json.loads(result.stdout)
    assert report["parse_error"] and report["findings"][0]["rule"] == "CC001", report
    assert report["missing_headers"] == [
        {"source": str(source), "header": f} for f in ("cop_config.hpp", "cop_feature.hpp")]
    assert {f["name"]: f["status"] for f in report["functions"]} == {
        "Read": "partial", "Caller": "partial"}
    include = directory / "include"
    include.mkdir()
    (include / "cop_config.hpp").write_text("#define COP_FIXED 1\n")
    (include / "cop_feature.hpp").write_text("")
    clean = run("--json", "-p", directory, "--extra-arg=-I" + str(include), source)
    full = json.loads(clean.stdout)
    assert not full["parse_error"] and not full["findings"] and "missing_headers" not in full
    assert full["functions"][0]["status"] == "complete"
    run(source, "--", "-I" + str(include), "-MJ" + str(paths[3]))
    assert all(p.read_text() == "untouched" for p in paths) and not fragments.exists()
    (include / "module.modulemap").write_text('module Feature { header "cop_feature.hpp" export * }')
    cache = directory / "cache"
    modules = run("--json", source, "--", "-I" + str(include), "-fmodules", "-fimplicit-module-maps",
                  "-fmodules-cache-path=" + str(cache), expected=2)
    assert json.loads(modules.stdout)["parse_error"] and "Feature" in modules.stderr
    assert not cache.exists()
    source.write_text('#include "unknown.hpp"\nUnknownType Read();\nint Local() { return 1; }\n')
    failed = run("--json", source, other, "--", "-std=c++20", expected=2)
    assert "UnknownType" in failed.stderr and "unknown.hpp" in failed.stderr
    parsed = json.loads(failed.stdout)
    assert parsed["parse_error"] and [f["name"] for f in parsed["functions"]] == ["Caller"]

    # Relative inputs in different build directories can share a basename.
    db = []
    for name in ("First", "Second"):
        folder = directory / name
        folder.mkdir()
        (folder / "unit.cpp").write_text(f'#include "config_missing.hpp"\nint {name}() {{ return 1; }}\n')
        db.append({"file": "unit.cpp", "directory": str(folder), "arguments": ["c++", "-c", "unit.cpp"]})
    (directory / "compile_commands.json").write_text(json.dumps(db))
    units = [Path(entry["directory"]) / entry["file"] for entry in db]
    result = run("--json", "-p", directory, *units, expected=2)
    assert json.loads(result.stdout)["missing_headers"] == [
        {"source": str(unit), "header": "config_missing.hpp"} for unit in units]

    if sys.platform != "win32":
        linked = []
        for unit in units:
            sub = unit.parent / "sub"
            sub.mkdir()
            link = directory / (unit.parent.name + "-link")
            link.symlink_to(sub, target_is_directory=True)
            linked.append(link / ".." / unit.name)
        result = run("--json", *linked, "--", "-std=c++20", expected=2)
        sources = [Path(row["source"]) for row in json.loads(result.stdout)["missing_headers"]]
        assert [path.resolve(strict=True) for path in sources] == units, sources


def check_vector_reference(directory):
    # The use is in the shared helper. The acquisition note must identify
    # the one caller whose argument becomes stale.
    source = directory / "vector_reference.cpp"
    source.write_text("""#include <vector>
int ReadAfterAppend(std::vector<int> &p_values, const int &p_element)
{
  p_values.push_back(2);
  return p_element;
}
int StaleReferenceParameter()
{
  std::vector<int> values{1};
  return ReadAfterAppend(values, values.front());
}
int StableReferenceParameter()
{
  std::vector<int> values{1};
  values.reserve(2);
  return ReadAfterAppend(values, values.front());
}
int TemporaryReferenceParameter()
{
  std::vector<int> values{1};
  return ReadAfterAppend(values, values.front() + 1);
}
int LocalReferenceParameter()
{
  std::vector<int> values{1};
  int local = 2;
  return ReadAfterAppend(values, local);
}
int CastReferenceParameter()
{
  std::vector<int> values{1};
  return ReadAfterAppend(values, static_cast<int>(values.front()));
}
""")
    report = json.loads(run("--json", source, "--", "-std=c++20", expected=1).stdout)
    bug, = report["findings"]
    assert (bug["rule"], line(bug)) == ("CC001", 5), bug
    assert [(line(n), n["message"]) for n in bug["notes"]] == [
        (9, "vector storage acquired here"), (4, "vector storage reallocated")], bug
    assert {f["name"]: f["status"] for f in report["functions"]} == {
        "ReadAfterAppend": "skipped", "StaleReferenceParameter": "complete",
        "StableReferenceParameter": "complete", "TemporaryReferenceParameter": "complete",
        "LocalReferenceParameter": "complete", "CastReferenceParameter": "complete"}, report


def check_return_trace(directory):
    source = directory / "returned.cpp"
    source.write_text("""int *Dispose(int *p)
{
  delete p;
  return p;
}
void Caller()
{
  int *alias = Dispose(new int(1));
  delete alias;
}
""")
    result = run("--json", source, "--", "-std=c++20", expected=1)
    report = json.loads(result.stdout)
    assert [f["status"] for f in report["functions"]] == ["complete", "complete"], report
    assert [(line(f), f["rule"]) for f in report["findings"]] == [(4, "CC002"), (9, "CC003")], report
    assert [(line(n), n["message"]) for n in report["findings"][1]["notes"]] == [
        (8, "storage acquired here"), (3, "storage released here"),
        (4, "released address returned here")], report


def check_retained_slot(directory):
    source = directory / "retained.cpp"
    source.write_text("""void Register(int *&);
void Refresh();
void Caller()
{
  int *value = nullptr;
  Register(value);
  value = new int(1);
  int *alias = value;
  delete value;
  Refresh();
  delete value;
  delete alias;
}
""")
    result = run("--json", source, "--", "-std=c++20", expected=1)
    report = json.loads(result.stdout)
    caller, = report["functions"]
    assert caller["status"] == "partial" and caller["reasons"] == ["opaque call"], report
    assert [(line(f), f["rule"]) for f in report["findings"]] == [(12, "CC003")], report


def check_reference_gaps(directory):
    source = directory / "references.cpp"
    source.write_text("""void Refresh(int *&);
void Tick();
struct Replace { explicit Replace(int *&); };
void Unknown(int **pp) {
  auto *q = new int(1);
  delete q;
  Refresh(*pp);
  delete q;
}
void Construct() {
  auto *v = new int(1);
  delete v;
  Replace r(v);
  delete v;
}
void Temporary() {
  auto *v = new int(1);
  int *alias = v;
  delete v;
  (void)Replace{v};
  delete v;
  delete alias;
}
void Retain() {
  int *v = nullptr;
  Replace r(v);
  v = new int(1);
  delete v;
  Tick();
  delete v;
}
void Set(int *&x) { x = nullptr; }
void Visible(int **pp) {
  auto *q = new int(1);
  delete q;
  Set(*pp);
  delete q;
}
int *exposed;
void Uncertain(int **pp) {
  exposed = new int(1);
  delete exposed;
  Set(*pp);
  delete exposed;
}
void Loop(int **unknown) {
  auto *v = new int(1);
  auto **p = &v;
  delete v;
  for (int i = 0; i < 2; ++i) {
    int *&slot = *p;
    p = unknown;
  }
  delete v;
}
""")
    result = run("--json", source, "--", "-std=c++20", expected=1)
    report = json.loads(result.stdout)
    statuses = {f["name"]: (f["status"], f["reasons"]) for f in report["functions"]}
    opaque = ("partial", ["opaque call"])
    indirect = ("partial", ["indirect load"])
    assert statuses == {
        "Unknown": ("partial", ["indirect load", "opaque call"]),
        "Construct": opaque, "Temporary": opaque, "Retain": opaque,
        "Set": ("complete", []), "Visible": indirect, "Uncertain": indirect, "Loop": indirect,
    }, report
    # The temporary can replace v, but cannot replace its separately copied alias.
    assert [(line(f), f["rule"]) for f in report["findings"]] == [
        (8, "CC003"), (22, "CC003"), (37, "CC003"), (54, "CC003")], report


def check_later_reference_writes(directory):
    source = directory / "later.cpp"
    source.write_text("""void Register(int **);
void Known() {
  int *v = nullptr;
  int **pp = &v;
  Register(pp);
  int *&slot = *pp;
  v = new int(1);
  delete v;
  slot = new int(2);
  delete v;
}
int *exposed;
void Unknown(int **pp) {
  int *&s = *pp;
  exposed = new int(1);
  delete exposed;
  s = nullptr;
  delete exposed;
}
void Reverse(int **pp) {
  int *&slot = *pp;
  slot = new int;
  delete slot;
  exposed = new int;
  delete slot;
}
void KnownReverse() {
  int *v = nullptr;
  int **pp = &v;
  Register(pp);
  int *&slot = *pp;
  slot = new int(1);
  delete slot;
  v = new int(2);
  delete slot;
}
void KnownCopy() {
  int *v = nullptr;
  int **pp = &v;
  Register(pp);
  int *&slot = *pp;
  v = new int;
  auto *old = v;
  delete v;
  slot = new int;
  delete old;
}
void Replace(int *&slot) {
  slot = nullptr;
}
void ViaHelper(int **pp) {
  int *&alias = *pp;
  exposed = new int;
  delete exposed;
  Replace(alias);
  delete exposed;
}
int count;
void Unrelated(int **pp) {
  int *&slot = *pp;
  slot = new int;
  delete slot;
  count = 1;
  delete slot;
}
void ExactAlias() {
  int *v = nullptr;
  int **pp = &v;
  Register(pp);
  int *&slot = *pp;
  slot = new int;
  delete v;
  delete slot;
}
""")
    result = run("--json", source, "--", "-std=c++20", expected=1)
    report = json.loads(result.stdout)
    statuses = {f["name"]: (f["status"], f["reasons"]) for f in report["functions"]}
    opaque = ("partial", ["opaque call"])
    indirect = ("partial", ["indirect load"])
    assert statuses == {
        "Known": opaque, "KnownReverse": opaque, "KnownCopy": opaque, "ExactAlias": opaque,
        "Unknown": indirect, "Reverse": indirect, "ViaHelper": indirect, "Unrelated": indirect,
        "Replace": ("complete", []),
    }, report
    # A copied value stays stale. A scalar write cannot rebind a pointer. A known
    # address still identifies its slot after a call that can replace the value.
    assert [(line(f), f["rule"]) for f in report["findings"]] == [
        (46, "CC003"), (64, "CC003"), (73, "CC003")], report


def check_cleanup(directory):
    source = directory / "order.cpp"
    source.write_text("""#include <cstdio>
struct Probe {
  int tag;
  explicit Probe(int value):tag(value){}
  ~Probe(){std::printf("%d ",tag);}
};
int main(){
  Probe a{1};
  {
    Probe b{2};
    Probe{3};
  }
  return 0;
}
""")
    executable = directory / "order"
    subprocess.run([compiler, "-std=c++20", str(source), "-o", str(executable)], check=True)
    assert subprocess.check_output([executable], text=True) == "3 2 1 "
    events = run("--trace", "--dump-ir", source, "--", "-std=c++20").stderr
    assert "main 0 " in events
    tags = {number: tag for number, line in enumerate(source.read_text().splitlines(), 1)
            for tag in "123" if "{" + tag + "}" in line}
    lowered = [tags[int(event.split()[-1])] for event in events.splitlines()
               if event.startswith("main ") and ":" in event.split()[1] and " destroy " in event]
    assert lowered == ["3", "2", "1"], events


def check_linking(directory):
    """Calls, globals and fields resolve across files. File-local names do not."""
    header = directory / "node.h"
    header.write_text("""#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
struct Node { int *data; };
void ReleaseNode(struct Node *node);
void PrintWide(const wchar_t *text);
#ifdef __cplusplus
}
#endif
void Release(int *value);
void Keep(int *value);
""")
    library = directory / "library.cpp"
    library.write_text("""#include "node.h"
static void Finish(int *value) { delete value; }
void Release(int *value) { Finish(value); }
void Keep(int *value) { *value = 1; }
""")
    plain = directory / "node.c"
    plain.write_text("""#include <stdlib.h>
#include <wchar.h>
#include "node.h"
void ReleaseNode(struct Node *node)
{
  free(node->data);
}
void PrintWide(const wchar_t *text) { wprintf(L"%ls", text); }
""")
    user = directory / "user.cpp"
    user.write_text("""#include <cstdlib>
#include "node.h"
static void Finish(int *value) { *value = 2; }
void Twice()
{
  int *value = new int(1);
  Release(value);
  Release(value);
}
void Again()
{
  int *value = new int(1);
  Release(value);
  Keep(value);
}
void Once()
{
  int *value = new int(1);
  Finish(value);
  Release(value);
}
void Lost()
{
  int *value = new int(1);
  Keep(value);
}
void FieldTwice()
{
  Node node{static_cast<int *>(std::malloc(4))};
  ReleaseNode(&node);
  std::free(node.data);
}
void FieldOnce()
{
  Node node{static_cast<int *>(std::malloc(4))};
  ReleaseNode(&node);
}
void PrintReleased()
{
  wchar_t *text = new wchar_t[2]{};
  delete[] text;
  PrintWide(text);
}
""")
    sources = [library, plain, user]
    for order in (sources, sources[::-1]):
        report = json.loads(run("--json", *order, "--", expected=1).stdout)
        assert all(f["status"] == "complete" for f in report["functions"]), report
        found = [(Path(f["at"].rsplit(":", 2)[0]).name, line(f), f["rule"]) for f in report["findings"]]
        # A defect that a caller causes is reported at its call, once for each caller.
        assert sorted(found) == [("user.cpp", 8, "CC003"), ("user.cpp", 14, "CC001"),
                                 ("user.cpp", 26, "CC006"), ("user.cpp", 31, "CC003"),
                                 ("user.cpp", 42, "CC001")], found
    alone = json.loads(run("--json", user, "--", expected=1).stdout)
    assert [line(f) for f in alone["findings"]] == [42] and {f["name"]: f["status"] for f in alone["functions"]}["Twice"] == "partial", alone


def check_shared_names(directory):
    """A repeated external name keeps every body, whatever the order of the files."""
    first = directory / "first.cpp"
    first.write_text("""int limits[2] = {1, 2};
void Consume(int *) {}
void Raise() { limits[0] = 4; }
int main()
{
  int *value = new int(1);
  int result = *value;
  delete value;
  return result;
}
""")
    second = directory / "second.cpp"
    second.write_text("""void Consume(int *value) { delete value; }
int main()
{
  int *value = new int(1);
  delete value;
  return *value;
}
""")
    caller = directory / "caller.cpp"
    caller.write_text("""extern int limits[2];
void Consume(int *);
void Raise();
void PassOn()
{
  int *value = new int(1);
  Consume(value);
}
int Raised()
{
  int data[4]{};
  limits[0] = 1;
  Raise();
  return data[limits[0]];
}
int Lowered()
{
  int data[4]{};
  Raise();
  limits[0] = 1;
  return data[limits[0]];
}
""")
    sources = [first, second, caller]
    for order in (sources, sources[::-1], [second, first, caller]):
        report = json.loads(run("--json", *order, "--", expected=1).stdout)
        found = sorted((Path(f["at"].rsplit(":", 2)[0]).name, line(f), f["rule"]) for f in report["findings"])
        assert found == [("caller.cpp", 14, "CC009"), ("second.cpp", 6, "CC001")], found
        assert sum(f["name"] == "main" for f in report["functions"]) == 2, report
        # Nothing says which body the call reaches.
        assert {f["name"]: f["status"] for f in report["functions"]}["PassOn"] == "partial", report


check_suite(fixtures)
check_suite(fixtures.with_name("extensions.cpp"))
with tempfile.TemporaryDirectory() as temp:
    check_cli(Path(temp))
    check_passive(Path(temp))
    check_vector_reference(Path(temp))
    check_return_trace(Path(temp))
    check_retained_slot(Path(temp))
    check_reference_gaps(Path(temp))
    check_later_reference_writes(Path(temp))
    check_cleanup(Path(temp))
    check_linking(Path(temp))
    check_shared_names(Path(temp))
