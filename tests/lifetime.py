"""Check where an escaping address expires and where the caller first uses it."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


SOURCE = """#include <cstdio>
#include <memory>
#include <vector>

// Stack and static storage leave different obligations for the lambda's caller.
int StackLambda()
{
  auto format = [](int p_id)
  {
    char text[24];
    std::snprintf(text, sizeof(text), "user-%04d", p_id);
    const char *result = text;
    return result; // CC002
  };
  return format(42)[0]; // CC001
}
int StaticLambda()
{
  auto format = [](int p_id)
  {
    static char text[24];
    std::snprintf(text, sizeof(text), "user-%04d", p_id);
    const char *result = text;
    return result;
  };
  return format(42)[0];
}

// A copied address stays stale, but overwriting it before use is safe.
int *ExpiredVector()
{
  std::vector<int> values{1, 2};
  return values.data(); // CC002
}
int ReadCopy()
{
  const auto *values = ExpiredVector();
  const auto *copy = values;
  return copy[1]; // CC001
}
int Replace()
{
  auto *values = ExpiredVector();
  std::vector<int> fresh{3, 4};
  values = fresh.data();
  return values[1];
}

// Aggregate initialization also evaluates the default member initializer.
struct Shared
{
  std::shared_ptr<int> value_ = std::make_shared<int>(5);
};
int AfterLastOwner()
{
  Shared item{};
  const auto *value = item.value_.get();
  item.value_.reset();
  return *value; // CC001
}
int StillOwned()
{
  Shared item{};
  const auto keep = item.value_;
  const auto *value = item.value_.get();
  item.value_.reset();
  return *value;
}
"""


HEADER = """#include <memory>
class Store final
{
public:
  const int *Get() const;
  void Clear();

private:
  std::unique_ptr<int> value_ = std::make_unique<int>(4);
};
class Reader final
{
public:
  void Watch(const Store &p_store);
  int Read() const;

private:
  const int *value_{};
};
"""

METHODS = """#include "store.hpp"
const int *Store::Get() const
{
  return value_.get();
}
void Store::Clear()
{
  value_.reset();
}
void Reader::Watch(const Store &p_store)
{
  value_ = p_store.Get();
}
int Reader::Read() const
{
  return *value_;
}
"""

CLIENTS = """#include "store.hpp"
// A borrow crosses two classes through methods defined in another translation unit.
int AfterDestruction()
{
  Reader reader;
  {
    Store store;
    reader.Watch(store);
  }
  return reader.Read(); // CC001
}
int AfterReset()
{
  Reader reader;
  Store store;
  reader.Watch(store);
  store.Clear();
  return reader.Read(); // CC001
}
int AfterRebinding()
{
  Reader reader;
  Store first, second;
  reader.Watch(first);
  reader.Watch(second);
  first.Clear();
  return reader.Read();
}
"""


def line(item):
    return int(item["at"].rsplit(":", 2)[1])


def path(item):
    return Path(item["at"].rsplit(":", 2)[0])


def analyze(*sources, expected=1):
    result = subprocess.run([sys.argv[1], "--json", *sources, "--", "-std=c++20"],
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == expected, (result.returncode, result.stderr, result.stdout[:2000])
    report = json.loads(result.stdout)
    assert not report["parse_error"]
    return report


def check_findings(report, source, functions):
    assert {f["name"] for f in report["functions"]} == functions, report["functions"]
    assert all(f["status"] == "complete" for f in report["functions"]), report["functions"]
    expected = [(i, row.split()[-1]) for i, row in enumerate(source.read_text().splitlines(), 1)
                if " // CC" in row]
    findings = report["findings"]
    assert all(path(f) == source for f in findings), findings
    assert [(line(f), f["rule"]) for f in findings] == expected, findings
    return findings


with tempfile.TemporaryDirectory() as directory:
    folder = Path(directory)
    source = folder / "lifetime.cpp"
    source.write_text(SOURCE)
    findings = check_findings(analyze(source), source, {
        "StackLambda", "StaticLambda", "ExpiredVector", "ReadCopy", "Replace",
        "AfterLastOwner", "StillOwned"})
    for escape, use in (findings[:2], findings[2:4]):
        assert use["notes"][:-1] == escape["notes"], use
        returned = use["notes"][-1]
        assert (line(returned), returned["message"]) == (
            line(escape), "expired address returned here"), use

    (folder / "store.hpp").write_text(HEADER)
    methods = folder / "store.cpp"
    methods.write_text(METHODS)
    clients = folder / "clients.cpp"
    clients.write_text(CLIENTS)
    callers = {"AfterDestruction", "AfterReset", "AfterRebinding"}
    functions = callers | {"Reader::Read", "Reader::Watch", "Store::Clear", "Store::Get"}
    for order in ((methods, clients), (clients, methods)):
        uses = check_findings(analyze(*order), clients, functions)
        for use, released_in in zip(uses, (clients, methods), strict=True):
            history = [(path(n), n["message"]) for n in use["notes"]]
            assert history[-3:] == [(methods, "borrowed here"),
                                    (released_in, "last owner released the object"),
                                    (methods, "reached inside the called function")], use
    alone = analyze(clients, expected=0)
    assert not alone["findings"], alone
    assert {f["name"] for f in alone["functions"]} == callers, alone
    assert all(f["status"] == "partial" and f["reasons"] == ["opaque call"]
               for f in alone["functions"]), alone
