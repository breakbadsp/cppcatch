"""Drive project discovery without invoking a build system or the target compiler."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()


def tree():
    return {path: path.read_bytes() if path.is_file() else None for path in root.rglob("*")}


def invoke(*args, expected=0):
    before = tree()
    result = subprocess.run([binary, *args], cwd=root, text=True, capture_output=True, timeout=20,
                            env={**os.environ, "COP_ROOT": str(root)})
    assert tree() == before, (args, "project modified")
    assert result.returncode == expected, (args, result.returncode, result.stderr, result.stdout[:900])
    return result


def report(*args, expected=0):
    return json.loads(invoke(*args, expected=expected).stdout)


def config(*args, expected=0):
    return report("--show-config", *args, expected=expected)


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder).resolve()
    usage = invoke("--help").stdout
    for name in ("--project", "--module", "--makefile", "--show-config"):
        assert name in usage
    assert config("--project", ".", expected=2)["incomplete"]
    (root / "src").mkdir()
    (root / "inc").mkdir()
    (root / "inc" / "type.hpp").write_text("struct Item { int id; }; void Drop(Item*);\n")
    client = root / "src" / "client.cpp"
    client.write_text("""#include "type.hpp"
#if !defined(CLIENT) || defined(WORKER) || defined(OLD) || __cplusplus < 202002L
#error wrong client configuration
#endif
int Read() {
  Item* item = new Item{4};
  Drop(item);
  return item->id;
}
""")
    worker = root / "src" / "worker.cpp"
    worker.write_text("""#include "type.hpp"
#if !defined(WORKER) || defined(CLIENT)
#error wrong worker configuration
#endif
void Drop(Item* p) { delete p; }
""")
    (root / "ignored.cpp").write_text('#error not a selected source\n')
    make = root / "Makefile"
    make.write_text("include modules.mk\nall:\n\ttouch called\n")
    fragment = root / "modules.mk"
    fragment.write_text("""ROOT := $(COP_ROOT)
DIR ?= src
DIR ?= wrong
CPPFLAGS += -I$(ROOT)/inc -DOLD
CXXFLAGS := -std=c++20
CXXFLAGS += -UOLD
Client_SRCS = \\
  $(DIR)/client.cpp
Client_CPPFLAGS += -DCLIENT
Worker_SOURCES = ${DIR}/worker.cpp
Worker_CXXFLAGS = -DWORKER
""")
    opts = ("--project", ".")
    files = config(*opts)["files"]
    assert [Path(row["file"]) for row in files] == [client, worker], files
    assert [row["module"] for row in files] == ["Client", "Worker"]
    assert files[0]["flags"] == ["-I" + str(root / "inc"), "-DOLD", "-std=c++20", "-UOLD", "-DCLIENT"]
    assert config("--makefile", "modules.mk", "--module", "Worker")["files"] == [files[1]]
    assert config(*opts, "--makefile", "modules.mk", "--module", "Absent", expected=2)["files"] == []
    invoke(*opts, "-p", ".", expected=2)
    invoke(*opts, client, expected=2)
    invoke("--module", "Worker", expected=2)
    full = report(*opts, "--evidence", "--focus=Read", expected=1)
    assert [f["rule"] for f in full["findings"]] == ["CC001"] and not full["parse_error"]
    assert not full["provenance"]["incomplete"] and full["project"]["source_count"] == 2
    with fragment.open("a") as stream:
        stream.write("Client_DEPS := Worker\nWorker_DEPS := Client\n")
    assert config(*opts, "--module", "Client")["files"] == files
    assert report(*opts, "--module", "Client", "--json", expected=1)["findings"] == full["findings"]
    fragment.write_text(fragment.read_text().split("Client_DEPS")[0])
    client.write_text(client.read_text().replace("Drop(item);\n  return item->id;",
                                                 "int saved = item->id; Drop(item); return saved;"))
    clean = report(*opts, "--json")
    assert not clean["findings"] and not clean["parse_error"]
    assert report(*opts, "--module", "Client", "--json")["functions"][0]["status"] == "partial"
    make.write_text("include modules.mk\ninclude Makefile\nX := $(shell touch called)\n"
                    "Y := $(UNKNOWN)\nall:\n\ttouch called\n")
    partial = report(*opts, "--evidence", expected=2)
    assert partial["project"]["incomplete"] and partial["provenance"]["incomplete"]
    assert "shell" in str(partial["project"]["warnings"])
    assert not any(f["status"] == "complete" for f in partial["functions"])
    assert not (root / "called").exists()

    make.write_text("SOURCES := $(wildcard src/*.cpp)\n")
    assert [Path(f["file"]) for f in config(*opts)["files"]] == [client, worker]

    cmake = root / "CMakeLists.txt"
    cmake.write_text("""project(Orders)
set(CMAKE_CXX_STANDARD 20)
set(files src/client.cpp)
add_executable(app ${files})
target_include_directories(app PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/inc")
target_compile_definitions(app PRIVATE CLIENT)
add_library(worker src/worker.cpp)
target_include_directories(worker PRIVATE inc)
target_compile_options(worker PRIVATE -DWORKER)
""")
    assert config(*opts)["system"] == "cmake"
    assert not report(*opts, "--json")["parse_error"]
    assert config(*opts, "--module", "worker")["source_count"] == 1
    with cmake.open("a") as stream:
        stream.write('execute_process(COMMAND touch called)\nif(UNKNOWN)\nadd_executable(test ignored.cpp)\nendif()\n')
    assert config(*opts, expected=2)["source_count"] == 2

    build = root / "build"
    build.mkdir()
    ninja = build / "build.ninja"
    ninja.write_text("""rule CXX
  command = touch called
build CMakeFiles/app.dir/client.cpp.o: CXX ../src/client.cpp || stamp
  DEFINES = -DCLIENT
  FLAGS = -std=c++20
  INCLUDES = -I../inc
build CMakeFiles/worker.dir/worker.cpp.o: CXX ../src/worker.cpp
  FLAGS = -DWORKER -I../inc
""")
    assert config(*opts)["system"] == "ninja"
    assert config(*opts, "--module", "worker")["files"][0]["module"] == "worker"
    assert not report(*opts, "--json")["parse_error"]
    flags = root / "compile_flags.txt"
    flags.write_text("-DWORKER\n-Iinc\n")
    assert config(*opts)["system"] == "flags"
    assert config(*opts, "--module", "src")["source_count"] == 2
    flags.unlink()
    db = build / "compile_commands.json"
    db.write_text(json.dumps([{"directory": str(build), "file": "../src/client.cpp",
                               "arguments": ["nonexistent", "-I../inc", "-std=c++20", "-c",
                                             "../src/client.cpp", "-o", "CMakeFiles/app.dir/c.o",
                                             "-MJ", "out.json", "--serialize-diagnostics", "out.dia"]}]))
    assert config(*opts)["system"] == "database"
    for extra in (("--extra-arg=-DCLIENT",), ("--", "-DCLIENT")):
        assert not report(*opts, "--json", "--module", "app", *extra)["parse_error"]
    db.write_text("invalid")
    assert config(*opts, expected=2)["incomplete"]
