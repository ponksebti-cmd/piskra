# Memory and performance report

**Date:** 2026-12-14  
**Revision tested:** worktree based on `d7c1486` plus the string-builder fast path
**Platform:** Arena sandbox; benchmark driver uses seven-run medians unless otherwise noted.

## Correctness and memory handling

- Regression suite: **66/66 passed** (`bash tests/run_tests.sh`).
- AddressSanitizer/UndefinedBehaviorSanitizer: the full suite passed **63/63** before the later targeted regression cases were added. The cyclic-memory stress case, map-specialization safety case, string-builder fast case, and string-builder alias fallback case also passed individually under `CC=/tmp/sancc ASAN_OPTIONS=detect_leaks=0`.
- Stress case performs 2,000 iterations building self-referential lists and maps, drops the external references, then forces collection through `memoryStats()`. Both `collections > 0` and `collectedObjects > 0` were true under normal and sanitizer runs.
- Sanitizer invocation disables leak detection (`detect_leaks=0`); this run checks address/undefined behavior, not process-exit leak totals.

## Performance versus optimized C

Seven-run medians from `python3 benchmarks/performance/run.py --runs 7`; outputs matched between Piskra, C, and Python for the serial workloads.

| Workload | Piskra | C `-O2` | Piskra / C | Output |
|---|---:|---:|---:|---:|
| scalar | 17.772 ms | 17.548 ms | 1.01x | 992237507 |
| calls | 2.847 ms | 1.455 ms | 1.96x | 14399202 |
| list | 2.173 ms | 1.196 ms | 1.82x | 2878839 |
| map | 3.654 ms | 1.135 ms | 3.22x | 3500000 |
| string | 1.449 ms | 1.062 ms | 1.36x | 6000 |

Concurrency outputs matched (`95832042`): Piskra parallel **19.933 ms** vs C pthreads **25.921 ms** (Piskra 23% faster); Piskra serial **25.875 ms** vs C serial **26.675 ms** (Piskra 3% faster).

Isolated nine-run comparisons with identical outputs:
- Map workload, previous code generator vs proven static map-field optimization: **3.798 ms → 3.474 ms** (about 8.5% faster).
- String workload, repeated fresh concatenation vs builder fast path: **3.876 ms → 1.478 ms** (about 2.6x faster). The builder keeps a geometrically grown buffer, appends literal fragments, and materializes a string snapshot only when observed. The fast path is enabled only when conservative alias analysis proves the binding safe; escaping aliases retain the ordinary concatenation path.

## Takeaway

The memory stress and sanitizer checks found no failure, and the collector reports reclaimed cyclic values. The builder optimization brings the string benchmark close to C. Function calls and maps remain slower and are the next measurable targets. These are microbenchmarks, not an application-level performance guarantee. A direct-call prototype was measured and discarded because its specialized call workload was slower (348.7 ms without it, 368.4 ms with it).
