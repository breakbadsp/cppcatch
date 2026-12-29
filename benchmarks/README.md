# Measuring CppCatch

Use Python 3.11 or later. The default `fixtures` suite and the optional `extensions` suite are offline. The static benchmark runner
executes only the analyzer, never the programs it reads. Use trusted repositories
and compilation databases. Reports include paths and source locations.

```sh
curl -fL https://samate.nist.gov/SARD/downloads/test-suites/2017-10-01-juliet-test-suite-for-c-cplusplus-v1-3.zip -o build/juliet.zip
python3 benchmarks/run.py --suite bounds races --gate --output build/concurrency.json
python3 benchmarks/run.py --suite extensions --gate --output build/extensions.json
python3 benchmarks/run.py --suite fixtures juliet --output build/baseline.json
python3 benchmarks/run.py --suite juliet-wide --output build/wide-base.json
# After rebuilding the analyzer
python3 benchmarks/run.py --suite fixtures juliet --baseline build/baseline.json --output build/current.json
python3 benchmarks/run.py --suite juliet-wide --baseline build/wide-base.json --output build/wide.json
python3 benchmarks/race_pairs.py --binary build/base build/cppcatch --output build/race-pairs.json
python3 benchmarks/run.py --suite juliet-linked --output build/linked.json
python3 benchmarks/memory_pairs.py --binary build/base build/cppcatch --output build/memory-pairs.json
python3 benchmarks/run.py --suite projects history --root ~/src --output build/projects.json
python3 benchmarks/run.py --suite database --database build --output build/self.json
python3 benchmarks/run.py --suite compatibility --root ~/src --output build/compatibility.json
```

* `bounds` covers byte bounds and switch dispatch. `races` scores CC010 against
  the separate race coverage entries. A checked launch earns complete coverage
  in this suite. Unsupported launches must give the expected reason. Database
  reports list race counts separately from memory coverage.
* `juliet` verifies the SHA-256 of [NIST Juliet C/C++ 1.3](https://samate.nist.gov/SARD/test-suites/112)
  before reading headers and the 165 baseline C++ translation units for CWE-401,
  415, 416, 590 and 762. Score each bad function and its good controls for
  the intended rule. Keep other findings as incidental or unlabelled. This
  subset measures simple flows. It cannot estimate precision on production code.
* `juliet-wide` includes those 165 units and adds variants 31, 32, 34 and 42
  for the same CWEs plus variant 01 for CWE-121, 122, 124, 126 and 127
  (CC009). Its 792 positives and 1,311 controls include 151 variant 34 units
  that store through one union pointer member and read another. Keep those
  labels in the totals for comparability. The C++ [common initial sequence
  exception](https://eel.is/c++draft/class.mem.general) applies to struct
  members and cannot justify those reads. Inspect `units` by filename suffix
  and count incomplete controls separately, including the variant 34 controls.
* `juliet-linked` scores the same units with Juliet's `io.c` on the command line,
  so its print helpers have bodies. Real projects are analyzed this way. Keep
  `juliet-wide` as the figure to compare with earlier phases.
* `projects` uses four source files in local Triangulator and SP checkouts.
  `database` analyzes each distinct source in a compile database. These have
  no truth labels. `compatibility` checks Modern Exchange separately so an
  unsupported C++26 contract is visible as a frontend failure.
* `history` reads two SP changes and their parents from Git. It checks the
  string append function directly and adds a small caller to instantiate
  the owning-pointer example. Each pair tests for CC006 before and silence
  after. The source snapshots stay in a temporary directory.

Coverage is complete functions divided by all reported functions, including
partial and skipped functions. A failed unit contributes no coverage verdict.
Check unit errors separately. Missing positive findings count as misses.
For a label shared by multiple specializations, the least complete result
determines coverage for the label. An inconclusive safe control earns no
true negative. Unexpected warnings on gap-only labels count as false positives.
Each positive can earn one hit. Additional in-scope findings count as false positives. Precision is
hits divided by hits plus false positives. Recall is hits divided by expected
positives. A zero denominator is unavailable. Reasons can overlap.

Reports retain raw results and median elapsed milliseconds per translation unit,
including startup. The default two runs must agree on parsed JSON. Inputs are
checked by name, source digest, revision, labels and arguments. Keep toolchains,
included headers and environment fixed when comparing. A dirty checkout flag
cannot capture all header changes. Results are local observations.

Tool failures, nondeterminism, missing labels, incorrect gap reasons and
regressions against a supplied baseline return nonzero. Inspect `changes`
for per-function coverage losses and changed labels. `--gate` additionally
requires at least two repetitions, 80% complete coverage per group and,
where labelled, 95% precision and 90% recall. Each group records any
`unmet_targets` even without this flag. These are provisional targets.

`--jobs` measures several units at once. Compare verdicts from such a run, but
take timings only from a run with one job.

## Memory pairs

`memory_pairs.py` scores 60 defects and 60 corrected copies for CC001, CC003,
CC004, CC005, CC006 and CC009. AddressSanitizer runs every function and has to
agree with the label. `--no-oracle` skips it, which is how CTest runs. A false
alarm or fewer hits than `--minimum-hits` fails the run. `other rule` is the
same defect under another code and does not count as a hit.

The sample was written without access to the analyzer or its tests. The first
result was 39 of 60 defects with 2 false alarms, against 23 with 2 false alarms
before Phase 4. Some of its cases then guided fixes, so later results say
nothing about unseen code. `NameCopiedToHeap` checks that the length of a
literal-initialized `std::string` excludes the terminator copied by `strcpy`.

## Memory sweep

`python3 benchmarks/memory_sweep.py` generates 32,333 functions and compares the
verdicts with AddressSanitizer and the array bounds check. It takes up to
five minutes. `--group` splits it into parts that can run side by side. Run it after changing the engine, the
frontend or the library tables. A false alarm or a silent miss fails the run.

A defect in a `partial` function is not a silent miss, so a group shows silent
misses only where its functions can be `complete`. `input` and `checks` therefore
take their numbers as parameters. The `index` group calls a function without a
body for its number, which makes every one of its functions `partial`: it tests
for false alarms, not for silent misses. An index with an unknown value in a
`partial` function is counted as `unproven index`, because nothing
says that a bad value occurs. The `ABSENT` list drops 128 programs whose search
never succeeds and whose only defect sits behind a successful one. The runtime
cannot confirm a defect in code that never runs.

The `input`, `search`, `shared`, `parts` and `checks` groups were added after two
reviews found false alarms that the first version had no group for. `checks`
allocates after one check on a number or a length and releases after another. A
leak that depends on two checks the analyzer cannot relate counts as
`unsupported defect`: 24 of its 1,654 leaks do.

## Number check

`numbers_test [trials] [first seed]` compares `src/numbers.cpp` with every value
of small types, with native 32-bit and 64-bit arithmetic, with every short text
and with groups of related numbers. CTest runs 400 trials. After changing that
file, run at least 20,000, split over several processes by the first seed.

## Race pairs

`race_pairs.py` scores one or more analyzer builds on the same generated source.
Each case in `race_pairs.json` races with a worker (`Overlap`), repeats the
access after the join (`Joined`) and may touch other data or hold the same lock
while overlapping (`Distinct`). TSan runs every function three times and has to
agree with the label. `--attempts 0` skips TSan, which is how CTest runs it.

A false alarm, or a race in a `checked` function with no finding, fails the run.
Unsupported races are counted separately and never as passes. `development`
guided the Phase 3 work. `heldout` was written without access to the analyzer
or its tests. It stopped being held out once its first result was known, so
write a new sample for the next claim about unseen code. The first result was
11 of 24 races, against 1 of 24 before Phase 3.

## Race sweep

`python3 benchmarks/race_sweep.py` generates 4,640 functions from every
combination of storage, reference or pointer form, capture list, worker access
and parent access, then compares the verdicts with TSan. It takes about a
minute. Run it after changing how `src/thread_lowering.cpp` identifies objects.
It exists because hand-picked fixtures missed two capture defects in a row. A
finding that TSan has not confirmed is rerun alone before it counts as a false
alarm. It covers one shared `int` and no locks, joins or classes.

## Runtime cross-checks

Run `python3 benchmarks/sanitizers.py` on a host with clang++, ASan and TSan.
This optional command builds and executes only the curated no-argument
bounds and race fixtures in temporary directories. Each positive needs both
the expected static rule and the corresponding sanitizer report. A silent
TSan run on a positive gets up to five attempts in total, with retries printed.
Every safe control must be silent on the first run. These checks exercise
specific inputs and schedules. They cannot establish sanitizer parity or
production false-positive rates.

## Paired review experiment

Generate six unsafe examples and their safe counterparts offline. Each appears
with source alone, source and ordinary diagnostics, and source and evidence.

```sh
python3 benchmarks/evidence_review.py generate --out-dir build/review
python3 benchmarks/evidence_review.py score --key build/review/key.json --answers build/review/answers.jsonl
```

Give the same model one line of `bundle.jsonl` per fresh context, with the same
budget. Keep `key.json` private. Collect one JSON line per answer, for example
`{"id":"<item id>","verdict":"unsafe"}`. The other verdicts are `safe` and
`abstain`. The harness makes no model calls. Temporary paths and argument
hashes are normalized for repeatability, so these bundles are unsuitable for
freshness checks.

Report unsafe detections and safe acceptances separately. `paired_exact`
requires both judgments to be correct. Missing answers and abstentions never
earn credit. Inspect the explanations separately before attributing a score
change to ownership reasoning. Six pairs are a pilot.
