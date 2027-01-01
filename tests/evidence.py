"""Compare emitted evidence against independent ownership, UB and synchronization controls."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = sys.argv[1]
tests = Path(__file__).resolve().parent

usage = subprocess.check_output([binary, "--help"], text=True)
for term in ("--focus=Dispatch", "Function::local", "file:line", "compile_commands.json",
             "evidence_diff.py", "Exit codes", "truncation", "missing_headers", "-Iinclude"):
    assert term in usage, term


def run(*args, expected=0):
    result = subprocess.run([binary, *args], capture_output=True, text=True, timeout=45)
    assert result.returncode == expected, (args, result.stderr, result.stdout[:1000])
    return json.loads(result.stdout)


def analyze(*sources, expected=0, focus=None):
    args = [*sources, "--", "-std=c++20"]
    opts = ["--evidence"]
    if focus:
        opts.append("--focus=" + focus)
    result = run(*opts, *args, expected=expected)
    assert result["schema"] == "cppcatch.evidence.v1"
    if not focus:
        reference = run("--json", *args, expected=expected)
        for key in ("findings", "parse_error"):
            assert result[key] == reference[key]
        for key in ("functions", "race_coverage"):
            assert len(reference[key]) == len(result[key])
            for old, new in zip(reference[key], result[key], strict=True):
                assert old.items() <= new.items(), (old, new)
    assert not result["provenance"]["incomplete"]
    for item in result["provenance"]["files"]:
        assert hashlib.sha256(Path(item["path"]).read_bytes()).hexdigest() == item["sha256"]
    return result


def named(result, name):
    return next(fn for fn in result["functions"] if fn["name"] == name)


with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    header, factory, app = (base / name for name in ("item.hpp", "factory.cpp", "app.cpp"))
    header.write_text("struct Item { int id; }; Item *Create(); void Destroy(Item *);\n")
    factory.write_text("""#include "item.hpp"
Item *Create() { return new Item{1}; }
void Destroy(Item *p) { delete p; }
""")
    app.write_text("""#include "item.hpp"
struct Queue {
  Item *current{};
  bool TryPush(Item *p, bool ready) {
    if (!ready) return false;
    current = p;
    return true;
  }
  Item *Pop() {
    auto p = current;
    current = nullptr;
    return p;
  }
};
int Dispatch(bool ready) {
  Queue queue;
  auto *p = Create();
  if (!queue.TryPush(p, ready)) {
    Destroy(p);
    return 0;
  }
  auto *q = queue.Pop();
  auto id = q->id;
  Destroy(q);
  return id;
}
void Unrelated() {}
""")
    good = analyze(app, factory)
    focused = analyze(app, factory, focus="Destroy")
    query = analyze(app, factory, focus="Dispatch::q")
    assert [f["name"] for f in query["functions"]] == ["Dispatch"]
    assert named(good, "Queue::TryPush")["observations"][0]["field"] == "Queue::current"
    assert focused == analyze(app, factory, focus="Destroy")
    assert {fn["name"] for fn in focused["functions"]} == {"Destroy", "Dispatch"}
    site = named(focused, "Destroy")["at"]
    for selector in (site, f"{factory}:3", f"{os.path.relpath(factory)}:3"):
        selected = analyze(app, factory, focus=selector)
        assert selected["focus"] == selector
        assert selected["functions"] == focused["functions"]
    assert not analyze(app, factory, focus=f"{factory}:3:99", expected=2)["functions"]
    empty = subprocess.run([binary, "--evidence", "--focus=", app, "--", "-std=c++20"],
                           capture_output=True, text=True)
    assert empty.returncode == 2 and "nonempty selector" in empty.stderr
    assert {Path(item["path"]) for item in good["provenance"]["files"]} == {app, factory, header}
    root = named(focused, "Dispatch")
    assert root["status"] == "complete" and not root["truncated"], root
    assert len(root["paths"]) == 2, root
    assert len(json.dumps(root)) < 6000
    assert {path["guards"][0]["when"] for path in root["paths"]} == {
        "condition is false", "condition is true"}
    for path in root["paths"]:
        events = path["events"]
        created = [e for e in events if e.get("in") == "Create"]
        destroyed = [e for e in events if e.get("in") == "Destroy"]
        assert created and destroyed and created[0]["object"] == destroyed[-1]["object"], path
        accepted = any(e["op"] == "return_true" for e in events)
        assert accepted == (path["guards"][0]["when"] == "condition is false")
        assert accepted != any(e["op"] == "return_false" for e in events)
        assert accepted == any(e["op"] == "store_field" and e["symbol"] == "Queue::current"
                               for e in events)
        assert accepted == any(e["op"] == "clear_field" for e in events)
        assert accepted == ("Dispatch::q" in destroyed[-1]["alias_slots"])
    assert not analyze(app, factory, focus="missing", expected=2)["functions"]
    partial = analyze(app, focus="Dispatch")
    assert "opaque call" in named(partial, "Dispatch")["reasons"]
    app.write_text(app.read_text().replace("return id;", "return q->id;"))
    bug = analyze(app, factory, expected=1)
    assert [f["rule"] for f in bug["findings"]] == ["CC001"]
    before, after = base / "before.json", base / "after.json"
    before.write_text(json.dumps(good))
    after.write_text(json.dumps(bug))
    diff = tests.parent / "tools" / "evidence_diff.py"
    delta = json.loads(subprocess.check_output([sys.executable, diff, before, after], timeout=10))
    assert "CC001" in json.dumps(delta), delta
    assert delta["status"] == "incomplete" and delta["incomplete_reasons"]
    header.write_text(header.read_text() + "// saved after analysis\n")
    stale = json.loads(subprocess.check_output([sys.executable, diff, before, after], timeout=10))
    assert any(g["kind"] == "stale_current_file" for g in stale["incomplete_reasons"])
    missing = analyze(app, focus="Dispatch")
    after.write_text(json.dumps(missing))
    before.write_text(json.dumps(bug))
    lost = json.loads(subprocess.check_output([sys.executable, diff, before, after], timeout=10))
    assert lost["findings"]["vanished_unverified"], lost
    app.write_text("void Many() {\n" + "  { auto p = new int; delete p; }\n" * 60 + "}\n")
    many = named(analyze(app), "Many")
    assert many["truncated"] and len(many["paths"][0]["events"]) <= 48, many
    app.write_text("int broken( {")
    assert run("--evidence", app, "--", "-std=c++20", expected=2)["parse_error"]

    # Follow one allocation through distinct containers of the same type.
    pipeline = """#include "item.hpp"
struct Storage {
  Item *item{};
  void Put(Item *p) { item = p; }
  Item *Pop() { auto p = item; item = nullptr; return p; }
};
struct Queue {
  Item *item{};
  bool TryPush(Item *p, bool ready) {
    if (!ready) return false;
    item = p;
    return true;
  }
  Item *Consume() { auto p = item; item = nullptr; return p; }
};
int Deliver(bool ready) {
  Storage pending, active, distribution;
  Queue queue;
  pending.Put(Create());
  auto p = pending.Pop();
  if (!queue.TryPush(p, ready)) { Destroy(p); return 0; }
  auto q = queue.Consume();
  active.Put(q);
  distribution.Put(q);
  auto subscriber = [q] { return q->id; };
  distribution.Pop();
  Destroy(active.Pop());
  return subscriber();
}
"""
    for borrow in (True, False):
        app.write_text(pipeline if borrow else pipeline.replace("[q] { return q->id;", "[id=q->id] { return id;"))
        result = analyze(app, factory, focus="Deliver", expected=int(borrow))
        assert [f["rule"] for f in result["findings"]] == (["CC001"] if borrow else [])
        root = named(result, "Deliver")
        assert root["status"] == "complete" and not root["truncated"], root
        assert len(root["paths"]) == 2
        for path in root["paths"]:
            events = path["events"]
            puts = [e for e in events if e.get("symbol") == "Storage::Put"]
            accepted = any(e["op"] == "return_true" for e in events)
            expected = ["pending", "active", "distribution"] if accepted else ["pending"]
            assert [e.get("receiver") for e in puts] == expected, events
            assert all(e["object"] == "A1" for e in puts)
            assert [e["object"] for e in events if e["op"] == "delete_scalar"] == ["A1"]
            assert any(e["op"] == "CC001" for e in events) == (accepted and borrow)

    # Deterministic replay of callback execution before and after destruction.
    app.write_text("""struct Order { int id; };
Order *Make() { return new Order{1}; }
void Destroy(Order *p) { delete p; }
int PendingSubscriber() {
  auto *p = Make();
  auto callback = [p] { return p->id; };
  Destroy(p);
  return callback();
}
int Drained() {
  auto *p = Make();
  auto callback = [p] { return p->id; };
  const int id = callback();
  Destroy(p);
  return id;
}
int Copied() {
  auto *p = Make();
  auto callback = [id=p->id] { return id; };
  Destroy(p);
  return callback();
}
""")
    callbacks = analyze(app, expected=1)
    assert [bug["rule"] for bug in callbacks["findings"]] == ["CC001"]
    assert callbacks["findings"][0]["at"].endswith(":8:10")
    for name, mode in (("PendingSubscriber", "pointer_copy"), ("Drained", "pointer_copy"),
                       ("Copied", "scalar_copy")):
        fn = named(callbacks, name)
        assert fn["status"] == "complete" and fn["observations"][0]["mode"] == mode
        assert fn["paths"] and any(e.get("in") == "Destroy" for e in fn["paths"][0]["events"])

    app.write_text("""#include <vector>
#include <memory>
struct Order { int id; };
template<typename Callback> void Post(Callback) {}
void Borrow(Order *order) { Post([order] { return order->id; }); }
void Snapshot(Order *order) { Post([id = order->id] { return id; }); }
void Store(std::vector<Order *> &items, Order *order) { items.push_back(order); }
int Live() {
  auto owner = std::make_shared<int>(2);
  auto alias = owner.get();
  auto other = owner;
  owner.reset();
  return *alias;
}
int Dead() {
  auto owner = std::make_shared<int>(2);
  auto alias = owner.get();
  auto other = owner;
  owner.reset();
  other.reset();
  return *alias;
}
void Conflict() {
  auto p = new int;
  std::shared_ptr<int> a(p), b(p);
}
int Bounds() { int a[2]{}; return a[2]; }
""")
    report = analyze(app, expected=1)
    assert {bug["rule"] for bug in report["findings"]} == {"CC001", "CC008", "CC009"}
    assert named(report, "Borrow")["observations"][0]["mode"] == "pointer_copy"
    assert named(report, "Borrow")["observations"][0]["argument_to"] == "Post"
    assert named(report, "Snapshot")["observations"][0]["mode"] == "scalar_copy"
    assert named(report, "Store")["observations"][0]["unknown"]
    live = named(report, "Live")
    assert live["status"] == "complete" and not live["truncated"]
    events = live["paths"][0]["events"]
    assert {e["group"] for e in events if "group" in e} == {"G1"}, events
    assert "alias" in {e.get("symbol") for e in events}, events
    ops = [e["op"] for e in events]
    assert ops.index("drop") < ops.index("use") < ops.index("release_final")
    assert events[-1]["alias_slots"] == ["Live::alias"]
    assert named(report, "Conflict")["paths"][0]["events"][-1]["op"] == "CC008"
    dead = named(report, "Dead")["paths"][0]["events"]
    assert [e["op"] for e in dead][-3:] == ["release_final", "use", "CC001"]

    # Resolve header spellings against the compile command's working directory.
    inc = base / "inc"
    inc.mkdir()
    (inc / "helper.hpp").write_text("inline int *MakeValue() { return new int{1}; }\n")
    app.write_text('#include "helper.hpp"\nvoid Run() { delete MakeValue(); }\n')
    factory.write_text('#include "inc/../inc/helper.hpp"\nvoid Again() { delete MakeValue(); }\n')
    db = [{"directory": tmp, "file": f.name,
           "arguments": ["clang++", "-std=c++20", "-Iinc", "-c", f.name]} for f in (app, factory)]
    (base / "compile_commands.json").write_text(json.dumps(db))
    files = run("--headers", "--evidence", "-p", base, app, factory)
    assert len(files["provenance"]["files"]) == 3, files
    assert all(Path(fn["at"].rsplit(":", 2)[0]).is_absolute() for fn in files["functions"])
    assert all(e["at"].startswith("@") for fn in files["functions"]
               for path in fn["paths"] for e in path["events"])
    after.write_text(json.dumps(files))
    delta = json.loads(subprocess.check_output([sys.executable, diff, after, after], timeout=10))
    assert delta["status"] == "unchanged", delta

    app.write_text("""#include <thread>
int shared;
void Worker() { shared = 1; }
void Direct() { std::thread t(Worker); shared = 2; t.join(); }
void Indirect() { std::thread t([] { Worker(); }); shared = 2; t.join(); }
""")
    workers = analyze(app, focus="Worker", expected=1)
    assert {f["name"] for f in workers["race_coverage"]} == {"Direct", "Indirect"}, workers
    assert [f["rule"] for f in workers["findings"]] == ["CC010", "CC010"]
    factory.write_text("""#include <mutex>
std::mutex gate;
int shared;
void Worker() { std::lock_guard lock(gate); shared = 1; }
""")
    app.write_text("""#include <thread>
extern int shared;
void Worker();
void Launch() { std::thread t(Worker); shared = 2; t.join(); }
""")
    cross = analyze(app, factory, focus="Worker", expected=1)
    accesses = cross["race_coverage"][0]["accesses"]
    assert any(a["locks"] == ["L1/gate"] for a in accesses), cross

    # The call edge must survive even if the race model cannot bind the argument.
    app.write_text("""#include <thread>
struct Big { int a; int b; };
int g = 0;
void Local(Big b) { g = b.a; }
void Remote(Big);
int *External();
void First() { Big b{1, 2}; std::thread t(Local, b); g = 3; t.join(); }
void Second() { Big b{1, 2}; std::thread t(Remote, b); g = 3; t.join(); }
void Third() { std::thread t([] { External(); }); g = 3; t.join(); }
""")
    factory.write_text("""struct Big { int a; int b; };
extern int g;
void Remote(Big b) { g = b.a; }
int *External() { g = 1; return &g; }
""")
    for target, launcher in (("Local", "First"), ("Remote", "Second"), ("External", "Third")):
        report = analyze(app, factory, focus=target)
        assert any(r["name"] == launcher and r["status"] == "unsupported" and r["reason"]
                   for r in report["race_coverage"]), report

    app.write_text("""#include <functional>
#include <map>
#include <memory>
#include <vector>
struct Holder {
  int *cur;
  std::vector<int*> values;
  Holder(int *p) : cur(p) {}
  void Add(int *p) { values.push_back(p); }
};
void Post(std::function<void()>);
void Nested(Holder &h, int *p) {
  Post([&] { h.cur = p; Post([p] { ++*p; }); });
}
void Index(std::map<int, int*> &m, int *p) { m[1] = p; }
void Clear(std::vector<int*> &v) { delete v.back(); }
bool Empty(std::vector<int*> &v) { return v.empty(); }
void Weak() {
  auto owner = std::make_shared<int>(2);
  std::weak_ptr<int> observer = owner;
  auto raw = owner.get();
  owner.reset();
}
struct Field { int *ptr; };
void Alias() { Field f{}; auto p = new int; f.ptr = p; delete p; }
void SwapInts(int a, int b) { std::swap(a, b); }
template<class T> void Helper(T) {}
void Instantiate() { Helper(1); Helper(1.0); }
""")
    edges = analyze(app)
    assert named(edges, "Holder::Holder")["observations"][0]["field"] == "Holder::cur"
    assert named(edges, "Holder::Add")["observations"][0]["symbol"] == "Holder::values"
    nested = named(edges, "Nested")["observations"]
    assert any(o.get("field") == "Holder::cur" for o in nested), nested
    assert any(o.get("argument_to") == "Post" and o["mode"] == "pointer_copy"
               and o.get("unknown") for o in nested), nested
    assert named(edges, "Index")["observations"][0]["symbol"] == "m"
    assert named(edges, "Index")["observations"][0]["assigned_pointer"] == "p"
    assert named(edges, "Holder::Add")["observations"][0]["pointer_argument"] == "p"
    assert named(edges, "Clear")["observations"][0]["result_use"] == "delete_scalar"
    assert not named(edges, "Empty")["observations"]
    assert not named(edges, "SwapInts")["paths"]
    for fn, expected in (("Weak", ["Weak::raw"]), ("Alias", ["Alias::p", "Field::ptr"])):
        releases = [e["alias_slots"] for e in named(edges, fn)["paths"][0]["events"]
                    if "alias_slots" in e]
        assert releases == [expected], (fn, releases)
    helpers = analyze(app, focus="Helper")
    assert sum(f["name"] == "Helper" for f in helpers["functions"]) == 2
    after.write_text(json.dumps(helpers))
    delta = json.loads(subprocess.check_output([sys.executable, diff, after, after], timeout=10))
    assert delta["status"] == "unchanged", delta

    app.write_text("""#include "cop_missing.hpp"
#include <thread>
int Local() { return 4; }
void Joined() {
  int x{};
  std::thread worker([&] { ++x; });
  worker.join();
}
""")
    recovered = run("--evidence", app, "--", "-std=c++20", expected=2)
    assert recovered["parse_error"] and recovered["provenance"]["incomplete"]
    assert recovered["missing_headers"] == [{"source": str(app), "header": "cop_missing.hpp"}]
    assert recovered["limits"] and named(recovered, "Local")["status"] == "partial"
    joined_memory = named(recovered, "Joined")
    assert joined_memory["status"] == "skipped" and "missing headers in analysis inputs" in joined_memory["reasons"]
    race = next(r for r in recovered["race_coverage"] if r["name"] == "Joined")
    assert race["status"] == "unsupported" and "missing headers" in race["reason"], race
    after.write_text(json.dumps(recovered))
    delta = json.loads(subprocess.check_output([sys.executable, diff, after, after], timeout=10))
    assert delta["status"] == "incomplete", delta

races = analyze(tests / "races.cpp", expected=1)
by_name = {r["name"]: r for r in races["race_coverage"]}
for name in ("Guarded", "DifferentLocks", "Joined"):
    assert by_name[name]["status"] == "checked" and not by_name[name]["truncated"]
    assert all(worker["join"] for worker in by_name[name]["intervals"])
for name, count in (("Guarded", 1), ("DifferentLocks", 2)):
    accesses = by_name[name]["accesses"]
    assert len({a["worker"] for a in accesses}) == 2
    assert len({lock for a in accesses for lock in a["locks"]}) == count
joined = by_name["Joined"]
assert joined["intervals"][0]["end"] < next(a["step"] for a in joined["accesses"] if not a["worker"])
assert any(r["status"] == "unsupported" and r["reason"] for r in by_name.values())
