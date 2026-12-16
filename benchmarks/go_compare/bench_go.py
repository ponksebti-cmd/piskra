#!/usr/bin/env python3
"""Piskra vs Go benchmark harness.

Builds and times three mini-project benchmarks for both Piskra and Go, and
checks that both implementations emit identical output. Run from anywhere:

    python3 benchmarks/go_compare/bench_go.py --runs 7

Requires `go` on PATH to produce the Go column; Piskra numbers are always
reported. If `go` is absent you get the Piskra column plus a note to run the
script where Go is installed.

Piskra's fixed-key-map pass (telemetry) is opt-in; set PISKRA_OPT_FIXEDMAP=1
in the environment to include it.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
GO_DIR = pathlib.Path(__file__).resolve().parent
SUITE = ROOT / "benchmarks" / "mini_projects"
PISKRA = ROOT / "piskra"


def make_fixture(path: pathlib.Path, count: int = 12000) -> None:
    rows = [{"id": i, "amount": (i * 17) % 997, "active": i % 3 != 0,
             "label": f"sensor-{i % 64}"} for i in range(count)]
    path.write_text(json.dumps(rows, separators=(",", ":")), encoding="utf-8")


def timed(cmd: list[str], runs: int):
    samples = []
    for _ in range(runs):
        t = time.perf_counter()
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"command failed ({r.returncode}): {cmd}\n{r.stderr}")
        samples.append((time.perf_counter() - t, r.stdout.strip()))
    meds = [s[0] for s in samples]
    return statistics.median(meds) * 1000.0, samples[0][1]


def compile_piskra(src: pathlib.Path, out: pathlib.Path) -> None:
    subprocess.run([str(PISKRA), "compile", str(src), "-o", str(out)], check=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=7)
    ap.add_argument("--data-rows", type=int, default=12000)
    args = ap.parse_args()

    go = shutil.which("go")
    print(f"Piskra vs Go — median of {args.runs} fresh-process runs")
    print(f"Go toolchain: {go if go else 'NOT FOUND — only Piskra numbers reported'}\n")

    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        make_fixture(td / "telemetry.json", args.data_rows)

        pis_src = (SUITE / "json_analytics.pis").read_text(encoding="utf-8")
        pis_src = pis_src.replace('"@@DATA_PATH@@"', json.dumps(str(td / "telemetry.json")))
        (td / "json_analytics.pis").write_text(pis_src, encoding="utf-8")

        piskra_cases = {
            "telemetry aggregate": (SUITE / "telemetry_aggregate.pis", []),
            "prime sieve": (SUITE / "prime_sieve.pis", []),
            "JSON analytics": (td / "json_analytics.pis", [str(td / "telemetry.json")]),
        }
        go_files = {
            "telemetry aggregate": GO_DIR / "telemetry_aggregate.go",
            "prime sieve": GO_DIR / "prime_sieve.go",
            "JSON analytics": GO_DIR / "json_analytics.go",
        }
        go_extra = {
            "telemetry aggregate": [],
            "prime sieve": [],
            "JSON analytics": [str(td / "telemetry.json")],
        }

        piskra_bins = {}
        for name, (src, extra) in piskra_cases.items():
            b = td / (name.replace(" ", "_") + "_piskra")
            compile_piskra(src, b)
            piskra_bins[name] = (str(b), extra)

        go_bins = {}
        if go:
            for name, gp in go_files.items():
                gb = td / (name.replace(" ", "_") + "_go")
                subprocess.run([go, "build", "-o", str(gb), str(gp)], check=True)
                go_bins[name] = (str(gb), go_extra[name])

        results = {}
        for name in piskra_cases:
            pt, pout = timed([piskra_bins[name][0]] + piskra_bins[name][1], args.runs)
            gt = gout = None
            if go:
                gt, gout = timed([go_bins[name][0]] + go_bins[name][1], args.runs)
                if gout != pout:
                    print(f"  WARNING {name}: output mismatch Piskra={pout!r} Go={gout!r}")
            results[name] = (pt, pout, gt, gout)

    print(f"{'project':20} {'Piskra ms':>10} {'Go ms':>10} {'Piskra vs Go':>14}  output")
    print("-" * 74)
    for name, (pt, pout, gt, gout) in results.items():
        gostr = f"{gt:10.2f}" if gt is not None else "      n/a"
        ratio = f"{pt/gt:.2f}x slower" if gt else "  (no go)"
        print(f"{name:20} {pt:10.2f} {gostr} {ratio:>14}  {pout}")
    print("\nRun with `PISKRA_OPT_FIXEDMAP=1 python3 benchmarks/go_compare/bench_go.py` "
          "to also engage Piskra's opt-in fixed-key-map pass on telemetry.")


if __name__ == "__main__":
    main()
