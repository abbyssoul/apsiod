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
"""Use a mount of fuse9p, and compare with the files of the server. Not as root: FUSE lets every user mount.

  APSIOD=.../bin/apsiod FUSE9P=./fuse9p [OPTIONS="--no-batch --window=0"] python3 test_fuse9p.py
"""

import os
import random
import subprocess
import sys
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../../test/integration"))

# pylint: disable=wrong-import-position,unused-import
import test_apsiod
from test_apsiod import setUpModule, tearDownModule  # noqa: F401,E402

FUSE9P = os.environ.get("FUSE9P", os.path.join(HERE, "fuse9p"))
OPTIONS = os.environ.get("OPTIONS", "").split()
REMEMBERED = 3.3  # Seconds after which the client asks for names and attributes again


def put(path, data):
    with open(path, "wb") as file:
        file.write(data)


def get(path):
    with open(path, "rb") as file:
        return file.read()


class Fuse9pTest(test_apsiod.DaemonTestCase):

    def setUp(self):
        super().setUp()
        self.start(self.tls_settings())
        self.mount = self.path("mount")
        os.mkdir(self.mount)
        files = test_apsiod.CERTIFICATES
        subprocess.run([FUSE9P, f"--cert={files['user.crt']}", f"--key={files['user.key']}",
                        f"--ca={files['servers.crt']}", f"--port={self.port}", *OPTIONS, "127.0.0.1:/home",
                        self.mount], check=True, timeout=20)
        self.addCleanup(subprocess.run, ["fusermount3", "-uz", self.mount], check=True)

    def here(self, name):
        return os.path.join(self.mount, name)

    def there(self, name):
        return os.path.join(self.home, name)

    def test_large_files(self):
        data = os.urandom(9_000_001)
        with open(self.here("large"), "wb") as file:
            file.write(data)
            file.flush()
            os.fsync(file.fileno())
            self.assertEqual(len(data), os.stat(self.here("large")).st_size)
        self.assertEqual(data, get(self.there("large")))

        data = os.urandom(9_000_001)
        put(self.there("large"), data)
        self.assertEqual(data, get(self.here("large")), "opening has to notice changes")
        numbers = random.Random(1)
        with open(self.here("large"), "rb", buffering=0) as file:
            for _ in range(300):
                offset, size = numbers.randrange(len(data)), numbers.randrange(300_000)
                self.assertEqual(data[offset:offset + size], os.pread(file.fileno(), size, offset))

    def test_many_small_files(self):
        os.mkdir(self.here("d"))
        contents = {f"f{index}": str(index).encode() * 50 for index in range(400)}
        for name, content in contents.items():
            put(self.here(f"d/{name}"), content)
        self.assertEqual(set(contents), set(os.listdir(self.here("d"))))
        self.assertEqual({name: len(content) for name, content in contents.items()},
                         {entry.name: entry.stat().st_size for entry in os.scandir(self.here("d"))})
        for name, content in contents.items():
            self.assertEqual(content, get(self.here(f"d/{name}")))
            self.assertEqual(content, get(self.there(f"d/{name}")))

    def test_changes(self):
        put(self.here("f"), b"1" * 50)
        with open(self.here("f"), "r+b") as file:
            file.seek(10)
            file.write(b"abc")
            file.flush()
            file.seek(0)
            self.assertEqual(b"1" * 10 + b"abc" + b"1" * 37, file.read())
        os.truncate(self.here("f"), 5)
        os.chmod(self.here("f"), 0o600)
        with open(self.here("f"), "ab") as file:
            file.write(b"Z")
        self.assertEqual(b"11111Z", get(self.there("f")))
        self.assertEqual(0o600, os.stat(self.there("f")).st_mode & 0o777)
        with self.assertRaises(FileExistsError):
            os.mkdir(self.here("f"))

    def test_times_set_before_close(self):
        """What tar does: a write that the server finishes late must not change the time again."""
        content = os.urandom(3_000_000)
        for index in range(60):
            name = f"f{index}"
            with open(self.here(name), "wb", buffering=0) as file:
                file.write(content)
                os.utime(file.fileno(), (1000 + index, 2000 + index))
            self.assertEqual(2000 + index, os.stat(self.there(name)).st_mtime)
            self.assertEqual(2000 + index, os.stat(self.here(name)).st_mtime)
        self.assertEqual(content, get(self.there("f0")))

    def test_names(self):
        os.mkdir(self.here("d"))
        self.assertFalse(os.path.exists(self.here("d/x")))
        put(self.here("d/x"), b"1")
        os.rename(self.here("d/x"), self.here("d/y"))
        self.assertEqual((False, True), (os.path.exists(self.here("d/x")), os.path.exists(self.here("d/y"))))
        with self.assertRaises(OSError):
            os.rmdir(self.here("d"))
        os.unlink(self.here("d/y"))
        os.mkdir(self.here("d/y"))
        os.rmdir(self.here("d/y"))
        put(self.here("d/y"), b"2")
        self.assertEqual(b"2", get(self.there("d/y")))

        self.assertFalse(os.path.exists(self.here("d/late")))
        put(self.there("d/late"), b"by somebody else")
        time.sleep(REMEMBERED)
        self.assertEqual(b"by somebody else", get(self.here("d/late")))

    def test_files_changed_by_others(self):
        for size in (1, 200_000):  # Less and more than is read while a file is looked up
            for value in (1, 2):
                for index in range(40):
                    put(self.there(f"f{index}"), bytes([index + value]) * (size + index + value))
                if value == 1:
                    time.sleep(REMEMBERED)
                for index in range(40):
                    self.assertEqual(bytes([index + value]) * (size + index + value), get(self.here(f"f{index}")))

    def test_programs_at_the_same_time(self):
        failures = []

        def work(index):
            try:
                for _ in range(3):
                    data = os.urandom(5_000_000)
                    put(self.here(f"t{index}"), data)
                    if get(self.here(f"t{index}")) != data or get(self.there(f"t{index}")) != data:
                        failures.append(index)
                    os.unlink(self.here(f"t{index}"))
            except OSError as error:
                failures.append(error)

        threads = [threading.Thread(target=work, args=(index,), daemon=True) for index in range(12)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(40)
            self.assertFalse(thread.is_alive())
        self.assertEqual([], failures)


if __name__ == "__main__":
    unittest.main()
