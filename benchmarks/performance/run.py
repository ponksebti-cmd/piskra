#!/usr/bin/env python3
"""Compile and compare small Piskra/C/Python/Go performance workloads.

Run from any directory: python3 benchmarks/performance/run.py [--runs 7]
Compilation is excluded from timings; process startup and output are included.
Go is optional; install it to include the Go column. Use --micro-only to skip
concurrency, --concurrency-only to run just concurrency, and --invocations 5
to take the median of five sets of runs. Python concurrency uses processes.
"""
import argparse
import json
import multiprocessing
import os
import pathlib
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
SUITE = pathlib.Path(__file__).resolve().parent


def run_once(command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout.strip()


def benchmark(name, commands, runs, invocations):
    outputs = {label: run_once(command) for label, command in commands.items()}
    if len(set(outputs.values())) != 1:
        raise SystemExit(f"{name}: output mismatch: {outputs}")
    samples = {label: [] for label in commands}
    labels = list(commands)
    for invocation in range(invocations):
        for label in labels:
            samples[label].append([])
        for index in range(runs):
            offset = (index + invocation) % len(labels)
            order = labels[offset:] + labels[:offset]
            for label in order:
                start = time.perf_counter()
                output = run_once(commands[label])
                elapsed = (time.perf_counter() - start) * 1000
                if output != outputs[label]:
                    raise SystemExit(f"{name}/{label}: output changed during timing")
                samples[label][-1].append(elapsed)
    results = {}
    for label, groups in samples.items():
        medians = [statistics.median(group) for group in groups]
        results[label] = {
            "median_ms": statistics.median(medians),
            "invocation_medians_ms": medians,
            "samples_ms": groups,
        }
    return {"name": name, "output": outputs[labels[0]], "results": results}


def report(case):
    print(
        f"{case['name']:11} output={case['output']:>10}  "
        + " | ".join(f"{label}: {result['median_ms']:.3f} ms" for label, result in case["results"].items())
    )
    if "speedups" in case:
        print("  serial / parallel: " + " | ".join(f"{label}: {ratio:.2f}x" for label, ratio in case["speedups"].items()))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--invocations", type=int, default=1)
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--micro-only", action="store_true", help="skip the concurrency workload")
    selection.add_argument("--concurrency-only", action="store_true", help="run only the concurrency workload")
    parser.add_argument("--no-go", action="store_true", help="skip Go even if installed")
    parser.add_argument("--json-out", type=pathlib.Path)
    args = parser.parse_args()
    if args.runs < 1 or args.invocations < 1:
        parser.error("--runs and --invocations must be positive")
    compiler = ROOT / "piskra"
    if not compiler.exists():
        parser.error("build Piskra first with `make`")
    go = None if args.no_go else shutil.which("go")
    go_version = subprocess.check_output([go, "version"], text=True).strip() if go else None
    print(f"Fresh-process medians: {args.invocations} invocation(s) of {args.runs} run(s) per language.")
    print(f"Go toolchain: {go_version or 'not found / disabled; Go benchmarks skipped'}", flush=True)
    cases = []
    cpu_count = len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else os.cpu_count()
    python_start_method = "fork" if "fork" in multiprocessing.get_all_start_methods() else "spawn"
    if args.concurrency_only:
        print(f"Concurrency: 4 independent jobs; {cpu_count or 'unknown'} CPU(s) visible; Python processes use {python_start_method}.")

    with tempfile.TemporaryDirectory(prefix="piskra-perf-") as temp_name:
        temp = pathlib.Path(temp_name)
        for name in (() if args.concurrency_only else ("scalar", "calls", "list", "map", "string")):
            pis = temp / f"{name}-piskra"
            c_binary = temp / f"{name}-c"
            subprocess.run([str(compiler), "compile", str(SUITE / f"{name}.pis"), "-o", str(pis)], check=True)
            subprocess.run(["cc", "-O2", str(SUITE / f"{name}.c"), "-o", str(c_binary)], check=True)
            commands = {
                "Piskra": [str(pis)],
                "C -O2": [str(c_binary)],
                "CPython": ["python3", str(SUITE / f"{name}.py")],
            }
            if go:
                go_binary = temp / f"{name}-go"
                subprocess.run([go, "build", "-o", str(go_binary), str(SUITE / "go" / f"{name}.go")], check=True)
                commands["Go"] = [str(go_binary)]
            case = benchmark(name, commands, args.runs, args.invocations)
            cases.append(case)
            report(case)

        if not args.micro_only:
            # Four identical CPU-bound jobs. Python uses processes, not threads:
            # CPython's GIL would make a thread baseline misleading here.
            pis = temp / "concurrency-piskra"
            pis_serial = temp / "concurrency-piskra-serial"
            c_binary = temp / "concurrency-c"
            subprocess.run([str(compiler), "compile", str(SUITE / "concurrency.pis"), "-o", str(pis)], check=True)
            subprocess.run([str(compiler), "compile", str(SUITE / "concurrency_serial.pis"), "-o", str(pis_serial)], check=True)
            subprocess.run(["cc", "-O2", "-pthread", str(SUITE / "concurrency.c"), "-o", str(c_binary)], check=True)
            commands = {
                "Piskra serial": [str(pis_serial)],
                "Piskra parallel": [str(pis)],
                "C serial": [str(c_binary)],
                "C pthreads": [str(c_binary), "parallel"],
            }
            if go:
                go_binary = temp / "concurrency-go"
                subprocess.run([go, "build", "-o", str(go_binary), str(SUITE / "go" / "concurrency.go")], check=True)
                commands["Go serial"] = [str(go_binary)]
                commands["Go goroutines"] = [str(go_binary), "parallel"]
            commands["CPython serial"] = ["python3", str(SUITE / "concurrency.py")]
            commands["CPython processes"] = ["python3", str(SUITE / "concurrency.py"), "parallel"]
            case = benchmark("concurrency", commands, args.runs, args.invocations)
            case["jobs"] = 4
            case["iterations_per_job"] = 2_000_001
            case["cpu_count"] = cpu_count
            case["python_start_method"] = python_start_method
            pairs = {
                "Piskra": ("Piskra serial", "Piskra parallel"),
                "C": ("C serial", "C pthreads"),
                "Go": ("Go serial", "Go goroutines"),
                "CPython": ("CPython serial", "CPython processes"),
            }
            case["speedups"] = {
                language: case["results"][serial]["median_ms"] / case["results"][parallel]["median_ms"]
                for language, (serial, parallel) in pairs.items()
                if serial in case["results"] and parallel in case["results"]
            }
            cases.append(case)
            report(case)

    if args.json_out:
        args.json_out.write_text(json.dumps({
            "runs": args.runs,
            "invocations": args.invocations,
            "go_toolchain": go_version,
            "python_toolchain": sys.version.split()[0],
            "platform": platform.system(),
            "machine": platform.machine(),
            "cpu_count": cpu_count,
            "cases": cases,
        }, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote raw results to {args.json_out}")


if __name__ == "__main__":
    main()
