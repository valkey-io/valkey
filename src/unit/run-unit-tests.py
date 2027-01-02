#!/usr/bin/env python3
# Copyright (c) Valkey Contributors
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

"""Run gtests, isolating tests that can allocate large amounts of memory."""

import argparse
import re
import signal
import subprocess
import sys
from pathlib import Path


# These tests can allocate several GiB with --large-memory. Keep them isolated
# from all other tests, including ordinary tests, to limit peak memory usage.
SOLO_TESTS = (
    "SdsTest.TestTypesAndAllocSize",
    "SdsTest.TestSdsnsplitargsLargerThanUINT32MAX",
    "QuicklistTest.quicklistCompressAndDecompressQuicklistListpackNode",
    "QuicklistTest.quicklistCompressAndDecomressQuicklistPlainNodeLargeThanUINT32MAX",
    "RaxTest.DISABLED_raxHugeKey",
    "RaxTest.DISABLED_raxRecompressHugeKey",
)


def matches(name, patterns):
    # GoogleTest filters support only '*' and '?' as wildcards.
    return any(re.fullmatch(re.escape(pattern).replace(r"\*", ".*").replace(r"\?", "."), name)
               for pattern in patterns.split(":"))


def split_filter(test_filter):
    """Partition the selected tests without widening the caller's filter."""
    include, _, exclude = test_filter.partition("-")
    include = include or "*"
    solo = [name for name in SOLO_TESTS
            if matches(name, include) and not matches(name, exclude)]
    regular = include + "-" + ":".join(filter(None, (exclude, *solo)))
    return regular, ":".join(solo)


def validate_solo_tests(binary, test_args):
    """Fail before executing tests if the isolation list is out of date."""
    command = [binary, *test_args, "--gtest_list_tests", "--gtest_filter=*",
               "--gtest_also_run_disabled_tests"]
    try:
        output = subprocess.check_output(command, text=True)
    except (OSError, subprocess.CalledProcessError) as error:
        print(f"Could not list unit tests: {error}", file=sys.stderr)
        return False

    names = set()
    suite = ""
    for line in output.splitlines():
        name = line.split("#", 1)[0].strip()
        if not name:
            continue
        if not line[0].isspace():
            suite = name if name.endswith(".") else ""
        elif suite:
            names.add(suite + name)

    missing = sorted(set(SOLO_TESTS) - names)
    if missing:
        print("Update SOLO_TESTS in run-unit-tests.py; missing tests: "
              + ", ".join(missing), file=sys.stderr)
        return False
    return True


def main():
    # Keep arguments after -- for the test binary, not gtest-parallel.
    args = sys.argv[1:]
    separator = args.index("--") if "--" in args else len(args)
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--gtest_filter", default="*")
    parser.add_argument("--timeout_per_test", type=int, default=300)
    options = parser.parse_args(args[:separator])
    test_args = args[separator + 1:]

    runner = Path(__file__).resolve().parents[2] / "deps/gtest-parallel/gtest_parallel.py"
    command = [sys.executable, str(runner), options.binary,
               "--timeout_per_test", str(options.timeout_per_test)]

    def run(test_filter, workers=()):
        return subprocess.call(command + list(workers) + ["--gtest_filter=" + test_filter, "--"] + test_args)

    if not validate_solo_tests(options.binary, test_args):
        return 1

    if "--large-memory" not in test_args:
        return run(options.gtest_filter)

    regular, solo = split_filter(options.gtest_filter)
    if not solo:
        return run(options.gtest_filter)

    # Wait for the parallel group to finish before starting the solo group.
    result = run(regular)
    # gtest-parallel returns -SIGINT for an interrupted run, encoded as
    # 254 by the OS. Other nonzero statuses can be individual test failures.
    if result < 0 or result == 256 - signal.SIGINT:
        return result
    solo_result = run(solo, ("--workers", "1"))
    return result or solo_result


if __name__ == "__main__":
    sys.exit(main())
