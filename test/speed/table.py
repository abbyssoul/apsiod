#!/usr/bin/env python3
#  Copyright 2026 Ivan Ryabov
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Show the results of real.sh as tables: the median of the rounds, and the range.

  table.py <results>...
"""

import collections
import re
import statistics
import sys

LINE = re.compile(r"RESULT (\S+) \d+ (\S+) (\S+) ([\d.]+) (\S+)(?: busy ([\d.]+))?(?: server ([\d.]+))?$")


def show(values, digits):
    text = f"{statistics.median(values):.{digits}f}"
    if len(values) > 1:
        text += f" ({min(values):.{digits}f}-{max(values):.{digits}f})"
    return text


def main():
    results = collections.defaultdict(lambda: collections.defaultdict(list))
    systems, tests = {}, {}  # Used as sets that keep the order
    for name in sys.argv[1:]:
        with open(name, encoding="utf-8") as file:
            for line in file:
                if line.startswith(("FAILED", "#")):
                    print(line.strip())
                match = LINE.match(line.strip())
                if not match:
                    continue
                memory, system, test, number, unit, *busy = match.groups()
                systems.setdefault(memory, {})[system] = True
                tests[test, unit] = True
                results["time", memory][system, test].append(float(number))
                for title, value in zip(("processors of the client", "processors of the server"), busy):
                    if value:
                        results[title, memory][system, test].append(float(value))

    for (title, memory), values in results.items():
        shown = [system for system in systems[memory] if any(key[0] == system for key in values)]
        print(f"\n{title}, {memory}\n\n| | {' | '.join(shown)} |\n| --- |{' --- |' * len(shown)}")
        for test, unit in tests:
            row = [show(values[system, test], 0 if title == "time" else 2) if (system, test) in values else ""
                   for system in shown]
            if any(row):
                print(f"| {test}{', ' + unit if title == 'time' else ''} | {' | '.join(row)} |")


if __name__ == "__main__":
    main()
