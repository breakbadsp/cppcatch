<img src="assets/icon.svg" width="64" height="64" alt="">

# CppCatch

CppCatch is an experimental static memory and data race analyzer for C++. It uses Clang for
parsing and type resolution. Its own control flow, memory model and path explorer
track an allocation across raw aliases, unique moves and shared ownership.
A separate pass checks overlapping accesses in recognized thread launches.
CppCatch reads saved source files. It does not build, link or run the target.

## Discover a project without building it

Start with `--show-config` to see the selected metadata, module names, source
paths, working directories, parser flags and warnings. Omit it to analyze those
sources together. No Make, CMake, Ninja, compiler or project command is launched.

```sh
cppcatch --project . --show-config
cppcatch --project . --json
cppcatch --makefile modules.mk --module Orders --evidence --focus=Dispatch
cppcatch --project . --makefile config/modules.mk -- -Iinclude -DFEATURE=1
cppcatch --project build/build.ninja --show-config
```

`--project DIR` picks the first available entry in this table, from left to
right within each row. Pass a specific file to override that choice.

| Metadata | What CppCatch reads |
| --- | --- |
| `compile_commands.json`, `build/compile_commands.json` | Per-file working directories and selected parser flags. Prefer this for configured builds. |
| `compile_flags.txt` | One argument per line. Use the source directory relative to the root as the module name, e.g. `orders/src` or `.`. |
| `build.ninja`, `build/build.ninja` | Object edges with literal source paths. Common flag bindings such as `FLAGS`, `DEFINES` and `INCLUDES` follow their order in the rule, including rules from a directly included file. |
| `CMakeLists.txt` | Literal targets, source lists, simple variables, include directories, definitions, compile options and per-language C and C++ standards. |
| `GNUmakefile`, `makefile`, `Makefile`, `modules.mk` | Includes, assignments, module source lists, flags, simple wildcards and literal prerequisites. |

### Make modules

Use the top-level Makefile when it supplies variables to included files. With
`--makefile FILE` alone, paths are relative to that file's directory. Combine
it with `--project DIR` to specify another Make working directory.

```make
CPPFLAGS += -Iinclude
CXXFLAGS := -std=c++20
Orders_SRCS := src/order.cpp src/dispatch.cpp
Orders_CPPFLAGS += -DENABLE_ORDERS
Orders_DEPS := Queue
Queue_SOURCES := $(wildcard queue/*.cpp)
```

Here `--module Orders` includes Queue and keeps `-DENABLE_ORDERS` local to
Orders. Dependencies use the explicit `NAME_DEPS` convention. Plain `SOURCES`
or `SRCS` use `MODULE` or the project directory name. Path variables ending in
`_ROOT`, `_DIR` or `_HOME` can come from the environment. When Make sources
cannot be resolved, a directory scan is reported as incomplete.

### Reading the results

Discovery is a static approximation. It never evaluates shell expressions,
executes recipes, configures targets or generates missing headers. Use trusted
project inputs. Only selected parser flags are retained, including `-I`,
`-isystem`, `-D`, `-U` and `-std=`. You can supply additional parser flags
after `--`. Use explicit files with `-p` for the original Clang tooling workflow.

Conditionals, generated sources, nested CMake projects, target usage requirements,
custom recipes, toolchain defaults and flags embedded in Ninja commands can affect the real
build. Discovery cannot detect every omission. Review the selected files and
flags even when there are no warnings. Detected gaps set `incomplete` in
`--show-config` or `project.incomplete` in analysis JSON and return exit 2.
The evidence comparison treats these reports as incomplete. A missing module
or empty source selection also exits 2.

## Analyze explicit source files

With CppCatch installed, pass the source files and any include directories or
preprocessor definitions they need. All arguments after `--` configure Clang's
parser. A trailing `--` alone uses default flags and skips compilation database
lookup. If you have a `compile_commands.json`, `-p` reads the flags from its
directory without running the listed build commands.

```sh
cppcatch src/app.cpp --
cppcatch --json src/app.cpp src/factory.cpp -- -std=c++20 -Iinclude -DFEATURE=1
cppcatch -p build --extra-arg=-I/path/to/generated --json src/app.cpp
```

Clang needs declarations and macros to resolve types, overloads and ownership.
When an included header is missing, CppCatch names it on stderr and continues
parsing. If the remaining source parses, you still get findings. A missing
type or another syntax error can prevent analysis of that source file. Other
input files are still checked.

Treat the whole run as provisional because a missing header can change code in
a callee. Exit code 2 and JSON `parse_error: true` signal incomplete input.
`missing_headers` lists each affected source and header. Supply the missing
include directories with `-I` and rerun before trusting a clean result.
`--headers` selects additional definitions to analyze. It does not set search paths.

## Build CppCatch from source

The tested configuration uses Clang and LLVM 23 with development headers,
libclang-cpp, a C++23 standard library, CMake 3.25+, Ninja and Python 3.11+ for tests.

```sh
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
build/cppcatch tests/cases.cpp -- -std=c++20
```

The final command analyzes deliberately buggy fixtures and exits 1.

## Project analysis

Name several source files in one command to follow calls, globals and fields
between them. Supply the definitions to resolve calls. Missing or ambiguous
definitions can prevent a verdict.

Named C++20 modules need existing module files from a matching Clang version.
Use a compilation database with the module file paths for each importing unit.
Include the interface, implementation and client together, in any order.

```sh
build/cppcatch -p build --json src/operations.cppm src/operations.cpp src/app.cpp
```

CppCatch does not build module files. Missing imports are parse errors.

Use trusted build inputs. Run with `--headers` to include project header
definitions, `--dump-ir` to see branch targets and `--trace` to follow executed
operations on stderr. JSON includes findings, notes, parse status and coverage
per function. Exit 0 means no findings, 1 means findings, 2 means an incomplete project, frontend error
or invocation error. Always inspect coverage, including when the exit code is 0.

## Lifetime and race evidence for a coding agent

Give the agent a source diff and the JSON from `--evidence`. An agent with
shell access can run the commands itself. CppCatch runs locally and makes no
LLM calls. Use `--json` for routine diagnostics and `--evidence` when the
agent needs to see how an object or access reached a particular line.

### Try it on a known crash

From the repository root, compare two functions in the test suite.

```sh
build/cppcatch --evidence --focus=Transition::r tests/cases.cpp -- -std=c++20
build/cppcatch --evidence --focus=TransitionOk tests/cases.cpp -- -std=c++20
```

The first command exits 1 with CC001. Follow object `A1` through the borrow
into `r`, transfer to `q`, `release_final` at `q.reset()` and a subsequent
`use` of `r`. The second exits 0. Resetting the moved-from handle leaves
`q` alive through the read. Both functions contain a raw pointer.

### Use it on a change

1. **Plan.** From your project root, include the factory, queue, consumer,
   subscriber and cleanup implementations in one invocation. Substitute your
   own files and qualified function name. The example uses the installed
   commands (`cmake --install build --prefix "$HOME/.local"` from CppCatch,
   with `$HOME/.local/bin` on PATH and Python 3.11+ for the comparison).

   ```sh
   capture_dispatch() {
     cppcatch -p build --headers --evidence --focus=Dispatch \
       src/factory.cpp src/queue.cpp src/consumer.cpp src/subscriber.cpp > "$1" ||
       test "$?" -eq 1
   }
   capture_dispatch build/before.json
   ```

   Exit 1 carries findings. The wrapper accepts it. Stop on any other failure
   and check stderr. Use a function name for repeat queries because lines move.
2. **Edit.** Establish who must destroy the object on each return path. For
   example, if `TryPush` transfers ownership only on success, the caller must
   clean up on failure. If a distribution list borrows the pointer, removing
   it may still leave a queued callback holding a dangling pointer. A subscriber
   that only needs an ID can copy the ID before destruction. Verify the actual
   contracts before changing cleanup or extending ownership.
3. **Review.** Save the edit, rebuild affected modules and repeat the same query.

   ```sh
   capture_dispatch build/after.json &&
     cppcatch-evidence-diff --pretty build/before.json build/after.json
   ```

   From a source checkout the equivalent commands are `build/cppcatch` and
   `python3 tools/evidence_diff.py`. Inspect remaining findings and coverage.
   Rerun without `--focus` before landing a change that may affect other roots.

A prompt for the agent works for both patch review and crash investigation.

> Trace the failing read or write back to its allocation or shared state.
> For each branch, list the owner, outstanding borrows and possible last
> release. Check deferred callbacks, joins and locks. Cite source locations,
> separate observed events from assumptions, and flag gaps. Propose the
> smallest fix and a regression test. Rerun the query and explain the delta.

### Select and interpret evidence

`--focus` selects matching functions and visible callers among the supplied
inputs. Use a qualified name, `Function::local` for the enclosing function,
or the definition's `file:line[:column]` (absolute or relative to the current
directory). For crash triage use the containing function, since a line inside
its body will not match the definition. Overloads can yield multiple matches.
Check the selected names and locations. Use `--headers` for header roots.
The exit code covers selected roots. A missing selection exits 2.

Read `cppcatch.evidence.v1` as follows.

- Start with `findings` and their source notes. CC008 identifies conflicting
  ownership. Always check `parse_error`, function status and reasons,
  `race_coverage`, and `truncated`. A missing race entry means no recognized
  launch. A partial trace may still contain a real finding.
- In each function, follow one path at a time under its `guards`. `A1`
  identifies storage and `G1` an ownership group **within that path**.
  `@0:12:3` means line 12, column 3 of `provenance.files[0]`. Events are
  selected model operations. At release, `alias_slots` lists known named
  slots for the same allocation without a strong handle. Those slots can outlast
  their last use. A `drop` can leave other holders, while `release_final`
  records destruction. A `bind_shared` can include a compiler temporary.
  `attempt_*` is an attempted release without an established destruction.
  Use the return events of Boolean helpers to interpret conditional stores.
  A branch guard refers to the condition at its source location, which may be
  the negation of the return value.
- `observations` describe source syntax, even in unsupported or untaken code.
  For a pointer store, establish responsibility separately for each outcome.
  For a callback capture, check whether the callback can run after release.
  Copying a pointer or view preserves its dependency. Unregistering a subscriber
  alone does not establish that pending work has drained. Keep contract assumptions
  separate from these facts. Ask for a contract when the implementation cannot
  establish it and it changes the edit.
- In race evidence, compare accesses to the same local data label across workers.
  Worker zero is the parent. Compare parent steps with launch and join intervals
  and look for a shared lock label. Worker steps do not order concurrent workers.
  The race model and memory model are independent.
- Regenerate after edits. Provenance fingerprints the compiler arguments, loaded
  user buffers and module artifacts. Save editor buffers first. Rebuild after
  changes to compiler, system headers or configuration. A matching hash cannot
  validate external contracts or prove that a module was rebuilt correctly.

The comparison returns `changed`, `unchanged` or `incomplete`. Inspect
`incomplete_reasons` before interpreting a disappearance. An opaque call can
hide an old defect. The script reads paths listed in the current report to
check freshness, so use only reports from trusted builds. Exit 0 means the
comparison ran. Exit 2 indicates invalid input.

## Scope

The [Phase 1 design](docs/phase-1-design.md) describes CC001 through CC008.
The memory pass also handles ordinary integral and enum `switch` dispatch,
fallthrough and cleanup. Its per-function results appear in `functions`.
Partial analysis can produce findings, because each one rests on a path that was
followed in full up to that point. Uncertain ownership suppresses leak reports.
A loop with an unknown condition runs three times and then leaves, which
records a `loop unrolling` gap. A switch covering all named enumerators can still receive an unnamed
value. If only that possibility leads to a leak, CppCatch records an
`unnamed enum value` gap. Skipped functions have no memory verdict.
Two checks on one number or text can exclude each other in a way that the analyzer
cannot follow. It then reports no leak and records a `related conditions` gap.
A `catch` block entered from an unknown call is not explored, which records an
`exception handler` gap. Throws written in the visible code are followed.
A defect inside a helper that received an object already in a bad state is
reported at the outermost such call, once for each caller.

Common C library functions have effect tables in `src/library.cpp`. Any other
function without a visible body is an `opaque call`. It may keep, change or
release what it receives, so CppCatch reports no leak that depends on it.

A local `std::weak_ptr` observes the shared ownership group without extending its
lifetime. A successful `lock()` keeps the object alive until that strong owner
is released. If the last owner is already gone, `lock()` returns empty and
`expired()` is true. An unknown group or throwing promotion can prevent a verdict.

For a raw pointer returned after a proven release or the end of local
storage, CppCatch reports CC002 at the return and follows the address into
a visible caller. A later
access can yield CC001 and a second release can yield CC003. This assumes
the target preserves the pointer value when copying it. C++ leaves that
[copy implementation-defined](https://eel.is/c++draft/basic.compound).

The memory pass tracks smart pointer members initialized in aggregates or by
a simple default constructor with one owner field, an empty body, no bases
and no user-declared destructor. A borrow held by another object can outlive
the owner after a reset or scope exit.

For local `std::vector` objects with arithmetic elements and the default
allocator, CppCatch follows pointers and references through direct helper
calls. Reallocation, clearing the vector and scope exit invalidate old
elements. A visible helper reads a const scalar reference at the point of use,
so a reallocation inside the helper can invalidate its argument. The model
uses libstdc++ growth rules for `push_back`, `resize`
and `reserve`. Appending within capacity preserves existing elements.
Only live elements count toward the bounds. Packed booleans, nonzero
shrinks, unknown indices, copies, moves, taking the vector object's address,
indirect mutable arguments and nonzero fills over 64 elements can prevent
a verdict.

**CC009** reports a read or write outside a known allocation. It compares the
byte offset and access width with the size of a modeled array or allocation,
including C string, formatting and scanning calls whose text length is known.
Forming a one-past address is allowed. An index that comes from outside the
program through `atoi`, `strtol` and their relatives, or through a number read
by `scanf`, is reported when the checks leave a value that is out of range. The
same holds for a pointer offset and for the size of a `memset`, `memcpy` or
`strncpy`. Checks follow C++ arithmetic, including wraparound and conversions,
and a report needs one value that passes every check on its path. Other
unknown sizes and indices can go unchecked even in a completed function. That
includes parameters, string lengths without a known narrow literal and results of `getchar`,
`read`, `fread` and `snprintf` with `%s`. A path that depends on how two unknown
numbers relate, or an index computed from an input and another unknown number,
gets no CC009. The function is `partial`. Some integer comparisons survive
conversion to `double`, and some widened operations fit in 64 bits. When a
finding depends on an unsupported conversion or operation, the path can
instead end with a `related conditions` gap.

**CC010** reports a possible race with both access locations and the worker
launch sites. It looks for overlapping accesses to the same scalar or field
with at least one write and no common known mutex. The supported subset
includes `std::thread` and `std::jthread` workers, simple lambdas,
visible function workers, local aliases, explicit joins, scoped jthread joins,
`std::mutex` and common RAII guards. Atomic-only operations are excluded.
An explicit relaxed atomic fetch-add or fetch-sub does not protect nearby
plain data.

Visible straight-line helpers and non-virtual member functions inherit the
caller's thread and held locks. Workers and free functions in other source
files can also access globals, scalar arguments, scalar pointers and
references, and mutex references. The linker binds these accesses to the
caller's storage and reports the outer call with notes at the actual accesses.
It follows up to eight levels of deferred calls with up to 32 arguments each.

Nested fields and constant-index array elements are separate locations.
A literal condition or a local boolean initialized with a literal and never
written in the trace selects a single branch. A simple comparison reads its
operands even when the outcome is unknown. A conflict that depends on which
arm executes can prevent a verdict.

Counted loops with unit increments and a nonnegative `int` or `size_t`
counter, and simple range loops over local sequences, can visit up to 64
elements. The analyzer tracks direct indices in local arithmetic
`std::array` and fixed-size uses of `std::vector`. It distinguishes inserting
a new literal key in a local `std::map<std::string, T>` with arithmetic values
from accessing a previously inserted element. Each overlapping worker can
insert until a prior lookup is known to have occurred. A lookup under a
common mutex establishes the key for later reads in the same thread.
Dynamic keys, unspecified evaluation order between map operations, packed
vector booleans and structural changes to a vector can prevent a verdict.

For local `make_shared` and `make_unique` results created before the first
launch in the outer scope, CC010 follows dereferences, fields, `get()` aliases
and shared copies, including by-value captures. This covers arithmetic values
and simple aggregates with arithmetic fields. Changing a handle during the
trace, custom construction and aliasing constructors can prevent a verdict.

Inspect `race_coverage` separately. A recognized launch gets `checked` or
`unsupported` and a reason. An absent entry means no launch was recognized.
Unresolved aliases between reference parameters, unmodeled destructors,
dynamic local static initialization, unknown synchronization, mixed atomics
and ordinary accesses, detached workers, unresolved control flow, recursive or
virtual helpers and unknown indices can prevent a verdict. Race analysis
does not cover general happens-before relationships or thread pools.

Both passes are bounded. A clean run can miss bugs, and infeasible paths can
still produce warnings. Keep runtime sanitizers in the test pipeline.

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
