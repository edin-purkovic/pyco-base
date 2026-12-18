#!/usr/bin/env python3
# tests/core/compare_counts.py - two runs of the core suite set side by side by each case's checks: the cases
# only one of them ran, and the cases whose counts differ, each with both numbers. Nothing else.
#
#     python3 -I tests/core/compare_counts.py <first run's output> <second run's output>
#
# Each output is a run with --counts (pyco-base-tests or pyco-base-case): a line "<binary>: count <case> <checks>" a case,
# anywhere among the rest. A case run twice in one output is summed. Python's standard library alone.

import re
import sys

COUNT_LINE = re.compile(r"^\S+: count (\S+) (-?\d+)$")


def counts_of(path):
    """Each case's checks in the run's order: a case named twice is summed, and the order is its first line's."""
    counts = {}
    with open(path, encoding="utf-8", errors="replace") as source:
        for line in source:
            found = COUNT_LINE.match(line.rstrip("\n"))
            if found:
                counts[found.group(1)] = counts.get(found.group(1), 0) + int(found.group(2))
    if not counts:
        sys.exit(f"{path}: no count lines - was it run with --counts?")
    return counts


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: compare_counts.py <first run's output> <second run's output>")
    first_path, second_path = sys.argv[1:]
    first = counts_of(first_path)
    second = counts_of(second_path)
    only_first = [name for name in first if name not in second]
    only_second = [name for name in second if name not in first]
    differing = [name for name in first if name in second and first[name] != second[name]]
    for name in only_first:
        print(f"only in the first: {name} {first[name]}")
    for name in only_second:
        print(f"only in the second: {name} {second[name]}")
    for name in differing:
        print(f"differs: {name} {first[name]} -> {second[name]} ({second[name] - first[name]:+d})")
    print(f"{len(first)} and {len(second)} case(s); {len(only_first)} only in the first, {len(only_second)} only in the second, {len(differing)} differing; "
          f"{sum(first.values())} and {sum(second.values())} check(s) counted")


if __name__ == "__main__":
    main()
