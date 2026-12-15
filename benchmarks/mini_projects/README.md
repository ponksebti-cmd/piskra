# Mini-project benchmarks: Piskra vs C

These are small end-to-end programs rather than isolated microbenchmarks:

1. **Telemetry aggregation** — 240,000 categorical events, string-keyed counts,
   weighted total, and final map traversal. C uses a fixed-size open-addressed
   table of interned/static vocabulary strings; Piskra uses a normal dynamic map.
2. **Prime sieve** — Sieve of Eratosthenes to 120,000. Piskra uses its list
   operations and one-based indexing; C uses a byte array.
3. **JSON analytics** — read a generated 12,000-row JSON fixture, parse it,
   sum numeric fields, and count active rows. Both use the same yyjson version;
   C iterates the yyjson DOM directly while Piskra converts the document into
   Piskra maps/lists and then traverses those values.

Run from any directory after building the compiler:

```sh
make
python3 benchmarks/mini_projects/run.py --runs 7
```

The runner compiles both implementations before timing, generates the JSON
fixture outside the timed process, validates identical output, then reports
median fresh-process wall time and child peak RSS. Piskra programs are compiled
to native executables before timing; C baselines use `cc -O3 -DNDEBUG`. The
measurement helper uses GNU `time` when available, otherwise a small `wait4`
launcher so RSS belongs to the measured executable, not the Python runner.
`--json-out file.json` saves raw medians and timing ranges; `--data-rows` changes
the JSON workload size.

These comparisons intentionally expose runtime costs as well as computation.
They do not isolate identical data structures: the C sieve uses one byte per
flag, and the C telemetry program uses a hand-sized specialized hash table,
while Piskra uses general lists/maps with dynamic values, reference management,
and cycle collection. In JSON analytics, C leaves values in yyjson's DOM while
Piskra materializes maps and lists. Results are useful for locating costs, not
for claiming a universal Piskra/C ratio. The workloads are single-threaded,
run in fresh processes, and include executable startup in elapsed time; compiler
startup/compilation is excluded.
