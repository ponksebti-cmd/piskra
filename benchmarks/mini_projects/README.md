# Mini-project benchmarks: Piskra vs C (optional Go)

These are small end-to-end programs rather than isolated microbenchmarks:

1. **Telemetry aggregation** — 240,000 categorical events, string-keyed counts,
   weighted total, and final map traversal. C uses a fixed-size open-addressed
   table of interned/static vocabulary strings; Piskra uses a normal dynamic map.
2. **Prime sieve** — Sieve of Eratosthenes to 120,000. Piskra uses its list
   operations and one-based indexing; C uses a byte array.
3. **JSON analytics** — read a generated 12,000-row JSON fixture, parse it,
   sum numeric fields, and count active rows. Piskra and C use the same yyjson version;
   C iterates the yyjson DOM directly while Piskra converts the document into
   Piskra maps/lists and then traverses those values.

Run from any directory after building the compiler:

```sh
make
python3 benchmarks/mini_projects/run.py --runs 7
```

The runner compiles all available implementations before timing, generates the JSON
fixture outside the timed process, validates identical output, then reports
median fresh-process wall time and child peak RSS. Piskra programs are compiled
to native executables before timing; C baselines use `cc -O3 -DNDEBUG`. The
measurement helper uses GNU `time` when available, otherwise a small `wait4`
launcher so RSS belongs to the measured executable, not the Python runner.
`--json-out file.json` saves raw medians and timing ranges; `--data-rows` changes
the JSON workload size. Go is automatically included when `go` is on `PATH`;
use `--no-go` to reproduce the earlier Piskra/C-only measurements. The Go
implementations are in `benchmarks/go_compare/`: telemetry uses a native map,
the sieve uses a `[]bool`, and JSON uses `encoding/json` with typed rows. Python
is not part of this harness.

These comparisons intentionally expose runtime costs as well as computation.
They do not isolate identical data structures: the C sieve uses one byte per
flag, and the C telemetry program uses a hand-sized specialized hash table,
while Piskra uses general lists/maps with dynamic values, reference management,
and cycle collection. In JSON analytics, C leaves values in yyjson's DOM while
Piskra materializes maps and lists. Results are useful for locating costs, not
for claiming a universal Piskra/C ratio. The workloads are single-threaded,
run in fresh processes, and include executable startup in elapsed time; compiler
startup/compilation is excluded.

The earlier Piskra/C measured follow-up is in
[`results_2026-12-16.md`](results_2026-12-16.md); the original historical
report is [`results_2026-12-14.md`](results_2026-12-14.md). The separate matched
11-run Piskra/C/Go snapshot is in [`results_go.json`](results_go.json).
