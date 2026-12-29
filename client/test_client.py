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
"""Use a mount of mount.9pfuse, and compare with the files of the server. Not as root: FUSE lets every user mount.

  APSIOD=.../bin/apsiod FUSE9P=.../bin/mount.9pfuse [OPTIONS="--no-batch --window=0"] python3 test_client.py
"""

import errno
import os
import random
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../test/integration"))

# pylint: disable=wrong-import-position,unused-import
import test_apsiod
from test_apsiod import setUpModule, tearDownModule  # noqa: F401,E402

FUSE9P = os.environ.get("FUSE9P", os.path.join(HERE, "../build/Release/bin/mount.9pfuse"))
OPTIONS = os.environ.get("OPTIONS", "").split()
HAS_NEWS = not {"--no-news", "--no-ordered"} & set(OPTIONS)
# Seconds after which the client asks for names and attributes again, or has learned of a change
REMEMBERED = 1.3 if HAS_NEWS else 3.3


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

    def mount_from(self, port, name="mount", options=()):
        self.mount = self.path(name)
        os.mkdir(self.mount)
        files = test_apsiod.CERTIFICATES
        subprocess.run([FUSE9P, f"--cert={files['user.crt']}", f"--key={files['user.key']}",
                        f"--ca={files['servers.crt']}", f"--port={port}", *OPTIONS, *options, "127.0.0.1:/home",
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
                print("open", flush=True)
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
            deadline = time.monotonic() + 10
            while not done and time.monotonic() < deadline:  # On a busy computer it takes long to begin
                time.sleep(0.01)
            count = -1
            while count != len(done):
                count = len(done)
                time.sleep(0.3)
            return count

        self.assertEqual(b"open\n", writer.stdout.readline())
        time.sleep(0.5)  # Now all answers to that are here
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

    def test_overwriting_empties(self):
        put(self.here("f"), b"a long content")
        put(self.here("f"), b"short")
        self.assertEqual(b"short", get(self.there("f")))
        put(self.there("f"), b"longer, by somebody else")
        put(self.here("f"), b"short")
        self.assertEqual((b"short", b"short"), (get(self.there("f")), get(self.here("f"))))
        with open(self.here("f"), "w", encoding="ascii"):
            pass
        self.assertEqual((0, 0), (os.stat(self.there("f")).st_size, os.stat(self.here("f")).st_size))

    def test_last_write_wins(self):
        """The server works on several writes at once, and promises no order for those of the same place."""
        with open(self.here("f"), "wb", buffering=0) as file:
            for size in (1, 5000, 200_000):
                for turn in range(150):
                    for index in range(10):
                        os.pwrite(file.fileno(), bytes([index + turn % 20 * 10]) * (size + index % 3), index % 2)
                    os.fsync(file.fileno())
                    self.assertEqual(bytes([9 + turn % 20 * 10]) * size, get(self.there("f"))[1:size + 1], (size, turn))

    def test_symbolic_links(self):
        os.mkdir(self.here("d"))
        put(self.here("d/file"), b"1")
        os.symlink("d/file", self.here("link"))
        os.symlink("d", self.here("directory"))
        os.symlink("none/" + "x" * 3000, self.here("dangling"))
        for where in (self.here, self.there):
            self.assertEqual("d/file", os.readlink(where("link")))
            self.assertEqual("none/" + "x" * 3000, os.readlink(where("dangling")))
        self.assertEqual(b"1", get(self.here("link")))
        self.assertEqual(["file"], os.listdir(self.here("directory")))
        self.assertTrue(stat.S_ISLNK(os.lstat(self.here("link")).st_mode))
        self.assertFalse(os.path.exists(self.here("dangling")))
        with self.assertRaises(FileExistsError):
            os.symlink("other", self.here("link"))

        put(self.here("link"), b"through it")
        self.assertEqual(b"through it", get(self.there("d/file")))
        os.rename(self.here("link"), self.here("d/link"))
        self.assertFalse(os.path.exists(self.here("d/link")), "it means d/d/file now")
        os.unlink(self.here("directory"))
        self.assertTrue(os.path.isdir(self.here("d")))

        os.unlink(self.there("d/link"))  # By somebody else
        os.symlink("file", self.there("d/link"))
        time.sleep(REMEMBERED)
        self.assertEqual("file", os.readlink(self.here("d/link")))
        self.assertEqual({"file": False, "link": True},
                         {entry.name: entry.is_symlink() for entry in os.scandir(self.here("d"))})
        copied = self.path("copied")
        shutil.copytree(self.mount, copied, symlinks=True)
        self.assertEqual("file", os.readlink(os.path.join(copied, "d/link")))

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


def count_requests(port):
    """Messages that a client has sent over its only connection to this port. Each batch is one."""
    sockets = subprocess.run(["ss", "-Htin", f"dport = :{port}"], check=True, capture_output=True, text=True).stdout
    return sum(int(count) for count in re.findall(r"data_segs_out:(\d+)", sockets))


def in_other_process(script, *arguments):
    """Changes of this process would be the server's own, if it was the server. It is not, but be sure."""
    subprocess.run(["sh", "-c", script, "sh", *arguments], check=True)


@unittest.skipUnless(HAS_NEWS, "the client does not ask for news")
class NewsTest(Fuse9pTest):
    """The client remembers for a minute, as the server tells it what others change."""

    # The tests of the other class do not have to run twice
    for _name in [name for name in dir(Fuse9pTest) if name.startswith("test_")]:
        locals()[_name] = None
    del _name

    def tree(self, count=30):
        os.mkdir(self.there("d"))
        for index in range(count):
            put(self.there(f"d/f{index}"), b"1" * 100)

    def look(self, count=30):
        """Everything that is remembered: a listing, attributes, and names that do not exist."""
        os.listdir(self.here("d"))
        for index in range(count):
            self.assertEqual(100, os.stat(self.here(f"d/f{index}")).st_size)
            self.assertFalse(os.path.exists(self.here(f"d/no{index}")))

    def test_is_remembered(self):
        self.tree()
        self.look()
        time.sleep(4)  # More than anything is remembered without news
        before = count_requests(self.port)
        self.look()
        self.assertLessEqual(count_requests(self.port) - before, 2)  # A sign of the server can be among them

    def test_reading_again_takes_one_request(self):
        self.tree()
        for _ in range(2):
            for index in range(30):
                get(self.here(f"d/f{index}"))
            time.sleep(1.5)
        before = count_requests(self.port)
        for index in range(30):
            get(self.here(f"d/f{index}"))
        # Opening asks the server. Closing sends a message without waiting
        self.assertLessEqual(count_requests(self.port) - before, 2 * 30 + 2)

    def test_changes_by_others_are_seen(self):
        self.tree()
        other_mount = self.mount
        self.mount_from(self.port, "second")
        for changer in (self.home, other_mount):  # A program on the server, and another client
            self.look()
            in_other_process("""cd "$1/d" && echo more >> f1 && chmod 600 f2 && rm f3 && touch no4 && mv f5 no5 &&
                echo new > tmp && mv tmp f6 && mkdir no7 && touch no7/x""", changer)
            time.sleep(REMEMBERED)
            self.assertEqual(105, os.stat(self.here("d/f1")).st_size)
            self.assertEqual(b"1" * 100 + b"more\n", get(self.here("d/f1")))
            self.assertEqual(0o600, os.stat(self.here("d/f2")).st_mode & 0o777)
            self.assertFalse(os.path.exists(self.here("d/f3")))
            self.assertTrue(os.path.exists(self.here("d/no4")))
            self.assertFalse(os.path.exists(self.here("d/f5")))
            self.assertEqual(100, os.stat(self.here("d/no5")).st_size)
            self.assertEqual(b"new\n", get(self.here("d/f6")))
            self.assertEqual(["x"], os.listdir(self.here("d/no7")))
            self.assertEqual(sorted(os.listdir(self.there("d"))), sorted(os.listdir(self.here("d"))))
            in_other_process("""cd "$1" && rm -r d && mkdir d && cd d && for i in $(seq 0 29); do
                printf %0100d 0 | tr 0 1 > f$i; done""", self.home)
            time.sleep(REMEMBERED)

    def test_replaced_file_is_opened_at_once(self):
        """The kernel may still know the old names. Opening them must not fail."""
        self.tree()
        self.look()
        for index in range(30):
            in_other_process('cd "$1/d" && echo new > tmp && mv tmp "$2" && echo other > "$3"',
                             self.home, f"f{index}", f"no{index}")
            self.assertEqual(b"new\n", get(self.here(f"d/f{index}")))
            with open(self.here(f"d/no{index}"), "ab") as file:  # Creates it, if nobody else has
                file.write(b"more")
            self.assertEqual(b"other\nmore", get(self.there(f"d/no{index}")))

    def test_own_changes(self):
        """They are not told, so the client has to know what they change."""
        self.tree()
        self.look()
        put(self.here("d/f1"), b"22")
        os.chmod(self.here("d/f2"), 0o600)
        os.unlink(self.here("d/f3"))
        os.rename(self.here("d/f4"), self.here("d/no4"))
        os.rename(self.here("d/f5"), self.here("d/f6"))
        os.mkdir(self.here("d/no7"))
        put(self.here("d/no8"), b"333")
        links = os.stat(self.here("d")).st_nlink
        time.sleep(1.2)  # So that the kernel asks this program
        self.assertEqual(sorted(os.listdir(self.there("d"))), sorted(os.listdir(self.here("d"))))
        for name in [f"f{index}" for index in range(8)] + [f"no{index}" for index in range(9)]:
            here, there = (os.path.exists(where(f"d/{name}")) for where in (self.here, self.there))
            self.assertEqual(there, here, name)
            if there:
                ours, theirs = (os.stat(where(f"d/{name}")) for where in (self.here, self.there))
                self.assertEqual((theirs.st_size, theirs.st_mode, theirs.st_mtime_ns, theirs.st_ino & 0xFFFFFFFF),
                                 (ours.st_size, ours.st_mode, ours.st_mtime_ns, ours.st_ino & 0xFFFFFFFF), name)
        self.assertEqual(os.stat(self.there("d")).st_nlink, links)

    def test_own_changes_of_hard_links(self):
        put(self.there("one"), b"1")
        os.link(self.there("one"), self.there("two"))
        self.assertEqual(2, os.stat(self.here("one")).st_nlink)
        self.assertEqual(2, os.stat(self.here("two")).st_nlink)
        os.unlink(self.here("one"))
        time.sleep(1.2)
        self.assertEqual(1, os.stat(self.here("two")).st_nlink)

    def test_silent_network(self):
        """If the server can not be heard, nothing that may be old is shown for longer than promised."""
        slow = SlowAnswers(self.port)
        self.addCleanup(slow.close)
        self.mount_from(slow.port, "slow", ["--silence=3"])
        self.tree()
        time.sleep(REMEMBERED)  # The news of these files would have it forget them
        self.look()
        self.look()
        time.sleep(0.2)
        slow.holds.set()
        in_other_process('echo more >> "$1/d/f1"', self.home)
        time.sleep(4.5)
        # Not the program 'stat': the one of uutils looks at the root of every mount first, and so always waits
        asking = subprocess.Popen([sys.executable, "-c", "import os, sys; print(os.stat(sys.argv[1]).st_size)",
                                   self.here("d/f1")], stdout=subprocess.PIPE, text=True)
        self.addCleanup(asking.stdout.close)
        time.sleep(1)
        self.assertIsNone(asking.poll(), "it has to wait for the server")
        slow.holds.clear()
        slow.passes.release(1000)
        self.assertEqual("105\n", asking.communicate(timeout=20)[0])

    def test_random_changes(self):
        """Two mounts and a program on the server change the same tree. Each mount has to show what the server has."""
        seed = int(os.environ.get("SEED", random.randrange(1 << 30)))
        numbers = random.Random(seed)
        mounts = [self.mount]
        self.mount_from(self.port, "second")
        mounts.append(self.mount)
        names = [f"{directory}{name}" for directory in ("", "a/", "b/") for name in ("p", "q", "r")]
        for name in ("a", "b"):
            os.mkdir(self.there(name))

        def change(place):
            name, other = numbers.choice(names), numbers.choice(names)
            data = "x" * numbers.randrange(5000)
            action = numbers.randrange(6)
            path, to = os.path.join(place, name), os.path.join(place, other)
            try:
                if action == 0:
                    put(path, data.encode())
                elif action == 1:
                    with open(path, "ab") as file:
                        file.write(data.encode())
                elif action == 2:
                    os.unlink(path)
                elif action == 3:
                    os.rename(path, to)
                elif action == 4:
                    os.chmod(path, numbers.choice((0o600, 0o644, 0o640)))
                else:
                    os.truncate(path, numbers.randrange(3000))
            except FileNotFoundError:
                pass

        def state(place):
            found = {}
            for name in names:
                path = os.path.join(place, name)
                try:
                    stats = os.stat(path)
                    found[name] = (stats.st_size, stats.st_mode, stats.st_mtime_ns, get(path))
                except FileNotFoundError:
                    found[name] = None
            for directory in ("", "a", "b"):
                found[directory + "/"] = sorted(set(os.listdir(os.path.join(place, directory))) - {"a", "b"})
            return found

        def look(place, done):
            while not done.is_set():
                try:
                    state(place)
                except OSError:  # Replaced again and again while it was opened
                    pass

        end = time.monotonic() + float(os.environ.get("RANDOM_SECONDS", "20"))
        while time.monotonic() < end:
            for place in mounts:
                state(place)  # So that there is something to remember
            done = threading.Event()
            # In half of the rounds the mounts are read during the changes, so that answers and news cross
            threads = [threading.Thread(target=look, args=(place, done), daemon=True)
                       for place in (mounts if numbers.randrange(2) else [])]
            for thread in threads:
                thread.start()
            for _ in range(numbers.randrange(1, 6)):
                change(numbers.choice([self.home, *mounts]))
            done.set()
            for thread in threads:
                thread.join(20)
                self.assertFalse(thread.is_alive())
            time.sleep(1.1)
            expected = state(self.home)
            for place in mounts:
                self.assertEqual(expected, state(place), f"SEED={seed}")


class Relay:
    """Passes connections on to a port of this computer. It can lose the answers of the server, and cut the connection:
    then the server has done what the client does not know about."""

    def __init__(self, port):
        self.to = port
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.loses = threading.Event()
        self.passes = 0  # Answers that still arrive while 'loses' is set
        self.refuses = threading.Event()
        self.pairs = []
        self.count = 0
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                client = self.listener.accept()[0]
            except OSError:
                return
            if self.refuses.is_set():
                client.close()
                continue
            try:
                server = socket.create_connection(("127.0.0.1", self.to))
            except OSError:
                client.close()
                continue
            self.count += 1
            self.loses.clear()
            self.pairs.append((client, server))
            threading.Thread(target=self.serve, args=(client, server), daemon=True).start()

    def serve(self, client, server):
        with client, server:
            answers = threading.Thread(target=self.pass_on, args=(server, client, True), daemon=True)
            answers.start()
            self.pass_on(client, server, False)
            answers.join()

    def pass_on(self, source, target, is_answer):
        try:
            while data := source.recv(1 << 18):
                if is_answer and self.loses.is_set():
                    if self.passes == 0:
                        continue
                    self.passes -= 1
                target.sendall(data)
        except OSError:
            pass
        self.end(source, target)

    @staticmethod
    def end(*sockets):
        for each in sockets:
            try:
                each.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass  # The other thread was faster

    def cut(self):
        for pair in self.pairs:
            self.end(*pair)
        self.pairs = []

    def close(self):
        self.end(self.listener)
        self.listener.close()
        self.cut()


@unittest.skipIf(any(option.startswith("--reconnect") for option in OPTIONS), "it needs the default")
class ConnectionTest(test_apsiod.DaemonTestCase):
    """The connection ends, and the client makes a new one."""

    mount_from = Fuse9pTest.mount_from
    here = Fuse9pTest.here
    there = Fuse9pTest.there

    def setUp(self):
        super().setUp()
        self.starts = 0
        self.daemon = self.start(self.tls_settings())

    def restart(self):
        self.starts += 1
        settings = self.tls_settings()
        settings["listen"] = f"tls:127.0.0.1:{self.port}"
        self.daemon = self.start(settings, name=f"again{self.starts}.conf")

    def relay(self, *options):
        relay = Relay(self.port)
        self.addCleanup(relay.close)
        self.mount_from(relay.port, options=options)
        return relay

    def program(self, script, *arguments):
        """A program that uses the mount, as this one could not be ended if the mount hangs."""
        program = subprocess.Popen([sys.executable, "-c", "import os, sys, time\n" + script, *arguments],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.PIPE, text=True)
        for cleanup in (program.stdout.close, program.stdin.close, program.wait, program.kill):
            self.addCleanup(cleanup)
        return program

    def test_server_starts_again(self):
        self.mount_from(self.port)
        os.makedirs(self.here("a/b/c"))
        put(self.here("a/b/c/file"), b"old" * 1000)
        put(self.here("a/b/large"), os.urandom(3_000_000))
        with open(self.here("a/b/c/file"), "r+b", buffering=0) as file, open(self.here("a/b/large"), "rb") as large:
            begin = large.read(1000)
            self.kill(self.daemon)
            reader = self.program("print(open(sys.argv[1]).read(3), os.listdir(sys.argv[2]))",
                                  self.here("a/b/c/file"), self.here("a/b"))
            time.sleep(1)
            self.assertIsNone(reader.poll(), "it has to wait")
            self.restart()
            self.assertEqual("old ['c', 'large']\n", reader.communicate(timeout=20)[0].replace("['large', 'c']",
                                                                                               "['c', 'large']"))
            file.seek(3)
            file.write(b"new")
            file.seek(0)
            self.assertEqual(b"oldnewold", file.read(9))
            self.assertEqual(get(self.there("a/b/large")), begin + large.read())
        self.assertEqual(b"oldnewold", get(self.there("a/b/c/file"))[:9])
        os.rename(self.here("a/b/c"), self.here("a/d"))
        self.assertEqual(3000, os.stat(self.here("a/d/file")).st_size)

    def test_renamed_files_are_found_again(self):
        relay = self.relay()
        os.makedirs(self.here("a/b"))
        with open(self.here("a/b/one"), "wb", buffering=0) as file:
            file.write(b"1")
            os.rename(self.here("a/b/one"), self.here("a/two"))
            os.rename(self.here("a"), self.here("z"))
            relay.cut()
            file.write(b"2")
        self.assertEqual(b"12", get(self.there("z/two")))
        self.assertEqual(b"12", get(self.here("z/two")))

    def test_changes_while_it_was_away(self):
        relay = self.relay()
        os.mkdir(self.here("d"))
        for name in ("kept", "gone", "moved", "replaced"):
            put(self.here(f"d/{name}"), name.encode())
        files = {name: open(self.here(f"d/{name}"), "rb", buffering=0)  # pylint: disable=consider-using-with
                 for name in ("kept", "gone", "replaced")}
        for file in files.values():
            self.addCleanup(file.close)
        relay.refuses.set()
        relay.cut()
        in_other_process('cd "$1/d" && rm gone && mv moved to && echo new > tmp && mv tmp replaced', self.home)
        relay.refuses.clear()
        time.sleep(REMEMBERED)  # The kernel may use the old names for a moment
        self.assertEqual(["kept", "replaced", "to"], sorted(os.listdir(self.here("d"))))
        self.assertEqual(b"new\n", get(self.here("d/replaced")))
        self.assertEqual(b"moved", get(self.here("d/to")))
        self.assertFalse(os.path.exists(self.here("d/gone")))
        self.assertEqual(b"kept", os.pread(files["kept"].fileno(), 10, 0))
        # Reading directly, so that nothing comes from the memory of the kernel. There is no way to open these again
        for name in ("gone", "replaced"):
            os.posix_fadvise(files[name].fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
            with self.assertRaises(OSError) as raised:
                os.pread(files[name].fileno(), 10, 0)
            self.assertEqual(errno.ESTALE, raised.exception.errno)

    @unittest.skipUnless(HAS_NEWS, "the client asks more often, so other answers would be lost")
    def test_nothing_is_removed_twice(self):
        relay = self.relay("--kernel-time=5", "--timeout=5")  # So that nothing is sent but the request to remove
        for lookups, script, remains in ((0, "os.unlink(sys.argv[1])", b"replaced"),
                                         (1, "os.rename(sys.argv[1], sys.argv[2])", b"first")):
            with self.subTest(script):
                put(self.here("other"), b"replaced")
                put(self.here("name"), b"first")
                time.sleep(REMEMBERED)
                program = self.program("""if True:
                    os.stat(sys.argv[1])
                    os.path.exists(sys.argv[2])
                    print("ready", flush=True)
                    input()
                    """ + script + """
                    print("done")""", self.here("name"), self.here("other"))
                self.assertEqual("ready\n", program.stdout.readline())
                relay.refuses.set()
                relay.passes = lookups  # The kernel always asks what the target of a rename is
                relay.loses.set()
                program.stdin.write("\n")
                program.stdin.flush()
                time.sleep(1)
                self.assertIsNone(program.poll())
                self.assertFalse(os.path.exists(self.there("name")), "the server has done it")
                put(self.there("name"), b"of somebody else")
                relay.cut()
                relay.refuses.clear()
                self.assertEqual("done\n", program.communicate(timeout=20)[0])
                self.assertEqual(b"of somebody else", get(self.there("name")))
                self.assertEqual(remains, get(self.there("other")))

    def test_removal_that_did_not_arrive(self):
        relay = self.relay()
        put(self.here("name"), b"1")
        relay.refuses.set()
        relay.cut()
        program = self.program("os.rename(sys.argv[1], sys.argv[2]); print(os.stat(sys.argv[2]).st_size)",
                               self.here("name"), self.here("other"))
        time.sleep(0.5)
        self.assertTrue(os.path.exists(self.there("name")))
        relay.refuses.clear()
        self.assertEqual("1\n", program.communicate(timeout=20)[0])
        self.assertEqual(["hello", "other"], sorted(os.listdir(self.home)))

    def test_writes_go_on(self):
        """The connection is cut again and again while a program writes over the same places."""
        relay = self.relay()
        script = """if True:
            import random
            numbers = random.Random(int(sys.argv[3]))
            with open(sys.argv[1], "w+b", buffering=0) as file, open(sys.argv[2], "w+b", buffering=0) as same:
                end = time.monotonic() + 12
                while time.monotonic() < end:
                    offset, data = numbers.randrange(3 << 20), numbers.randbytes(numbers.randrange(1, 1 << 20))
                    for each in (file, same):
                        each.seek(offset)
                        assert each.write(data) == len(data)
                    if numbers.randrange(10) == 0:
                        offset, size = numbers.randrange(3 << 20), numbers.randrange(1, 1 << 20)
                        if os.pread(file.fileno(), size, offset) != os.pread(same.fileno(), size, offset):
                            sys.exit("it read something else")
                    if numbers.randrange(40) == 0:
                        size = numbers.randrange(3 << 20)
                        file.truncate(size), same.truncate(size)
            print("done")
            """
        seed = os.environ.get("SEED", str(random.randrange(1 << 30)))
        program = self.program(script, self.here("file"), self.path("same"), seed)
        numbers = random.Random(seed)
        while program.poll() is None:
            time.sleep(numbers.random() / 2)
            if numbers.randrange(2):  # The server has done what is on its way, but the client does not know
                relay.loses.set()
                time.sleep(numbers.random() / 20)
            relay.cut()
        self.assertEqual("done\n", program.communicate()[0], f"SEED={seed}")
        self.assertGreater(relay.count, 10)
        self.assertEqual(get(self.path("same")), get(self.there("file")), f"SEED={seed}")

    def test_many_programs(self):
        """They create, rename, read and remove files while the connection is cut again and again."""
        relay = self.relay()
        script = """if True:
            os.mkdir(sys.argv[1])
            os.chdir(sys.argv[1])
            end, index = time.monotonic() + 10, 0
            while time.monotonic() < end:
                index += 1
                content = str(index).encode() * 1000
                with open("new", "wb") as file:
                    file.write(content)
                os.rename("new", f"f{index % 20}")
                with open(f"f{index % 20}", "rb") as file:
                    assert file.read() == content, index
                if index % 7 == 0:
                    os.unlink(f"f{index % 20}")
                if index % 9 == 0:
                    names = os.listdir(".")
                    assert len(names) <= 21 and all(os.stat(name).st_size > 0 for name in names), names
            print("done")
            """
        programs = [self.program(script, self.here(f"d{index}")) for index in range(6)]
        for index in range(6):
            while not os.path.exists(self.there(f"d{index}")):
                time.sleep(0.01)
        time.sleep(0.2)  # A cut while they make the directories would be another test
        while any(program.poll() is None for program in programs):
            relay.cut()
            time.sleep(random.random() / 2)
        self.assertEqual(["done\n"] * 6, [program.communicate()[0] for program in programs])
        self.assertGreater(relay.count, 10)

    def test_sync_tells_of_what_can_be_lost(self):
        relay = self.relay()
        with open(self.here("file"), "wb", buffering=0) as file, open(self.here("synced"), "wb", buffering=0) as synced:
            file.write(b"1")
            synced.write(b"1")
            os.fsync(synced.fileno())
            relay.cut()
            with self.assertRaises(OSError) as raised:
                os.fsync(file.fileno())
            self.assertEqual(errno.EIO, raised.exception.errno)
            file.write(b"2")
            os.fsync(file.fileno())
            synced.write(b"2")
            os.fsync(synced.fileno())
        self.assertEqual(b"12", get(self.there("file")))

    def test_waiting_programs_can_be_ended(self):
        relay = self.relay()
        put(self.here("file"), b"1" * 100)
        relay.refuses.set()
        relay.cut()
        scripts = ("os.stat(sys.argv[1])", "open(sys.argv[1]).read()", "os.unlink(sys.argv[1] + 'x')",
                   "os.listdir(os.path.dirname(sys.argv[1]))",
                   "file = open(sys.argv[1] + 'new', 'wb')")
        programs = [self.program("print('go', flush=True)\n" + script, self.here("file")) for script in scripts]
        # A signal that a program handles is no reason to fail
        patient = self.program("""if True:
            import signal
            signal.signal(signal.SIGUSR1, lambda *_: None)
            print('go', flush=True)
            print(os.stat(sys.argv[1]).st_size)""", self.here("file"))
        for program in (*programs, patient):
            self.assertEqual("go\n", program.stdout.readline())
        time.sleep(1)
        patient.send_signal(signal.SIGUSR1)
        for program in programs:
            self.assertIsNone(program.poll())
            program.terminate()
        for program in programs:
            self.assertEqual(-signal.SIGTERM, program.wait(5))
        time.sleep(1)
        self.assertIsNone(patient.poll())
        relay.refuses.clear()
        self.assertEqual("100\n", patient.communicate(timeout=20)[0])
        self.assertEqual(b"1" * 100, get(self.here("file")))

    def test_gives_up_and_comes_back(self):
        relay = self.relay("--reconnect=2")
        put(self.here("file"), b"1")
        with open(self.here("late"), "wb", buffering=0) as late:
            relay.refuses.set()
            relay.cut()
            program = self.program("open(sys.argv[1]).read()", self.here("file"))
            self.assertIn("Input/output error", program.communicate(timeout=10)[0])
            begin = time.monotonic()
            with self.assertRaises(OSError):
                os.stat(self.here("other"))
            self.assertLess(time.monotonic() - begin, 1, "nobody waits any more")
            with self.assertRaises(OSError):  # Either tells, but only the second one if writes do not wait
                late.write(b"lost")
                os.close(os.dup(late.fileno()))
            relay.refuses.clear()
            end = time.monotonic() + 30
            while not os.path.exists(self.here("file")):
                self.assertLess(time.monotonic(), end)
                time.sleep(0.1)
            self.assertEqual(b"1", get(self.here("file")))
            late.write(b"back")
        self.assertEqual(b"back", get(self.there("late")).strip(b"\0"))

    def test_another_tree_is_refused(self):
        """Such as an empty directory, as the disk was not mounted when the server started."""
        self.mount_from(self.port)
        put(self.here("file"), b"1")
        self.kill(self.daemon)
        os.rename(self.home, self.path("disk"))
        os.mkdir(self.home)
        self.restart()
        program = self.program("print(open(sys.argv[1]).read())", self.here("file"))
        time.sleep(2)
        self.assertIsNone(program.poll())
        self.kill(self.daemon)
        os.rmdir(self.home)
        os.rename(self.path("disk"), self.home)
        self.restart()
        self.assertEqual("1\n", program.communicate(timeout=30)[0])

    def test_many_known_files(self):
        relay = self.relay()
        for index in range(40):
            os.mkdir(self.there(f"d{index}"))
            for number in range(200):
                put(self.there(f"d{index}/f{number}"), b"1")
        count = subprocess.run(["find", self.mount, "-type", "f", "-size", "-2"], check=True, capture_output=True)
        self.assertEqual(8001, len(count.stdout.splitlines()))
        relay.cut()
        begin = time.monotonic()
        self.assertEqual(1, os.stat(self.here("d39/f199")).st_size)
        self.assertLess(time.monotonic() - begin, 5)


if __name__ == "__main__":
    unittest.main()
