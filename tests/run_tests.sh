#!/bin/bash
# Piskra test runner.
#
# Each tests/cases/<name>.pis is a test case:
#   <name>.stdout  present  -> run the program; stdout must match exactly (exit 0)
#   <name>.error   present  -> `piskra check` must fail and stderr must contain this line
#
# Usage: tests/run_tests.sh
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIKRA="$ROOT/piskra"
if [ ! -x "$PIKRA" ]; then
    echo "piskra binary not found at $PIKRA — run 'make' first" >&2
    exit 1
fi

pass=0
fail=0
failing=()

for f in "$ROOT"/tests/cases/*.pis; do
    name="$(basename "$f" .pis)"
    dir="$(dirname "$f")"
    stdout_file="$dir/$name.stdout"
    error_file="$dir/$name.error"

    if [ -f "$stdout_file" ]; then
        actual="$("$PIKRA" run "$f" 2>&1)"
        code=$?
        expected="$(cat "$stdout_file")"
        if [ "$code" -eq 0 ] && [ "$actual" = "$expected" ]; then
            pass=$((pass + 1))
        else
            fail=$((fail + 1))
            failing+=("$name")
            echo "FAIL: $name"
            echo "  exit code: $code"
            echo "  expected:"
            printf '%s\n' "$expected" | sed 's/^/    | /'
            echo "  got:"
            printf '%s\n' "$actual" | sed 's/^/    | /'
        fi
    elif [ -f "$error_file" ]; then
        err="$("$PIKRA" check "$f" 2>&1)"
        code=$?
        expected="$(cat "$error_file")"
        if [ "$code" -ne 0 ] && printf '%s\n' "$err" | grep -qF "$expected"; then
            pass=$((pass + 1))
        else
            fail=$((fail + 1))
            failing+=("$name")
            echo "FAIL: $name (expected error line containing: $expected)"
            echo "  got: $err"
            echo "  exit code: $code"
        fi
    else
        fail=$((fail + 1))
        failing+=("$name")
        echo "FAIL: $name (no .stdout or .error file present)"
    fi
done

echo
echo "================================"
echo "passed: $pass  failed: $fail  total: $((pass + fail))"
if [ "$fail" -gt 0 ]; then
    echo "failing:"
    printf '  - %s\n' "${failing[@]}"
    exit 1
fi
exit 0
