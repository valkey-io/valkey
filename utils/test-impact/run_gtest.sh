#!/usr/bin/env bash
# Runs the C++ unit tests of one src/unit/*.cpp file against the coverage build and writes their
# coverage as LCOV.
#   run_gtest.sh <src/unit/test_foo.cpp> <lcov out>
# The file's tests are its TEST/TEST_F/TEST_P suites, run through the one test binary with a
# --gtest_filter; each run gets its own gcov folder. Exits with the tests' status.
set -u
id=$1 out=$2
root=$(cd "$(dirname "$0")/../.." && pwd)
bin=$root/src/unit/valkey-unit-gtests
suites=$(grep -hoE '^\s*(TYPED_)?TEST(_F|_P)?\(\s*[A-Za-z0-9_]+' "$root/$id" | sed -E 's/.*\(\s*//' | sort -u)
if [ -z "$suites" ]; then printf 'TN:\n' > "$out"; exit 0; fi
# a parametrized suite runs as Prefix/Suite.Name/N: match it with or without the prefix
filter=$(for s in $suites; do printf '%s.*:*/%s.*:' "$s" "$s"; done)
work=${TEST_IMPACT_WORK:-${RUNNER_TEMP:-/tmp}/test-impact}
prof=$(mktemp -d "$work/gtest.XXXXXX" 2>/dev/null || { mkdir -p "$work"; mktemp -d "$work/gtest.XXXXXX"; })
cd "$root/src/unit" || exit 1
# each test in a process of its own, as `make test-unit` runs them (some suites keep process state)
mkdir -p "$prof/gp"
GCOV_PREFIX="$prof/gcov" python3 "$root/deps/gtest-parallel/gtest_parallel.py" "$bin" --workers 2 \
  --timeout_per_test 300 --output_dir "$prof/gp" --gtest_filter="${filter%:}" > "$prof/gtest.log" 2>&1
rc=$?
tail -5 "$prof/gtest.log" >&2
if [ $rc -ne 0 ]; then
  mkdir -p "$work/failed"; cp "$prof/gtest.log" "$work/failed/$(basename "$id").log"
fi
if ! lerr=$("$root/utils/test-impact/lcov_from.sh" "$prof/gcov" "$out" 2>&1); then  # coverage lost: record it as failed
  mkdir -p "$work/failed"; printf 'coverage extraction failed:\n%s\n' "$lerr" >> "$work/failed/$(basename "$id").log"; [ $rc -ne 0 ] || rc=1
fi
rm -rf "$prof"
exit $rc
