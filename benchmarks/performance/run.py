#!/usr/bin/env python3
"""Compile and compare the small Piskra/C/Python performance workloads.

Run from any directory: python3 benchmarks/performance/run.py [--runs 7]
Compilation is excluded from timings; process startup and output are included.
"""
import argparse
import pathlib
import statistics
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
SUITE = pathlib.Path(__file__).resolve().parent


def run_once(command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout.strip()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=7)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be at least one")
    compiler = ROOT / "piskra"
    if not compiler.exists():
        parser.error("build Piskra first with `make`")

    with tempfile.TemporaryDirectory(prefix="piskra-perf-") as temp_name:
        temp = pathlib.Path(temp_name)
        for name in ("scalar", "calls", "list", "map", "string"):
            pis = temp / f"{name}-piskra"
            c_binary = temp / f"{name}-c"
            subprocess.run([str(compiler), "compile", str(SUITE / f"{name}.pis"), "-o", str(pis)], check=True)
            subprocess.run(["cc", "-O2", str(SUITE / f"{name}.c"), "-o", str(c_binary)], check=True)
            commands = {
                "Piskra": [str(pis)],
                "C -O2": [str(c_binary)],
                "CPython": ["python3", str(SUITE / f"{name}.py")],
            }
            outputs = {label: run_once(command) for label, command in commands.items()}
            if len(set(outputs.values())) != 1:
                raise SystemExit(f"{name}: output mismatch: {outputs}")
            medians = {}
            for label, command in commands.items():
                samples = []
                for _ in range(args.runs):
                    start = time.perf_counter()
                    output = run_once(command)
                    samples.append(time.perf_counter() - start)
                    if output != outputs[label]:
                        raise SystemExit(f"{name}/{label}: output changed during timing")
                medians[label] = statistics.median(samples) * 1000
            print(
                f"{name:8} output={outputs['Piskra']:>10}  "
                + " | ".join(f"{label}: {ms:.3f} ms" for label, ms in medians.items())
            )

        # Compare the same four independent integer jobs when run using
        # Piskra tasks, C pthreads, and serial C. Python is intentionally left
        # out here: its GIL makes it a misleading baseline for CPU threads.
        pis = temp / "concurrency-piskra"
        pis_serial = temp / "concurrency-piskra-serial"
        c_binary = temp / "concurrency-c"
        subprocess.run([str(compiler), "compile", str(SUITE / "concurrency.pis"), "-o", str(pis)], check=True)
        subprocess.run([str(compiler), "compile", str(SUITE / "concurrency_serial.pis"), "-o", str(pis_serial)], check=True)
        subprocess.run(["cc", "-O2", "-pthread", str(SUITE / "concurrency.c"), "-o", str(c_binary)], check=True)
        commands = {
            "Piskra parallel": [str(pis)],
            "Piskra serial": [str(pis_serial)],
            "C pthreads": [str(c_binary), "parallel"],
            "C serial": [str(c_binary)],
        }
        outputs = {label: run_once(command) for label, command in commands.items()}
        if len(set(outputs.values())) != 1:
            raise SystemExit(f"concurrency: output mismatch: {outputs}")
        medians = {}
        for label, command in commands.items():
            samples = []
            for _ in range(args.runs):
                start = time.perf_counter()
                output = run_once(command)
                samples.append(time.perf_counter() - start)
                if output != outputs[label]:
                    raise SystemExit(f"concurrency/{label}: output changed during timing")
            medians[label] = statistics.median(samples) * 1000
        print(
            f"{'concurrency':8} output={outputs['Piskra parallel']:>10}  "
            + " | ".join(f"{label}: {ms:.3f} ms" for label, ms in medians.items())
        )


if __name__ == "__main__":
    main()
