#!/usr/bin/env python3
# Copyright (c) Valkey Contributors
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

"""Run gtests, isolating tests that can allocate large amounts of memory."""

import argparse
import re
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

    if "--large-memory" not in test_args:
        return run(options.gtest_filter)

    regular, solo = split_filter(options.gtest_filter)
    if not solo:
        return run(options.gtest_filter)

    # Wait for the parallel group to finish before starting the solo group.
    result = run(regular)
    if result < 0 or result >= 128:
        return result
    solo_result = run(solo, ("--workers", "1"))
    return result or solo_result


if __name__ == "__main__":
    sys.exit(main())
