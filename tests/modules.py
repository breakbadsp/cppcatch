"""Analyze named C++20 module exports and helpers with module linkage."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


binary, clang = sys.argv[1:]


def analyze(directory, *sources, expected):
    result = subprocess.run(
        [binary, "-p", directory, "--json", *(directory / name for name in sources)],
        text=True, capture_output=True, timeout=30)
    assert result.returncode == expected, (result.stderr, result.stdout)
    report = json.loads(result.stdout)
    assert report["parse_error"] == (expected == 2), report
    return report


def location(item):
    path, line, _ = item["at"].rsplit(":", 2)
    return Path(path).name, int(line)


with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    (directory / "operations.cppm").write_text("""export module operations;
void Drop(int *p_value);
void Store(int *p_value);
export void Release(int *p_value)
{
  Drop(p_value);
}
export void Write(int *p_value)
{
  Store(p_value);
}
export struct Resource
{
  void Dispose(int *p_value)
  {
    Release(p_value);
  }
};
""")
    (directory / "operations.cpp").write_text("""module operations;
void Drop(int *p_value)
{
  delete p_value;
}
void Store(int *p_value)
{
  *p_value = 1;
}
""")
    (directory / "app.cpp").write_text("""#include <thread>
import operations;
int Stale()
{
  int *const value = new int(2);
  Release(value);
  return *value;
}
void Live()
{
  int *const value = new int(2);
  Write(value);
  Resource resource;
  resource.Dispose(value);
}
void Race()
{
  int value = 0;
  std::jthread worker{Write, &value};
  value = 2;
}
void Joined()
{
  int value = 0;
  std::jthread worker{Write, &value};
  worker.join();
  value = 2;
}
// This global function must never satisfy the module's private declaration.
void Store(int *)
{
}
""")
    # The source paths are relative in the database but absolute in the PCM.
    flags = [clang, "-std=c++20"]
    module = [*flags, "--precompile", "operations.cppm", "-o", "operations.pcm"]
    subprocess.run(module, cwd=directory, check=True, timeout=30)
    use = [*flags, "-fmodule-file=operations=operations.pcm", "-c"]
    commands = {"operations.cppm": module, "operations.cpp": [*use, "operations.cpp"],
                "app.cpp": [*use, "app.cpp"]}
    database = [{"directory": temp, "file": name, "arguments": args}
                for name, args in commands.items()]
    (directory / "compile_commands.json").write_text(json.dumps(database))
    for order in (commands, reversed(commands)):
        report = analyze(directory, *order, expected=1)
        memory_functions = [f for f in report["functions"] if f["name"] not in {"Race", "Joined"}]
        assert sorted(f["name"] for f in memory_functions) == [
            "Drop", "Live", "Release", "Resource::Dispose", "Stale", "Store", "Store", "Write"], report
        assert all(f["status"] == "complete" for f in memory_functions), report
        assert {(f["name"], f["status"], f["workers"]) for f in report["race_coverage"]} == {
            ("Race", "checked", 1), ("Joined", "checked", 1)}, report
        memory, race = report["findings"]
        assert (memory["rule"], location(memory)) == ("CC001", ("app.cpp", 7)), memory
        assert [location(n) for n in memory["notes"]] == [
            ("app.cpp", 5), ("operations.cpp", 4)], memory
        assert (race["rule"], location(race)) == ("CC010", ("app.cpp", 20)), race
        assert [location(n) for n in race["notes"]] == [
            ("operations.cpp", 8), ("operations.cppm", 10), ("app.cpp", 19)], race

    result = subprocess.run(
        [binary, "-p", directory, "--evidence", "--focus=Drop",
         *(directory / name for name in commands)], text=True, capture_output=True, timeout=30)
    assert result.returncode == 1, result.stderr
    evidence = json.loads(result.stdout)
    assert [f["rule"] for f in evidence["findings"]] == ["CC001"]
    assert not evidence["provenance"]["incomplete"]
    assert "operations.pcm" in {Path(f["path"]).name for f in evidence["provenance"]["files"]}
    stale = next(f for f in evidence["functions"] if f["name"] == "Stale")
    assert any(e.get("in") == "Drop" for path in stale["paths"] for e in path["events"]), stale
    missing = analyze(directory, "app.cpp", "operations.cppm", expected=0)
    assert not missing["findings"], missing
    stale = next(f for f in missing["functions"] if f["name"] == "Stale")
    assert stale["status"] == "partial" and stale["reasons"] == ["opaque call"], stale
    assert {(f["name"], f["status"], f["reason"]) for f in missing["race_coverage"]} == {
        ("Race", "unsupported", "missing thread definition"),
        ("Joined", "unsupported", "missing thread definition")}, missing
    (directory / "operations.pcm").unlink()
    analyze(directory, "app.cpp", expected=2)
