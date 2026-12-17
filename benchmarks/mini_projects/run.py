#!/usr/bin/env python3
"""Compile and compare small Piskra/C/Go projects (wall time and peak RSS).

Run from the repository root or any directory:
    python3 benchmarks/mini_projects/run.py --runs 5

Compilation and fixture generation are excluded. Each measured invocation is a
fresh process; GNU time reports child maximum RSS in KiB. Go is optional and
is included when found on PATH. Comparisons are algorithm-level, not a claim
that the implementations do identical work.
"""
from __future__ import annotations
import argparse
import json
import pathlib
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
SUITE = pathlib.Path(__file__).resolve().parent
GO_SUITE = ROOT / "benchmarks" / "go_compare"


def require(command: str) -> str:
    found = shutil.which(command)
    if not found:
        raise SystemExit(f"required command not found: {command}")
    return found


def compile_c(src: pathlib.Path, out: pathlib.Path, extra: list[str] | None = None) -> None:
    subprocess.run([require("cc"), "-O3", "-DNDEBUG", *(extra or []), str(src), "-o", str(out)], check=True)


def sample(command: list[str], measurer: list[str], gnu_time: bool) -> tuple[str, float, int]:
    start = time.perf_counter()
    wrapped = [*measurer, "-f", "%M", "--", *command] if gnu_time else [*measurer, *command]
    proc = subprocess.run(wrapped, capture_output=True, text=True)
    elapsed = time.perf_counter() - start
    if proc.returncode:
        raise SystemExit(f"command failed ({proc.returncode}): {command}\n{proc.stderr}")
    lines = proc.stderr.strip().splitlines()
    try:
        if gnu_time:
            rss_kib = int(lines[-1].strip())
        else:
            rss_kib = int(next(line.split("=", 1)[1] for line in reversed(lines)
                               if line.startswith("PISKRA_RSS_KIB=")))
    except (IndexError, StopIteration, ValueError):
        raise SystemExit(f"could not read child RSS output for {command}: {proc.stderr!r}")
    return " ".join(proc.stdout.split()), elapsed * 1000, rss_kib


def compile_piskra(compiler: pathlib.Path, source: pathlib.Path, output: pathlib.Path) -> None:
    subprocess.run([str(compiler), "compile", str(source), "-o", str(output)], check=True)


def compile_go(go: str, source: pathlib.Path, output: pathlib.Path) -> None:
    subprocess.run([go, "build", "-o", str(output), str(source)], check=True)


def run_case(name: str, commands: dict[str, list[str]], runs: int, measurer: list[str], gnu_time: bool) -> dict:
    expected = None
    results = {label: {"ms": [], "rss_kib": []} for label in commands}
    # One warm-up catches semantic/output mismatches before collecting samples.
    for label, command in commands.items():
        out, _, _ = sample(command, measurer, gnu_time)
        if expected is None:
            expected = out
        elif out != expected:
            raise SystemExit(f"{name}: output mismatch ({label}): {out!r} != {expected!r}")
    labels = list(commands)
    for i in range(runs):
        # Rotate order to reduce systematic first/last-run bias.
        order = labels[i % len(labels):] + labels[:i % len(labels)]
        for label in order:
            out, ms, rss = sample(commands[label], measurer, gnu_time)
            if out != expected:
                raise SystemExit(f"{name}/{label}: output changed during run")
            results[label]["ms"].append(ms)
            results[label]["rss_kib"].append(rss)
    summary = {}
    for label, vals in results.items():
        summary[label] = {
            "median_ms": statistics.median(vals["ms"]),
            "median_rss_kib": statistics.median(vals["rss_kib"]),
            "range_ms": [min(vals["ms"]), max(vals["ms"])],
        }
    return {"name": name, "output": expected, "results": summary}


def make_fixture(path: pathlib.Path, count: int = 12000) -> None:
    rows = [{"id": i, "amount": (i * 17) % 997, "active": i % 3 != 0,
             "label": f"sensor-{i % 64}"} for i in range(count)]
    path.write_text(json.dumps(rows, separators=(",", ":")), encoding="utf-8")


def report(cases: list[dict], runs: int, go_version: str | None) -> None:
    print(f"Mini-project benchmarks — median of {runs} fresh-process runs; C compiled -O3")
    print(f"Go toolchain: {go_version or 'not found / disabled; Go benchmarks skipped'}")
    print("Output equality checked for all implementations. RSS is maximum resident set size (KiB).")
    print()
    print(f"{'project':20} {'lang':8} {'time ms':>10} {'vs C':>8} {'peak MiB':>11} {'vs C':>8}")
    print("-" * 74)
    for case in cases:
        c = case["results"]["C"]
        for label in case["results"]:
            r = case["results"][label]
            speed = r["median_ms"] / c["median_ms"]
            mem = r["median_rss_kib"] / c["median_rss_kib"] if c["median_rss_kib"] else 0
            speed_text = "1.00x" if label == "C" else f"{speed:.2f}x"
            mem_text = "1.00x" if label == "C" else f"{mem:.2f}x"
            print(f"{case['name']:20} {label:8} {r['median_ms']:10.3f} {speed_text:>8} {r['median_rss_kib']/1024:11.2f} {mem_text:>8}")
        print(f"  output: {case['output']}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--json-out", type=pathlib.Path)
    parser.add_argument("--data-rows", type=int, default=12000)
    parser.add_argument("--no-go", action="store_true", help="skip Go even if installed")
    args = parser.parse_args()
    if args.runs < 1 or args.data_rows < 1:
        parser.error("--runs and --data-rows must be positive")
    compiler = ROOT / "piskra"
    if not compiler.is_file():
        raise SystemExit("Piskra binary missing; run `make` first")
    go = None if args.no_go else shutil.which("go")
    go_version = subprocess.check_output([go, "version"], text=True).strip() if go else None
    cases = []
    with tempfile.TemporaryDirectory(prefix="piskra-mini-perf-") as td:
        temp = pathlib.Path(td)
        time_bin = "/usr/bin/time" if pathlib.Path("/usr/bin/time").exists() else None
        if time_bin:
            measurer, gnu_time = [time_bin], True
        else:
            helper = temp / "rss_exec"
            subprocess.run([require("cc"), "-O2", str(SUITE / "rss_exec.c"), "-o", str(helper)], check=True)
            measurer, gnu_time = [str(helper)], False
        # 1) Categorical telemetry aggregation: dynamic string-key map updates
        # versus an optimized open-addressed C table.
        pis = temp / "telemetry.pis"; pbin = temp / "telemetry-piskra"; cbin = temp / "telemetry-c"
        compile_piskra(compiler, SUITE / "telemetry_aggregate.pis", pbin)
        compile_c(SUITE / "telemetry_aggregate.c", cbin)
        commands = {"Piskra": [str(pbin)], "C": [str(cbin)]}
        if go:
            gbin = temp / "telemetry-go"
            compile_go(go, GO_SUITE / "telemetry_aggregate.go", gbin)
            commands["Go"] = [str(gbin)]
        cases.append(run_case("telemetry aggregate", commands, args.runs, measurer, gnu_time))

        # 2) Sieve: Piskra's packed/dynamic list path versus a byte-array C sieve.
        pis = SUITE / "prime_sieve.pis"; pbin = temp / "sieve-piskra"; cbin = temp / "sieve-c"
        compile_piskra(compiler, pis, pbin); compile_c(SUITE / "prime_sieve.c", cbin)
        commands = {"Piskra": [str(pbin)], "C": [str(cbin)]}
        if go:
            gbin = temp / "sieve-go"
            compile_go(go, GO_SUITE / "prime_sieve.go", gbin)
            commands["Go"] = [str(gbin)]
        cases.append(run_case("prime sieve", commands, args.runs, measurer, gnu_time))

        # 3) JSON analytics over one shared fixture. Piskra/C use yyjson;
        # Piskra materializes native maps/lists and Go decodes typed rows.
        fixture = temp / "telemetry.json"; make_fixture(fixture, args.data_rows)
        source = (SUITE / "json_analytics.pis").read_text(encoding="utf-8")
        source = source.replace('"@@DATA_PATH@@"', json.dumps(str(fixture)))
        pis = temp / "json_analytics.pis"; pis.write_text(source, encoding="utf-8")
        pbin = temp / "json-piskra"; cbin = temp / "json-c"
        compile_piskra(compiler, pis, pbin)
        yyobj = temp / "yyjson.o"
        subprocess.run([require("cc"), "-O3", "-DNDEBUG", "-I", str(ROOT / "runtime/vendor/yyjson"), "-c", str(ROOT / "runtime/vendor/yyjson/yyjson.c"), "-o", str(yyobj)], check=True)
        subprocess.run([require("cc"), "-O3", "-DNDEBUG", "-I", str(ROOT / "runtime/vendor/yyjson"), str(SUITE / "json_analytics.c"), str(yyobj), "-o", str(cbin)], check=True)
        commands = {"Piskra": [str(pbin)], "C": [str(cbin), str(fixture)]}
        if go:
            gbin = temp / "json-go"
            compile_go(go, GO_SUITE / "json_analytics.go", gbin)
            commands["Go"] = [str(gbin), str(fixture)]
        cases.append(run_case("JSON analytics", commands, args.runs, measurer, gnu_time))

    report(cases, args.runs, go_version)
    if args.json_out:
        args.json_out.write_text(json.dumps({"runs": args.runs, "data_rows": args.data_rows, "go_toolchain": go_version, "cases": cases}, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote raw results to {args.json_out}")

if __name__ == "__main__":
    main()
