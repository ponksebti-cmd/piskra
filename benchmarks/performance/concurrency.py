#!/usr/bin/env python3
"""Four CPU-bound jobs; parallel mode uses processes, not GIL-bound threads."""

import multiprocessing
import sys

JOBS = 4
ITERATIONS = 2_000_001
MODULUS = 1_000_000_007


def work(seed):
    acc = 0
    for i in range(1, ITERATIONS + 1):
        acc = (acc + (i + seed) * 3) % MODULUS
    return acc


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "parallel":
        method = "fork" if "fork" in multiprocessing.get_all_start_methods() else "spawn"
        with multiprocessing.get_context(method).Pool(processes=JOBS) as pool:
            total = sum(pool.map(work, range(1, JOBS + 1), chunksize=1))
    else:
        total = sum(work(seed) for seed in range(1, JOBS + 1))
    print(total)


if __name__ == "__main__":
    main()
