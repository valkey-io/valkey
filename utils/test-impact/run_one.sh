#!/usr/bin/env bash
# Runs one Valkey Tcl test file against the coverage build (gcc --coverage) and writes its
# coverage as LCOV.
#   run_one.sh <tests/unit/foo.tcl> <lcov out>
# Called by Auryn's command runner (.auryn/tests.toml), several at once: each run takes a slot
# (its own ports and its own copy of tests/, since runtest keeps and wipes tests/tmp), and its own
# gcov folder (GCOV_PREFIX). Exits with the test's status; a test that started no server writes an
# empty LCOV ("ran, covered nothing").
set -u
id=$1 out=$2
root=$(cd "$(dirname "$0")/../.." && pwd)
work=${TEST_IMPACT_WORK:-${RUNNER_TEMP:-/tmp}/test-impact}
mkdir -p "$work/slots"
slot=
for n in $(seq 0 63); do mkdir "$work/slots/$n" 2>/dev/null && { slot=$n; break; }; done
[ -n "$slot" ] || { echo "no free slot" >&2; mkdir -p "$work/failed"; echo "no free slot" > "$work/failed/$(echo "${id#tests/}" | tr / _).log"; exit 1; }
trap 'rm -rf "$work/slots/$slot"' EXIT

# a workspace of its own (the build shared through links, tests/ and runtest copied fresh) and a
# gcov folder of its own, never reused: a run that outlives its slot can't touch the next one's files
mkdir -p "$work/ws" "$work/prof"
ws=$(mktemp -d "$work/ws/$slot.XXXXXX") || exit 1
for e in "$root"/* "$root"/.[!.]*; do
  b=$(basename "$e"); case $b in tests|runtest|.git) continue;; esac
  ln -s "$e" "$ws/$b"
done
cp "$root/runtest" "$ws/runtest"
cp -R "$root/tests" "$ws/tests"
rm -rf "$ws/tests/tmp"; mkdir -p "$ws/tests/tmp"

prof=$(mktemp -d "$work/prof/$slot.XXXXXX") || exit 1
unit=${id#tests/}; unit=${unit%.tcl}
cd "$ws" || exit 1
# Each slot owns ports [20000 + 400*slot, +400): runtest's own test server takes one of the 32 below
# --baseport, so the servers start 32 in. A port another process grabbed between runtest's probe and
# its bind fails the run before any test starts: that is retried once, on the slot's next block half.
run() {
  # shellcheck disable=SC2086  # RUNTEST_ARGS: flags as CI passes them (e.g. --tags -slow)
  GCOV_PREFIX="$prof/gcov" ./runtest --single "$unit" --clients 1 ${RUNTEST_ARGS:-} \
    --baseport $((20000 + slot * 400 + 32 + $1)) --portcount 168 --timeout 1200 > "$prof/runtest.log" 2>&1
}
run 0; rc=$?
if [ $rc -ne 0 ] && grep -q "address already in use" "$prof/runtest.log" && ! grep -q "\[ok\]" "$prof/runtest.log"; then
  echo "port clash at startup; retrying" >&2
  run 200; rc=$?
fi
tail -5 "$prof/runtest.log" >&2
if [ $rc -ne 0 ]; then  # keep a failing test's log (the workflow uploads them)
  mkdir -p "$work/failed"; cp "$prof/runtest.log" "$work/failed/$(echo "$unit" | tr / _).log"
fi

if ! lerr=$("$root/utils/test-impact/lcov_from.sh" "$prof/gcov" "$out" 2>&1); then  # coverage lost: record it as failed
  mkdir -p "$work/failed"; printf 'coverage extraction failed:\n%s\n' "$lerr" >> "$work/failed/$(echo "$unit" | tr / _).log"; [ $rc -ne 0 ] || rc=1
fi
rm -rf "$prof" "$ws"
exit $rc
