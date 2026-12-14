# Memory and performance report

**Date:** 2026-12-14  
**Revision tested:** `4d3b7de` (with uncommitted memory-stress regression test)  
**Platform:** Arena sandbox; benchmark driver uses seven-run medians.

## Correctness and memory handling

- Regression suite: **64/64 passed** (`bash tests/run_tests.sh`).
- AddressSanitizer/UndefinedBehaviorSanitizer: the full suite passed **63/63** before adding the new stress case. The new stress case also passed separately under `CC=/tmp/sancc ASAN_OPTIONS=detect_leaks=0`.
- Stress case performs 2,000 iterations building self-referential lists and maps, drops the external references, then forces collection through `memoryStats()`. Both `collections > 0` and `collectedObjects > 0` were true under normal and sanitizer runs.
- Sanitizer invocation disables leak detection (`detect_leaks=0`); this run checks address/undefined behavior, not process-exit leak totals.

## Performance versus optimized C

Seven-run medians from `python3 benchmarks/performance/run.py --runs 7`; outputs matched between Piskra, C, and Python for the serial workloads.

| Workload | Piskra | C `-O2` | Piskra / C | Output |
|---|---:|---:|---:|---:|
| scalar | 20.443 ms | 18.165 ms | 1.13x | 992237507 |
| calls | 6.041 ms | 1.531 ms | 3.95x | 14399202 |
| list | 5.498 ms | 2.101 ms | 2.62x | 2878839 |
| map | 4.283 ms | 1.237 ms | 3.46x | 3500000 |
| string | 4.822 ms | 1.428 ms | 3.38x | 6000 |

Concurrency outputs matched (`95832042`): Piskra parallel **20.847 ms** vs C pthreads **26.162 ms** (Piskra 20% faster); Piskra serial **29.325 ms** vs C serial **37.552 ms** (Piskra 22% faster).

## Takeaway

The memory stress and sanitizer checks found no failure, and the collector reports reclaimed cyclic values. On these runs Piskra is close to C for scalar arithmetic and faster on the included concurrency workload, but function calls and collection-heavy list/map/string workloads have notable overhead. These are microbenchmarks, not a broad application-level performance guarantee.
