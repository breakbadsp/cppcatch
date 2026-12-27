# CppCatch Phase 1 — memory lifetime analysis

**Decision.** Build a standalone C++23 analyzer from first principles. Use Clang only to parse C++ and resolve types. CppCatch owns evaluation order, control flow, cleanup, memory semantics, path exploration, library models, rules and diagnostic evidence.

## Frontend boundary

Read the project's compilation database and preserve the language mode, target, macros and include paths for each translation unit. Isolate Clang in one adapter. Accept the typed syntax tree, resolved declarations and overloads, implicit conversions, lifetime markers and source locations. Convert them to CppCatch data before analysis. Treat parse errors as coverage failures.

CppCatch constructs its own intermediate representation and control-flow graph. The core must build and run tests without Clang headers or libraries. The adapter must never invoke Clang's CFG builder, Static Analyzer, dataflow framework or lifetime analysis. Compiler warnings cannot trigger, validate or suppress findings.

The first milestone tests the costliest assumption in this decision. Can we reproduce C++ evaluation and cleanup order from the typed syntax alone? Compare CppCatch event traces with instrumented, well-defined C++ programs before relying on the resulting diagnostics. Where the language permits several orders, one observed execution is only one valid reference trace.

## What the analyzer must know

For each access, ask which object the expression designates and whether that lifetime is still active. For each release, ask which allocation supplied the storage, whether the release is permitted and who else can still release it. For each normal exit, ask which live allocations remain the function's responsibility.

| Fact | Reason to track it separately |
| --- | --- |
| Storage | One identity per acquisition, with origin, extent when known, allocation family and release event. A reused address can belong to a new allocation. |
| Object | One lifetime within storage, with a parent or backing storage and start and end events. An object's lifetime may end while storage remains allocated. |
| Slot | A variable, field, temporary or result. Assignment changes the value in that slot. Other aliases keep their targets. |
| Pointer or borrow | Null, unknown or a target with a known base, subobject, byte offset or unresolved displacement. References and views designate objects or backing storage. |
| Responsibility | Manual release, one unique owner, a shared group, transferred out or unknown. Copying a raw address creates another way to reach storage. It neither creates another allocation nor appoints an independent deleter. |

An explicit destructor can end an object while its storage survives. Releasing storage invalidates all objects still occupying it. Each managed allocation carries one release obligation independent of how many aliases reach it. Keep the cause of each fact with its source location. Unknown is a loss of evidence, never evidence of a bug.

## Raw memory

| Acquisition | Normal release | Result on allocation failure |
| --- | --- | --- |
| Throwing scalar `new` | `delete` | No normal result |
| Throwing array `new[]` | `delete[]` | No normal result |
| Standard nonthrowing forms | Corresponding scalar or array delete | Null |
| `malloc`, `calloc`, `aligned_alloc` | `free` | Null |
| Positive-size `realloc` | `free` or subsequent valid resize | Failure returns null and preserves the old allocation |

Model standard functions by resolved declaration. A similarly named project function needs its own contract. Model nullable results as success and failure alternatives. Only report unchecked failure if a path actually uses the null result where a valid object is required.

- **Alias.** Copying a pointer preserves its target. After a release, every old alias still identifies the dead allocation. Clearing one pointer has no effect on another.
- **Release.** Standard delete expressions and `free` accept null. Check prior release, origin, legal pointer and matching family before changing state. Reject stack and static storage. Normalize constant offsets so a pointer advanced and then restored to its base is accepted. Distinguish an invalid interior address from a base-class pointer eligible for scalar delete. Resolve the applicable deletion rules or record uncertainty. Stop the failing path at the first invalid release to avoid follow-on findings.
- **Resize.** For positive sizes, a null input acts like `malloc`. On success retire the old allocation, create a fresh identity even if the numerical address is unchanged and invalidate old aliases. On failure the old allocation remains live. Assign the result only after selecting the outcome. Overwriting the last pointer on failure can leak the original allocation. Leave zero-size semantics to an explicit target and language contract.
- **Leak.** On a modeled normal exit, report a live manual allocation only if no owner or valid release route survives and no transfer or unresolved escape can account for it. Record the last lost reference when known. A pointer returned to the caller can carry the obligation. An opaque call is insufficient evidence of either release or transfer.

The distinctions follow the language rules for [object lifetimes](https://eel.is/c++draft/basic.life), [delete expressions](https://eel.is/c++draft/expr.delete) and [C allocation functions](https://eel.is/c++draft/c.malloc), including [positive-size realloc outcomes, §7.22.3.5](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n1570.pdf#page=367).

## Automatic ownership and mixed code

Treat smart pointers as operations on the same storage and objects. Resolve member calls using the original receiver and selected overload. In the local libstdc++ build, calls to `shared_ptr::get` and `reset` resolve through an internal base.

- `make_unique` creates a unique owner with the matching scalar or array release. `make_shared` creates an object managed through a shared group. Model its destruction separately from the lifetime of its control block. Never assume the returned object is independently deletable.
- Adopting a compatible manual allocation transfers responsibility. Check the selected deleter against the allocation family, including array forms and a known `free` deleter. Existing raw aliases still point at the object. `get()` borrows it. Unique `release()` hands responsibility back without destroying the object.
- Moving a unique owner transfers its target and empties the source. Moving into a shared owner establishes a group. Swapping exchanges bindings. Replacement releases the destination's old responsibility while preserving the incoming value. Resetting an empty slot is harmless.
- Copies of a shared owner join one group. Only the final strong release in a group with no possible external holder proves death. A weak reference alone does not keep the object alive. An unmodeled operation that can create another strong owner loses that proof. A retained weak reference can keep a control block alive after the object dies.
- Detect two independent default deleters for the same target, including separate shared control blocks. Distinguish this ownership conflict from a second release that has actually occurred. Check explicit disposal of a borrowed target against its origin and surviving owners. Report CC008 at the first proven ownership conflict. A second actual release through raw aliases is CC003.
- A reference, `string_view` or `span` retains its backing target. Check reads, writes and member accesses through it. Copying a view or querying its size alone does not read the backing storage. A string mutation may invalidate a view. Destruction of its backing object establishes the lifetime end.
- Evaluate a return operand and initialize its result, including ownership transfers and elision. Run temporary and local cleanups in language order. Then check returned borrows and outstanding obligations. A by-value read can be valid even when returning a pointer to the same object would dangle.

## Analysis algorithm

1. **Lower each function once.** Emit CppCatch basic blocks and source-located operations for acquisition, assignment, borrowing, read, write, release, owner changes, branches, calls, scope cleanup and return. Include short-circuit evaluation, early returns, implicit destructors, copy elision and lifetime extension. Route explicit throws through cleanup to a resolved local handler. Record unsupported unwind paths as partial. Where permitted evaluation orders have materially different effects, explore both or mark the facts uncertain.
2. **Follow relevant paths.** Use a deterministic forward worklist. Split on allocation outcomes, null tests and unchanged local predicates that affect tracked operations. Invalidate a predicate when its inputs can change. Do not invent correlations between opaque calls.
3. **Bound the state.** Explore separate states, with at most 16 pending and 128 total paths per function. Stop on exhaustion and mark the function skipped. This avoids inventing an alias relationship by merging incompatible paths.
4. **Handle loops.** Give each execution of an acquisition a fresh identity. Limit each instruction to 128 visits per invocation within a 60,000-step budget per entry function. This sacrifices coverage of longer loops while keeping every analyzed iteration distinct.
5. **Model helpers.** Use one contract format for library effects, including allocation, release, transfer, retention, mutation and returned aliases. For visible direct helpers in any analyzed source file, interpret the body in the caller’s state with parameter bindings, including aliased arguments and output parameters. Start with a limit of three nested calls. Treat recursive, deeper, unresolved and unavailable calls as opaque. Defer caching summaries until measurements justify it.
6. **Handle uncertainty locally.** A passed raw pointer may be retained or released. An object already proven dead stays dead. A callee receiving a shared owner through a const reference can retain it. A mutable slot or reachable field may be overwritten. An escaped slot can change again on later calls. Preserve facts the callee cannot affect. Track the reason for each loss of certainty.
7. **Report after exploration.** Bound graph size, worklist steps and tracked targets. If a limit stops a path, abandon that path, record the gap and keep the findings of the others. Each finding rests on its own path. A function is skipped only when no path completes and nothing was found. Use work counts and stable source order so repeated runs agree.

## Diagnostic contract

| Rule | Trigger |
| --- | --- |
| CC001 | Read or write after release or lifetime end |
| CC002 | Returned borrow already dangling after cleanup |
| CC003 | Second release of the same allocation |
| CC004 | Release of storage through an invalid address |
| CC005 | Wrong deallocation family |
| CC006 | Live manual allocation lost without release or transfer |
| CC007 | Access requiring a valid object on an allocation-failure path |
| CC008 | Conflicting independent ownership or disposal while an owner retains responsibility |

Issue a finding only when a supported execution path explains it. For target-dependent rules, require a nonempty set of known targets, each establishing the violation on that path. A null allocation outcome is affirmative evidence for CC007. An unknown value cannot establish nullness.

Label conditional findings with the necessary guard. Reserve “all modeled paths” for complete analysis where every reaching alternative establishes the finding. Retain a single coherent chain of source locations. Deduplicate template diagnostics with the same rule, location and cause. Sort deterministically.

```text
resize.cpp:18  CC001  read through 'old' after successful realloc
resize.cpp:10         'old' aliases the allocation held by 'buffer'
resize.cpp:12         realloc replaced that allocation
resize.cpp:13         this path requires the result to be non-null
```

Report each function as complete within the supported model, partial or skipped. Record parse failures, exhausted budgets and precision losses separately in machine-readable output. A skipped or partial negative test cannot count as a verified safe control.

## Implementation and acceptance

1. **Prove lowering and the first finding.** Compare event traces for calls, scope exit, temporary destruction and early returns. Then trace a raw alias across a scalar delete and report its stale read. The paired case reads before deletion. Check the source locations and identical output across runs.
2. **Cover raw allocation families.** Add arrays and C allocation, null branches, failure paths, mismatches, invalid and repeated release, and resize. Run a first real project and prioritize unexplained skips.
3. **Establish responsibility across functions.** Add loop handling, direct helpers, opaque escapes and budget tests. Enable CC006 once transfers, early exits and incomplete paths can be distinguished.
4. **Cover ownership and local lifetime.** Add adoption, release, unique-to-shared transfer, moves, swaps, shared groups, duplicate ownership, direct fields, references, views, return cleanup and explicit local throw/catch.
5. **Evaluate two real projects.** Review confirmed bugs, false alarms, unresolved reports and incomplete functions separately. Compare identical fixtures against stock Clang tools only as an external benchmark. Sanitizer runs can corroborate selected invalid accesses. Neither tool determines expected results.

For every rule, include a failing case, a safe control and an inconclusive case that verifies the reason for lost precision. Test the core on hand-built operation sequences and the frontend on real C++ fixtures.

| Must warn | Safe control |
| --- | --- |
| Free through one alias and read through another | Read before release |
| Release the same allocation through two aliases | Release once and clear the other slot |
| Free stack, static or proven interior storage | Undo a constant offset and free the original C allocation |
| Scalar delete after array new, or free after scalar new | Match each acquisition family |
| Lose the only allocation on an early return | Release it or transfer it to the caller |
| Use a nullable result on its failure path | Guard the use with a null test |
| Use an old alias after a successful resize | Use the returned pointer after success |
| Lose the only pointer when a resize fails | Preserve it and free it on failure |
| Discard the only pointer returned by unique release | Adopt it into another owner |
| Explicitly delete the target borrowed from `make_shared` | Let the shared group destroy the object |
| Move unique ownership into a shared group and reset the last shared owner before a read | Reset the emptied unique source instead |
| Create two shared groups from one raw allocation | Copy the first shared owner |
| Delete a live unique owner's borrowed target and let the owner destroy it again | Delete the result of a unique release |
| Reset both shared holders and read a raw alias | Keep one holder alive |
| Move a unique owner and reset the destination before reading a borrow | Reset the empty source |
| Swap unique owners and reset the borrowed object's new holder | Reset its original slot |
| Use an object after explicit destruction | Access the live object before destruction |
| Read a view after the backing local dies | Read during the backing object's extended lifetime |
| Return a view into a local string | Return an owning copy |
| Throw to a local handler and read a borrow after its owner unwinds | Retain the owner outside the protected block |
| Helper frees on a flag and caller reads under that flag | Read only under the opposite unchanged flag |

Keep the direct unique reset regression alongside the shared, move and swap pairs. Local C++20 probes with Clang 23.1.5 and libstdc++ showed both stock `--analyze` and `-Wlifetime-safety` missing last-shared-owner destruction, warning on the safe swap and missing the bad swap. These observations apply to the tested snippets.

**Phase 1 limits.** Later phases added cross-translation-unit effects and placement construction. Phase 1 defers cross-translation-unit effects, arbitrary custom allocators and deleters, placement reconstruction, aliasing shared constructors, symbolic pointer arithmetic, general container invalidation, implicit exception propagation, coroutines and concurrency. Mark affected facts unknown. In particular, unsupported reconstruction prevents a stale-object conclusion. Preserve object identity, source location and read/write kind for later race analysis.
