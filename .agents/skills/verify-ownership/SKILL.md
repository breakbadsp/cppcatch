---
name: verify-ownership
description: Recheck lifetime of shared borrows when changing the CppCatch interpreter or slot and group semantics.
---

A shared borrow stays live exactly while a strong slot survives. Ending it early generates false alarms. Ending it late hides a stale access.

Run the real core without a Clang SDK.

```sh
cmake -S . -B build/core -G Ninja -DCPPCATCH_FRONTEND=OFF -DCMAKE_CXX_COMPILER=clang++
cmake --build build/core --target ownership_test
ctest --test-dir build/core -R ownership --output-on-failure
```

At commit e3241ff, `tests/ownership.cpp` exercises `Engine::SetOwner`, `Drop`, `Free` and `Execute` in `src/engine.cpp` via `src/ir.hpp`. It exhausts all 7,776 sequences of five reset, copy or move operations targeting either of two slots, starting with a single shared group held in slot 1. Each sequence runs twice. The first run reads the borrow directly. The second creates a weak observer before the sequence, locks it afterwards, drops both original slots and reads the borrow. Both reads must agree with independent Boolean occupancy just before promotion. It does not cover external holders, calls or AST lowering.

Read a failed sequence as five base-six digits, least significant first, padded with zeroes. Digits 0 and 1 reset the first and second slot respectively. Digits 2 and 3 copy the other slot into that destination, 4 and 5 move it. Reproduce the occupancy by hand before changing either the expectation or the engine. A scratch mutation ignoring surviving holders in Drop failed at sequence 3. So did replacing the strong result of LockWeak with a borrow. Only move the sync commit after confirming these rules match the new code, the healthy test passes and a broken variant fails.

The oracle also repeats each run with evidence enabled. Findings and coverage
must agree, and the recorded use must precede final release exactly when the
independent model says the borrow is live. Replacing the final release event
with a drop in a scratch build failed at sequence 0.
