# Memory and performance report

**Date:** 2026-12-14  
**Revision tested:** worktree based on `86399c3` plus the map-specialization changes
**Platform:** Arena sandbox; benchmark driver uses seven-run medians unless otherwise noted.

## Correctness and memory handling

- Regression suite: **64/64 passed** (`bash tests/run_tests.sh`).
- AddressSanitizer/UndefinedBehaviorSanitizer: the full suite passed **63/63** before adding the new stress case. The new stress case also passed separately under `CC=/tmp/sancc ASAN_OPTIONS=detect_leaks=0`.
- Stress case performs 2,000 iterations building self-referential lists and maps, drops the external references, then forces collection through `memoryStats()`. Both `collections > 0` and `collectedObjects > 0` were true under normal and sanitizer runs.
- Sanitizer invocation disables leak detection (`detect_leaks=0`); this run checks address/undefined behavior, not process-exit leak totals.

## Performance versus optimized C

Seven-run medians from `python3 benchmarks/performance/run.py --runs 7`; outputs matched between Piskra, C, and Python for the serial workloads.

| Workload | Piskra | C `-O2` | Piskra / C | Output |
|---|---:|---:|---:|---:|
| scalar | 17.591 ms | 17.256 ms | 1.02x | 992237507 |
| calls | 3.682 ms | 1.806 ms | 2.04x | 14399202 |
| list | 3.263 ms | 1.642 ms | 1.99x | 2878839 |
| map | 3.828 ms | 1.313 ms | 2.92x | 3500000 |
| string | 5.029 ms | 1.367 ms | 3.68x | 6000 |

Concurrency outputs matched (`95832042`): Piskra parallel **25.568 ms** vs C pthreads **26.326 ms** (Piskra 3% faster); Piskra serial **28.152 ms** vs C serial **28.335 ms** (Piskra 1% faster).

An isolated nine-run comparison of the map workload, compiling the same source with the previous code generator versus the proven-static-map-field optimization, measured **3.798 ms → 3.474 ms** (about 8.5% faster), with identical output. This small win applies only to statically proven maps with a single top-level write of an integer literal to a literal string key and no escaping aliases.

## Takeaway

The memory stress and sanitizer checks found no failure, and the collector reports reclaimed cyclic values. The new conservative map optimization provides a modest, isolated improvement; function calls and string operations still have notable overhead, and the broader workloads remain microbenchmarks rather than an application-level performance guarantee. A direct-call prototype was measured and discarded because its specialized call workload was slower (348.7 ms without it, 368.4 ms with it).
