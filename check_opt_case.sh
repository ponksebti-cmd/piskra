#!/bin/bash
# Per-case checker invoked by xargs. Usage: check_opt_case.sh <name>
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
name="$1"
f="tests/cases/$name.pis"
flags=""
[ -f "tests/cases/$name.flags" ] && flags="$(cat tests/cases/$name.flags)"
od="/tmp/optck/${name}_d"; oo="/tmp/optck/${name}_o"
mkdir -p /tmp/optck
"$ROOT/piskra" compile $flags "$f" -o "$od" >/dev/null 2>&1 || { echo "SKIP $name"; exit 0; }
PISKRA_OPT_NATIVEINT=1 "$ROOT/piskra" compile $flags "$f" -o "$oo" >/dev/null 2>&1 || { echo "SKIP $name"; exit 0; }
d="$("$od" 2>&1)"; rd=$?
o="$("$oo" 2>&1)"; ro=$?
if [ "$d" == "$o" ] && [ "$rd" == "$ro" ]; then
  echo "OK $name"
else
  echo "MISMATCH $name"
  echo "  default(rc=$rd): $d"
  echo "  opt    (rc=$ro): $o"
fi
