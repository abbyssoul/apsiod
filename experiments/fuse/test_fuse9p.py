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
import re
import socket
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


def received(port):
    """Bytes that the client has got from the server at this port."""
    sockets = subprocess.run(["ss", "-Htin", f"dport = :{port}"], check=True, capture_output=True, text=True).stdout
    return sum(int(count) for count in re.findall(r"bytes_received:(\d+)", sockets))


class SlowAnswers:
    """Passes one connection on to a port of this computer. It can hold the messages of the server back."""

    def __init__(self, port):
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.server = socket.create_connection(("127.0.0.1", port))
        self.passes = threading.Semaphore(0)  # Messages that may go on while 'holds' is set
        self.holds = threading.Event()
        self.client = None
        self.threads = [threading.Thread(target=target, daemon=True) for target in (self.requests, self.answers)]
        self.threads[0].start()

    def requests(self):
        self.client = self.listener.accept()[0]
        self.threads[1].start()
        while data := self.client.recv(1 << 20):
            self.server.sendall(data)
        self.server.shutdown(socket.SHUT_WR)

    def answers(self):
        """One TLS record at a time. The server sends each short answer in one of its own."""
        with self.server.makefile("rb") as stream:
            while len(head := stream.read(5)) == 5:
                body = stream.read(int.from_bytes(head[3:], "big"))
                if self.holds.is_set():
                    self.passes.acquire()
                self.client.sendall(head + body)

    def close(self):
        self.holds.clear()
        self.passes.release(1000)
        for each in (self.server, self.client):
            try:
                each.shutdown(socket.SHUT_RDWR)  # Wakes the threads
            except OSError:
                pass  # The other end was faster
        for thread in self.threads:
            thread.join(20)
        for each in (self.listener, self.server, self.client):
            each.close()


class Fuse9pTest(test_apsiod.DaemonTestCase):

    def setUp(self):
        super().setUp()
        self.start(self.tls_settings())
        self.mount_from(self.port)

    def mount_from(self, port, name="mount"):
        self.mount = self.path(name)
        os.mkdir(self.mount)
        files = test_apsiod.CERTIFICATES
        subprocess.run([FUSE9P, f"--cert={files['user.crt']}", f"--key={files['user.key']}",
                        f"--ca={files['servers.crt']}", f"--port={port}", *OPTIONS, "127.0.0.1:/home",
                        self.mount], check=True, timeout=20)
        self.addCleanup(subprocess.run, ["fusermount3", "-uz", self.mount], check=True)

    @unittest.skipIf("--no-write-behind" in OPTIONS, "every write waits")
    def test_writes_keep_flowing(self):
        """A program that writes a lot goes on with every answer. If it waited for the last one, the network would have
        nothing to do meanwhile."""
        slow = SlowAnswers(self.port)
        self.addCleanup(slow.close)
        self.mount_from(slow.port, "slow")
        # In a process of its own, as nothing can stop a thread that waits for a mount, and this one serves the mount
        writer = subprocess.Popen([sys.executable, "-c", """if True:
            import sys
            with open(sys.argv[1], "wb", buffering=0) as file:
                input()
                for index in range(20):
                    file.write(bytes([index]) * (1020 << 10))  # What the client sends at once
                    print("written", flush=True)
            """, self.here("large")], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        for cleanup in (writer.stdout.close, writer.stdin.close, writer.wait, writer.kill):  # The last one first
            self.addCleanup(cleanup)
        done = []
        counter = threading.Thread(target=lambda: done.extend(writer.stdout), daemon=True)

        def wait_until_stuck():
            count = -1
            while count != len(done):
                count = len(done)
                time.sleep(0.3)
            return count

        time.sleep(0.5)  # Now the answers to opening the file are here
        slow.holds.set()
        counter.start()
        writer.stdin.write(b"\n")
        writer.stdin.flush()
        counts = [wait_until_stuck()]
        for _ in range(4):
            slow.passes.release()
            counts.append(wait_until_stuck())
        slow.holds.clear()
        slow.passes.release(1000)
        self.assertEqual(0, writer.wait(20))
        counter.join(20)

        self.assertLess(0, counts[0])
        self.assertLess(counts[0], 16, "there has to be a limit")
        self.assertEqual([counts[0] + index for index in range(5)], counts)
        self.assertEqual(b"".join(bytes([index]) * (1020 << 10) for index in range(20)), get(self.there("large")))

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

    def test_large_requests(self):
        """Linux 7.3 asks for almost 1 MiB at once, which is more than the client reads ahead in one request. Older
        kernels do that only for programs that read directly."""
        data = os.urandom(9_000_001)
        put(self.there("large"), data)
        for size in (1008 << 10, 1 << 20, 700 << 10):
            found = []
            file = os.open(self.here("large"), os.O_RDONLY | os.O_DIRECT)
            try:
                before = received(self.port)
                while part := os.pread(file, size, sum(map(len, found))):
                    found.append(part)
                sent = received(self.port) - before
            finally:
                os.close(file)
            self.assertEqual(data, b"".join(found))
            if "--window=0" not in OPTIONS:
                self.assertLess(sent, 1.1 * len(data), "it asked for the same more than once")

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
