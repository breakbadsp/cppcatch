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
  command = touch called && c++ $DEFINES $INCLUDES $FLAGS -c $in -o $out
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

with tempfile.TemporaryDirectory() as folder:
    root = Path(folder).resolve()
    for part in ("one", "two"):
        directory = root / part / "src"
        directory.mkdir(parents=True)
        (directory / "helper.cpp").write_text("int Value(){return 3;}\n")
    (root / "compile_flags.txt").write_text("-std=c++20\n")
    assert config(*opts, "--module", "src", expected=2)["source_count"] == 0
    assert config(*opts, "--module", "one/src")["source_count"] == 1
    (root / "Makefile").write_text("""DIR := one
Direct_SRCS := main.c
Direct_SRCS += $(DIR)/src/helper.cpp
Lazy_SRCS = $(DIR)/src/helper.cpp
DIR := two
""")
    (root / "main.c").write_text("""#if defined(CXX_ONLY) || !defined(C_ONLY) || __STDC_VERSION__ != 201112L
#error wrong C flags
#endif
int C(void) { return 1; }
""")
    (root / "one/src/helper.cpp").write_text("""#if defined(C_ONLY) || !defined(CXX_ONLY) || __cplusplus < 202002L
#error wrong C++ flags
#endif
int CPP() { return 2; }
""")
    direct = config("--makefile", "Makefile", "--module", "Direct")
    assert [Path(item["file"]).relative_to(root).as_posix() for item in direct["files"]] == [
        "main.c", "one/src/helper.cpp"]
    assert config("--makefile", "Makefile", "--module", "Lazy")["files"][0]["file"].endswith("two/src/helper.cpp")
    (root / "CMakeLists.txt").write_text("""project(Mixed C CXX)
set(CMAKE_C_FLAGS "-DC_ONLY")
set(CMAKE_CXX_FLAGS "-DCXX_ONLY")
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(src one/src/helper.cpp)
set(saved ${src})
set(src two/src/helper.cpp)
add_library(${PROJECT_NAME} main.c ${saved})
target_compile_features(Mixed PRIVATE c_std_90 cxx_std_14)
""")
    languages = config("--project", "CMakeLists.txt")["files"]
    assert [[f for f in row["flags"] if f.startswith("-std=")] for row in languages] == [
        ["-std=c11"], ["-std=c++20"]]
    mixed = report("--project", "CMakeLists.txt", "--json")
    assert {fn["name"] for fn in mixed["functions"]} == {"CPP", "C"}
    assert not mixed["parse_error"]
    (root / "build.ninja").write_text("""FLAGS = -DOLD
rule cc
  command = c++ $FLAGS -c $in -o $out
build one.o: cc one/src/helper.cpp
  FLAGS = -DNEW
build two.o: cc two/src/helper.cpp
""")
    rows = config("--project", "build.ninja")["files"]
    assert [row["flags"] for row in rows] == [["-DNEW"], ["-DOLD"]]
    (root / "main.cpp").write_text("""#include <common.hpp>
#if defined(OLD) || !defined(NEW)
#error wrong precedence
#endif
int Main() { return 0; }
""")
    (root / "common.hpp").write_text("")
    (root / "rules.ninja").write_text("""rule cxx
  command = c++ $FLAGS ${DEFINES} $cflags $cxxflags -c $in -o $out
""")
    (root / "build.ninja").write_text("""include rules.ninja
DEFINES = -UOLD
FLAGS = -DOLD
cflags = -I.
cxxflags = -DNEW
build main.o: cxx main.cpp
""")
    rows = config("--project", "build.ninja")["files"]
    assert rows[0]["flags"] == ["-DOLD", "-UOLD", "-I.", "-DNEW"]
    assert not report("--project", "build.ninja", "--json")["parse_error"]
    (root / "rules.ninja").write_text("rule cxx\n  command = touch called\n")
    unresolved = config("--project", "build.ninja", expected=2)
    assert "Inferred Ninja flag order" in str(unresolved["warnings"])
    assert not (root / "called").exists()

with tempfile.TemporaryDirectory() as folder:
    root = Path(folder).resolve()
    for directory in ("old", "new", "system"):
        (root / directory).mkdir()
        (root / directory / "config.hpp").write_text(
            "#define CORRECT_HEADER 1\n" if directory == "new" else "#error wrong include order\n")
    (root / "a.cpp").write_text("""#include <config.hpp>
#if !defined(CORRECT_HEADER) || defined(LATER)
#error wrong settings for a
#endif
int A() { return 1; }
""")
    (root / "b.cpp").write_text("""#ifndef LATER
#error missing option
#endif
int B() { return 2; }
""")
    (root / "Makefile").write_text("""COP_ROOT ?= vendor
CPPFLAGS = -I$(COP_ROOT)/new
SRCS = a.cpp
""")
    assert config(*opts)["files"][0]["flags"] == ["-I" + str(root / "new")]
    assert not report(*opts, "--json")["parse_error"]
    (root / "CMakeLists.txt").write_text("""add_library(a a.cpp)
add_compile_options(-DLATER)
add_library(b b.cpp)
target_include_directories(a PRIVATE old)
target_include_directories(a BEFORE PRIVATE new)
target_include_directories(a SYSTEM BEFORE PRIVATE system)
""")
    rows = config(*opts)["files"]
    assert rows[0]["flags"] == ["-isystem", "system", "-Inew", "-Iold"], rows
    assert rows[1]["flags"] == ["-DLATER"]
    assert not report(*opts, "--json")["parse_error"]
    cmake = root / "CMakeLists.txt"
    variable_order = cmake.read_text().replace("BEFORE", "${order}").replace("SYSTEM", "${kind}")
    cmake.write_text("set(order BEFORE)\nset(kind SYSTEM)\n" + variable_order)
    assert config(*opts)["files"] == rows
    assert not report(*opts, "--json")["parse_error"]
    (root / "rules.ninja").write_text("""FLAGS = -DLATER
rule bound
  command = c++ $FLAGS -c $in -o $out
rule plain
  command = c++ -c $in -o $out
""")
    (root / "build.ninja").write_text("include rules.ninja\nbuild b.o: bound b.cpp\n")
    assert config(*opts)["files"][0]["flags"] == ["-DLATER"]
    assert not report(*opts, "--json")["parse_error"]
    (root / "build.ninja").write_text("FLAGS = -DOLD\ninclude rules.ninja\nbuild a.o: plain a.cpp\n")
    assert config(*opts, expected=2)["files"][0]["flags"] == []
    (root / "build.ninja").write_text("FLAGS = -DOLD\nbuild a.o: unknown a.cpp\n")
    assert config(*opts, expected=2)["incomplete"]
