#!/usr/bin/env python3
#  Copyright 2027 Ivan Ryabov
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
"""Check that a build used no recipe of somebody else but those in the lock file, or write that file.

  check-lock.py <packaging/conan.lock> <lock file that Conan has written>...            fails if there are others
  check-lock.py --update <packaging/conan.lock> <lock file that Conan has written>...   takes all of them

Our own libraries are not in it: ci/export-deps.sh has the commit of each.
"""

import json
import sys

KINDS = ("requires", "build_requires", "python_requires", "config_requires")
OWN = ("libapsio", "libclime", "libkasofs", "libkvic", "liblogq", "libmetriq", "libsolace", "libstyxe", "libtextparse")


def recipes(path):
    """The recipes of others in a lock file, without the time when they were exported."""
    with open(path, encoding="utf-8") as file:
        lock = json.load(file)
    return {kind: {each.split("%")[0] for each in lock.get(kind, []) if each.split("/")[0] not in OWN} for kind in KINDS}


def main(arguments):
    is_update = arguments[:1] == ["--update"]
    locked, *used = arguments[is_update:]
    found = {kind: set() for kind in KINDS}
    for path in used:
        for kind, names in recipes(path).items():
            found[kind] |= names
    if is_update:
        with open(locked, "w", encoding="utf-8") as file:
            # Newer versions first, as Conan does it
            json.dump({"version": "0.5", **{kind: sorted(names, reverse=True) for kind, names in found.items()}}, file,
                      indent=4)
            file.write("\n")
        return 0

    known = recipes(locked)
    others = sorted(name for kind in KINDS for name in found[kind] - known[kind])
    for name in others:
        print(f"{name} is not in {locked}", file=sys.stderr)
    return 1 if others else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
