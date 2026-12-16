#!/bin/bash
# Parallel verify: default vs PISKRA_OPT_NATIVEINT output identical for every
# runnable test case. Compiles each .pis twice (default + opt) and diffs stdout.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"
names=()
for f in tests/cases/*.pis; do
  name="$(basename "$f" .pis)"
  [ -f "tests/cases/$name.error" ] && continue
  [ -f "tests/cases/$name.stdout" ] || continue
  names+=("$name")
done
printf '%s\n' "${names[@]}" | xargs -P "$(nproc)" -I{} "$ROOT/check_opt_case.sh" {}
echo "DONE"
