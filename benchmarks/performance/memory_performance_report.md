# Memory and performance report

**Date:** 2026-12-14  
**Revision tested:** worktree based on `c139020` plus inline-call loop mark elision
**Platform:** Arena sandbox; benchmark driver uses seven-run medians unless otherwise noted.

## Correctness and memory handling

- Regression suite: **67/67 passed** (`bash tests/run_tests.sh`).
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
