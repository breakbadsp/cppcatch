<img src="assets/icon.svg" width="64" height="64" alt="">

# CppCatch

CppCatch is an experimental static lifetime analyzer for C++. It uses Clang for
parsing and type resolution. Its own control flow, memory model and path explorer
track an allocation across raw aliases, unique moves and shared ownership.

## Build and run

The tested configuration uses Clang and LLVM 23 with development headers,
libclang-cpp, a C++23 standard library, CMake 3.25+, Ninja and Python 3.11+ for tests.

```sh
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
build/cppcatch tests/cases.cpp -- -std=c++20
```

The final command analyzes deliberately buggy fixtures and exits 1. For a project
with a compilation database, pass the build directory and the source files.

```sh
build/cppcatch -p build --json src/engine.cpp
```

Use trusted build inputs. Run with `--headers` to include project header
definitions, `--dump-ir` to see branch targets and `--trace` to follow executed
operations on stderr. JSON includes findings, notes, parse status and coverage
per function. Exit 0 means no findings, 1 means findings, 2 means a frontend
or invocation error. Always inspect coverage, including when the exit code is 0.

## Scope

The [Phase 1 design](docs/phase-1-design.md) describes the eight rules and test
pairs. Coverage is relative to the modeled subset. Partial functions can have
findings, but unresolved ownership transfers suppress leak reports. Skipped functions have no
usable verdict. Unsupported calls, complex expressions, range iteration,
user-defined constructors and indirect ownership can limit analysis. CppCatch
does not currently model general exception propagation, threads, cross-file
calls, arbitrary allocators, or all template instantiations. It can miss bugs
and report infeasible paths.

For work on the engine alone, configure with `-DCPPCATCH_FRONTEND=OFF`.
The ownership test runs without the Clang SDK or any compiler analysis tools.

## Measuring analysis quality

Run the offline benchmark twice per input and compare future builds on the same corpus.

```sh
python3 benchmarks/run.py --output build/baseline.json
python3 benchmarks/run.py --baseline build/baseline.json --output build/current.json
```

See [benchmark inputs and scoring](benchmarks/README.md) for the optional Juliet,
project, historical and compilation database suites.
