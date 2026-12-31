#!/usr/bin/env bash
# Runs the part of a CI test step that test-impact analysis selected for a pull request.
#   run_selected.sh tcl  [runtest args...]   # in place of ./runtest [args]
#   run_selected.sh unit                     # in place of make test-unit
# TIA_RUN_ALL=false and TIA_TESTS (the selected test ids, one per line: tests/unit/foo.tcl,
# src/unit/test_foo.cpp) narrow the run; anything else -- not a pull request, the analysis switched
# off or failed, a change it can't bound -- runs the whole suite, exactly as before.
# TIA_RUNTEST: the runtest to use (./runtest by default).
set -u
kind=$1; shift
if [ "${TIA_RUN_ALL:-true}" != false ]; then
  case $kind in
    tcl) exec "${TIA_RUNTEST:-./runtest}" "$@" ;;
    unit) exec make test-unit ;;
  esac
fi
# one id per line: a test file's name may hold a space
ids=(); while IFS= read -r id; do [ -n "$id" ] && ids+=("$id"); done <<< "${TIA_TESTS:-}"
case $kind in
  tcl)
    files=(); for id in ${ids[@]+"${ids[@]}"}; do case $id in tests/*.tcl) files+=("$id") ;; esac; done
    echo "test impact: ${#files[@]} of $(ls tests/unit/*.tcl tests/unit/type/*.tcl tests/unit/cluster/*.tcl tests/integration/*.tcl | wc -l) test files selected"
    # the `always` tests are in every selection: none at all means the handoff broke
    [ ${#files[@]} -eq 0 ] && exec "${TIA_RUNTEST:-./runtest}" "$@"
    single=(); for f in "${files[@]}"; do f=${f#tests/}; single+=(--single "${f%.tcl}"); done
    exec "${TIA_RUNTEST:-./runtest}" "$@" "${single[@]}"
    ;;
  unit)
    files=(); for id in ${ids[@]+"${ids[@]}"}; do case $id in src/unit/*) files+=("$id") ;; esac; done
    echo "test impact: ${#files[@]} of $(ls src/unit/test_*.cpp src/unit/example_tests.cpp | wc -l) unit test files selected"
    [ ${#files[@]} -eq 0 ] && exit 0   # no unit test runs the changed code
    # their TEST* suites, each test in a process of its own as `make test-unit` runs them; a file
    # that can't be read or names no suite runs them all
    suites=()
    for f in "${files[@]}"; do
      s=$(grep -hoE '^\s*(TYPED_)?TEST(_F|_P)?\(\s*[A-Za-z0-9_]+' "$f" | sed -E 's/.*\(\s*//') || exec make test-unit
      [ -n "$s" ] || exec make test-unit
      while read -r x; do suites+=("$x"); done <<< "$s"
    done
    filter=$(printf '%s\n' "${suites[@]}" | sort -u | while read -r s; do printf '%s.*:*/%s.*:' "$s" "$s"; done)
    cd src/unit && exec python3 ../../deps/gtest-parallel/gtest_parallel.py ./valkey-unit-gtests \
      --timeout_per_test 300 --gtest_filter="${filter%:}"
    ;;
esac
echo "run_selected.sh: unknown kind $kind" >&2; exit 2
