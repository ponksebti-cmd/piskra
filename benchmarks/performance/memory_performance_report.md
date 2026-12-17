# Memory and performance report

**Date:** 2026-12-14  
**Revision tested:** worktree based on `c139020` plus inline-call loop mark elision
**Platform:** Arena sandbox; benchmark driver uses seven-run medians unless otherwise noted.

This is a historical performance report. References to the former regression suite describe past work; that suite is not shipped in the release repository.

## Correctness and memory handling

- Regression suite: **67/67 passed** (the historical regression suite is no longer shipped).
- AddressSanitizer/UndefinedBehaviorSanitizer: the full suite passed **63/63** before later targeted regression cases were added. The cyclic-memory stress case, map-specialization safety case, string-builder cases, and call-loop benchmark/test also passed individually under `CC=/tmp/sancc ASAN_OPTIONS=detect_leaks=0`.
- Stress case performs 2,000 iterations building self-referential lists and maps, drops the external references, then forces collection through `memoryStats()`. Both `collections > 0` and `collectedObjects > 0` were true under normal and sanitizer runs.
- Sanitizer invocation disables leak detection (`detect_leaks=0`); this run checks address/undefined behavior, not process-exit leak totals.

## Performance versus optimized C

Seven-run medians from `python3 benchmarks/performance/run.py --runs 7`; outputs matched between Piskra, C, and Python for the serial workloads.

| Workload | Piskra | C `-O2` | Piskra / C | Output |
|---|---:|---:|---:|---:|
| scalar | 19.458 ms | 19.310 ms | 1.01x | 992237507 |
| calls | 1.708 ms | 1.451 ms | 1.18x | 14399202 |
| list | 3.904 ms | 1.662 ms | 2.35x | 2878839 |
| map | 2.059 ms | 1.488 ms | 1.38x | 3500000 |
| string | 1.568 ms | 1.104 ms | 1.42x | 6000 |

Concurrency outputs matched (`95832042`): Piskra parallel **20.672 ms** vs C pthreads **25.741 ms** (Piskra 20% faster); Piskra serial **26.496 ms** vs C serial **27.294 ms** (Piskra 3% faster).

Isolated nine-run comparisons with identical outputs:
- Map workload, previous code generator vs proven static map-field optimization: **3.798 ms → 3.474 ms** (about 8.5% faster).
- String workload, repeated fresh concatenation vs builder fast path: **3.876 ms → 1.478 ms** (about 2.6x faster). The builder keeps a geometrically grown buffer, appends literal fragments, and materializes a string snapshot only when observed. The fast path is enabled only when conservative alias analysis proves the binding safe; escaping aliases retain the ordinary concatenation path.
- Calls workload, before vs after skipping the per-iteration resource mark for a proven allocation-free inline integer assignment: **2.938 ms → 1.623 ms** (about 1.8x faster), with identical output.

## Takeaway

The memory stress and sanitizer checks found no failure, and the collector reports reclaimed cyclic values. The builder optimization brings the string benchmark close to C, and allocation-free inlined calls now measure within about 18% of C in the calls workload. Maps and non-inlined/dynamic calls remain the next measurable targets. These are microbenchmarks, not an application-level performance guarantee. A direct-call prototype was measured and discarded because its specialized call workload was slower (348.7 ms without it, 368.4 ms with it).

## Dynamic mixed-value workload (2026-12-14)

Added `benchmarks/performance/dynamic.pis` as a deliberately less-specializable case: an unannotated function receives alternating numbers and strings, checks runtime type, reads mixed list elements, mutates a shared map through an alias, and returns a dynamic result. The first version accidentally indexed the 1-based list at `i % 6`, so it read `nil` at index zero and never read the final element; its `399997` output and 239.7 ms median were not the intended workload. Corrected the index to `(i % 6) + 1`; the workload now produces the independently expected `533331`. The corrected compiled Piskra executable measured a **261.9 ms median** across 15 process-level runs (range **234.4–322.5 ms**; compilation excluded). After adding a guarded compiler fast path for comparisons of stable `type(value)` calls against string literals, the same workload still outputs `533331` and measured **214.5 ms** across 15 runs (range **204.5–227.1 ms**), about **18% lower median** in this sequential run. This is a preliminary measurement; system load and run-order effects may contribute.

This is a single Piskra measurement, not a valid cross-language comparison: an initial Python translation did not produce identical output, so it was discarded rather than reporting incomparable timings. The result establishes that the favorable integer-list result does not describe this dynamic path; it does not imply that all dynamic programs have this profile.

### First ablation profile

To localize the work without relying on unavailable system profilers, I compiled variants of the corrected 200,000-iteration workload and timed each executable nine times. These are diagnostic ablations, not additive per-operation costs:

| Variant | Median | Output |
|---|---:|---:|
| Full workload | 214.1 ms | 533331 |
| Inline `consume` body (no function call) | 165.7 ms | 533331 |
| No map mutation / no output accumulation | 141.0 ms | 0 |
| List index only (with loop and modulo) | 118.8 ms | 0 |
| Empty loop (still increments `i`) | 1.3 ms | 0 |

This points first to dynamic list indexing plus index-expression work (about 118 ms remains in the index-only variant), then function dispatch (about 48 ms difference from the inline-body variant), then map mutation and dynamic branch work. The deltas interact and should not be interpreted as exact isolated costs.

A first candidate fast path attempted to call a raw-integer indexing helper when the index expression was statically known to be native integer, retaining a generic fallback for non-list containers. It preserved the benchmark output and passed 68/68 tests, but measured 226.3 ms median (15 runs, 208.7–262.7 ms) versus the preceding 214.1 ms nine-run result. Given noise and no demonstrated gain, the code was reverted. The generated QBE showed that the loop allocates a fresh child environment inside each iteration, boxes the native computed index, then calls generic `p_index`.

The first retained backend-only change reuses a while-loop child environment when a conservative safety analysis proves there are no function literals or dynamic-global accesses in the body. It resets that environment at the start of each iteration; closure-producing/dynamic-global loops keep the old fresh-environment behavior. The dynamic benchmark output remains `533331`, the suite passes 68/68, and the optimized QBE now has `p_env_new` before the loop and `p_env_reset_iteration` in the loop. A 15-run median measured **205.2 ms** (range **202.0–215.0 ms**) versus the previous 15-run corrected baseline at 214.5 ms: about 4% lower median, which is a modest result subject to run-order/system noise. This is safe progress, not a route to 1 ms by itself.

A second backend-only optimization directly calls a top-level function when whole-program analysis proves its name is never rebound and dynamic globals are not observed. It emits the known function entry with the root global environment, bypassing `p_env_get` plus generic `p_call`; functions with by-reference/variadic signatures or any possibility of rebinding retain generic dispatch. The QBE for the workload now directly calls `piskra_fn_0` from the loop. The output remains `533331`; 15 runs measured **197.5 ms** (range **193.5–213.0 ms**) after the environment-reuse change's 205.2 ms median. Since these are sequential runs, the additional ~4% is suggestive, not conclusive. Regression suite: **69/69**, including a test that reassigns a function name and confirms normal dynamic dispatch.

### Allocation profile and constant-string indexed assignment

Added opt-in `PISKRA_PROFILE_RUNTIME=1` counters for the runtime allocation wrappers and public PValue retain/release calls. This first profile is intentionally low-overhead when disabled and is diagnostic (allocation bytes are requested bytes, including realloc requests; it does not count direct libc allocations). On the corrected dynamic workload before the constant-key update fast path, it reported **3,000,112 allocation calls**, **433,598,045 requested bytes**, **3,200,082 retains**, and **2,999,560 releases**.

The hot `state["sum"] += delta` code had been boxing the constant string key on both read and write. Added backend lowering to `p_index_string` and `p_index_set_string` for literal-string indexed compound assignments, with the generic path preserved for nonliteral keys and non-map containers. Existing map entries update under the runtime lock and retain/release their value exactly as before; missing keys and globals-view maps use normal insertion/storage behavior. The benchmark output remains `533331`; tests pass **69/69**. The runtime profile now reports **2,200,112 allocation calls** and **391,998,045 requested bytes** (about 800,000 fewer allocation calls in this workload). A 15-run median is **158.5 ms** (range **155.3–209.0 ms**) versus the preceding 197.5 ms median; treat this sequential comparison as preliminary because of run variability. This is a substantial targeted improvement while retaining pointer-based PValue semantics; it is not yet the proposed by-value hybrid ABI.

### Allocation treadmill and slot-based codegen (2026-12-14, continued)

Profiling still showed roughly eleven allocations per iteration in the dynamic workload: a fresh cell/entry for the loop variable, a frame environment plus two parameter cells per `consume` call, boxed integer arguments, and a heap allocation for the reference-count destruction work queue on most releases to zero. Individual optimizations landed one at a time, each interleaved-benchmarked against the previous build (output `533331`):

- `DestroyWork` inlining: items now start in a 32-slot inline buffer, eliminating the common heap allocation (`~116` → `~110 ms`).
- Thread-local object pools for `PValue`, `PEnv`, `PCell`, and `EnvEntry` (cap 512 each; entries are GC-unlinked and zeroed on return and drained at thread teardown): allocation calls fell from 1,600,139 to 290 (`~110` → `~90 ms`).
- SSA slots mirroring environment values for parameters, loop locals, and uniquely-written top-level locals, so hot reads/writes avoid `p_env_get` while environment cells remain authoritative for ownership/GC (`~90` → `~64 ms`).
- Loop-env entries kept across iterations for slotted locals, avoiding cell release/reallocation per iteration (`~64` → `~33 ms`).
- Env-less never-assigned parameters rooted borrowed via `p_own_borrowed`, and frameless functions that reuse the captured environment when every binding is slotted or native, with no closures, try arms, or risky root writes (`~33` → `~25 ms`).
- A fused `p_index_add_string` for constant-key indexed compound assignment: when the map entry is a sole-owned integer (`rc == 1`, plain map, no locks held) the entry is updated in place under the map lock, preserving `globals()`-view and aliasing semantics otherwise (`~25` → `~16 ms`).
- Micro-trims: parameter slots skip nil initialization, `p_env_root` is skipped when a body has no direct stable call, loop-environment reset is skipped when every body write targets a kept/outside binding, and proven native-integer list indices use `p_index_int` (`~16` → `~14.5 ms`).

Verifications: the full regression suite passes **73/73** (69 original plus new cases 60–63 covering slotted parameters/locals, fused-update aliasing, loop reset semantics, and spawn through a slotted callee), an AddressSanitizer/UndefinedBehaviorSanitizer run of the suite passes 73/73, and a 44-case differential hazard suite against the pre-optimization compiler reported zero mismatches. The five other serial workloads (scalar, calls, list, map, string) show no regression, and on this sandbox the dynamic benchmark measures about **14.5 ms** versus about **116 ms** for the pre-optimization build (interleaved 21-run medians, output `533331` in both).

### Two-mode integer lists: packed storage and guarded inline access (2026-12-14, continued)

The runtime list already had the two-mode shape the plan called for, in a more compact form than a plain `int64_t` buffer: `integerOnly` lists keep elements in a packed `intItems` buffer with element width 1, 2, 4 or 8 chosen from the values stored, and `list_promote()` boxes those elements and switches to the generic `PValue*` array the first time a non-integer is stored. Empty and integer-only literals start in integer mode, no per-element refcounting or cycle tracing happens while in that mode, and helpers such as `sort`/`sum`/`indexOf` read the packed buffer directly. What was missing was compiler-side inline access and loop-mark elision for the push/index/store forms.

Added guarded QBE fast paths for proven-integer `push(list, v)`, `list[i]` reads and `list[i] = v` writes: when the container is a non-null integer-only list, the index is in bounds, a push has spare capacity, and the value fits the packed width (tested arithmetically by sign-extension), the packed buffer is accessed directly; every other case falls back to the runtime (`p_list_push_int`, `p_index_int`, or the new `p_index_set_int`, which preserves append-at-`len+1`, widening, promotion and out-of-range errors without boxing). Inline sequences are only emitted for programs with no concurrency. Loop bodies whose list operations are all of this register-free form (slot-loaded list, proven-integer operands) no longer take a per-iteration resource mark.

Interleaved measurements on this sandbox (identical outputs): the `list` workload median fell from about **1.60 ms to 1.37 ms** (31 runs), and a 600,000-element variant fell from about **6.69 ms to 3.90 ms** (15 runs); the dynamic benchmark is unchanged at about **14.6 ms**. Regression case 64 covers promotion mid-loop (by indexed assignment and by push), aliasing across promotion, width widening, out-of-bounds reads/writes, `sort`/`sum`/`indexOf` on integer lists, deep-copy isolation, and `memoryStats()`. The full suite passes **74/74**, including under ASan/UBSan, and the differential hazard suite still reports zero mismatches.

### Dynamic benchmark: remaining hot-path trims (2026-12-14, continued)

Re-profiling the dynamic workload at about **14.6 ms** (runtime profile still 278 allocation calls, but 1,100,370 retains / 999,992 releases over 200,000 iterations) and ablating with the current compiler — inlined body 6.3 ms, call-only 8.5 ms, type-check-only call 10.6 ms, index-only loop 3.6 ms — showed the remaining cost is call-frame and bookkeeping traffic rather than allocation. Four register-free cuts were taken:

- `type(x) == "lit"` used as an `if`/`while` condition now jumps on the raw `p_type_matches` result instead of boxing through `p_bool` + `p_truthy` (two runtime calls per iteration in this workload).
- Per-statement resource marks are skipped for `Return` statements (they exit through `p_exit` to the function mark, so the statement pop was unreachable) and for `if` statements whose condition registers nothing and whose branches create no child environment.
- `container[key] += len(x)` has a fused runtime form (`p_index_add_string_len`) that adds the raw length to a sole-owned integer entry without boxing the length temporary.
- Loop-slot locals whose loop body contains no `try` skip the per-iteration environment store: discovery already proves the slot is written before any read each iteration and never read outside the loop, captured, or exposed, so the slot is the only reader. (Bodies containing `try` keep the store, since a catch block could otherwise observe a stale slot after a throwing right-hand side.)

Interleaved 31-run medians on this sandbox: **14.77 → 12.27 ms** (output `533331`), with retains/releases falling by exactly 200,000 each. The other five serial workloads are unchanged. Regression case 65 covers the new paths (type-test conditions in `if`/`while`, fused len-add with a shared entry fallback, loop slot with `try` in the body). Suite passes **75/75** including ASan/UBSan; differential hazards report zero mismatches. The remaining gap to the inlined-body ablation is the call frame itself (argument rooting/registration, return-value registration); closing it would need general function inlining or a discard-result direct-call entry, neither of which is a mechanical trim.

## Round 3: hash maps, structural equality, const folding

Maps moved from linear linked-list lookup to an insertion-ordered hash
table (power-of-two buckets, entries still chained in insertion order);
`==` on lists/maps is now structural (iterative, cycle-safe); `const`
bindings and provably-never-mutated literals fold integer fields,
elements, and lengths to compile-time constants.

Many-key workload (200k string-key inserts + lookups is now bounded by a
pre-existing codegen limitation — `alloc8` slots inside loop bodies grow
the stack per iteration and overflow near ~180k iterations of that shape;
confirmed present in the pre-change compiler too, unrelated to this round):

- 100k inserts + 100k lookups: ~0.15s (was quadratic; 20k alone took
  ~6.6s in the previous compiler, implying minutes at 100k).

Existing benchmarks unchanged in output; medians vs the pre-change
compiler were within noise (map/list/string/calls/scalar parity).
