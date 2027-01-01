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

import contextlib
import errno
import fcntl
import glob
import math
import os
import random
import re
import shutil
import signal
import socket
import sqlite3
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../test/integration"))

# pylint: disable=wrong-import-position
import test_apsiod  # noqa: E402

FUSE9P = os.environ.get("FUSE9P", os.path.join(HERE, "../build/Release/bin/mount.9pfuse"))
OPTIONS = os.environ.get("OPTIONS", "").split()
RECORDS_PER_KEY = next((int(each.split("=")[1]) for each in OPTIONS if each.startswith("--records-per-key=")), 1 << 22)
HAS_NEWS = not {"--no-news", "--no-ordered"} & set(OPTIONS)
# Seconds after which the client asks for names and attributes again, or has learned of a change
REMEMBERED = 1.3 if HAS_NEWS else 3.3


REPORTS = None


def setUpModule():
    """Nobody sees what a mount prints, so sanitizers write into files."""
    global REPORTS
    test_apsiod.setUpModule()
    REPORTS = tempfile.mkdtemp(prefix="mount.9pfuse-reports-")
    # The program ends with what it still remembers
    for name, more in (("ASAN_OPTIONS", ":detect_leaks=0"), ("UBSAN_OPTIONS", ":print_stacktrace=1"),
                       ("TSAN_OPTIONS", "")):
        os.environ.setdefault(name, f"log_path={REPORTS}/report{more}")


def tearDownModule():
    test_apsiod.tearDownModule()
    reports = [get(path).decode(errors="replace") for path in sorted(glob.glob(f"{REPORTS}/*"))]
    shutil.rmtree(REPORTS)
    if reports:
        raise AssertionError(f"{len(reports)} reports of sanitizers\n" + "\n".join(reports)[:20000])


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


# Size of a TLS record with new keys, without its header. No message of 9P is as short
NEW_KEYS = 5 + 1 + 16


class NewKeys:
    """Counts the changes of keys in what one side sends."""

    def __init__(self):
        self.count = 0
        self.rest = b""

    def look(self, data):
        self.rest += data
        at = 0
        while len(self.rest) >= at + 5 and len(self.rest) >= at + 5 + (
                size := int.from_bytes(self.rest[at + 3:at + 5], "big")):
            self.count += self.rest[at] == 23 and size == NEW_KEYS
            at += 5 + size
        self.rest = self.rest[at:]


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
                if self.holds.is_set() and len(body) != NEW_KEYS:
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


def program(test, script, *arguments):
    """A program that uses a mount, as this one could not be ended if the mount hangs."""
    # Python stops all threads until the new process has closed the files of this one, unless the system does that. If
    # they are on a mount that waits for a Relay, that would be for ever
    process = subprocess.Popen([sys.executable, "-c", PROGRAM + textwrap.dedent(script), *arguments], close_fds=False,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.PIPE, text=True)
    for cleanup in (process.stdout.close, process.stdin.close, process.wait, process.kill):
        test.addCleanup(cleanup)
    return process


PROGRAM = """
import errno, fcntl, os, signal, struct, sys, time

def say(text):
    print(text, flush=True)

def is_free(how, *arguments):
    try:
        how(*arguments)
        return True
    except BlockingIOError:
        return False
"""
NOW = fcntl.LOCK_EX | fcntl.LOCK_NB


class MountTestCase(test_apsiod.DaemonTestCase):

    def mount_from(self, port, name="mount", options=()):
        self.mount = self.path(name)
        os.mkdir(self.mount)
        files = test_apsiod.CERTIFICATES
        subprocess.run([FUSE9P, f"--cert={files['user.crt']}", f"--key={files['user.key']}",
                        f"--ca={files['servers.crt']}", f"--port={port}", *OPTIONS, *options, "127.0.0.1:/home",
                        self.mount], check=True, timeout=20)
        self.addCleanup(subprocess.run, ["fusermount3", "-uz", self.mount], check=True)

    def here(self, name):
        return os.path.join(self.mount, name)

    def there(self, name):
        return os.path.join(self.home, name)


class Fuse9pTest(MountTestCase):

    second = None

    def setUp(self):
        super().setUp()
        self.start(self.tls_settings())
        self.mount_from(self.port)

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

    program = program

    def is_free(self, path, how="lockf", *arguments):
        """Whether another process can lock the file now."""
        script = "with open(sys.argv[1], 'r+b') as file: say(is_free(fcntl." + how + ", file, " \
            + ", ".join(str(argument) for argument in (int(NOW), *arguments)) + "))"
        return self.program(script, path).communicate(timeout=20)[0] == "True\n"

    def two_mounts(self):
        if not self.second:
            first = self.mount
            self.mount_from(self.port, "second")
            self.second, self.mount = self.mount, first
        return self.mount, self.second

    def test_free_space(self):
        here, there = os.statvfs(self.mount), os.statvfs(self.home)
        for name in ("f_frsize", "f_blocks", "f_files", "f_namemax"):
            self.assertEqual(getattr(there, name), getattr(here, name), name)
        self.assertAlmostEqual(there.f_bavail / there.f_blocks, here.f_bavail / here.f_blocks, places=1)
        self.assertGreaterEqual(here.f_bfree, here.f_bavail)

    def test_hard_links(self):
        os.mkdir(self.here("d"))
        put(self.here("one"), b"1")
        os.link(self.here("one"), self.here("d/two"))
        self.assertEqual(os.stat(self.here("one")).st_ino, os.stat(self.here("d/two")).st_ino)
        self.assertEqual([2, 2], [os.stat(self.here(name)).st_nlink for name in ("one", "d/two")])
        self.assertEqual(os.stat(self.there("one")).st_ino, os.stat(self.there("d/two")).st_ino)
        put(self.here("d/two"), b"changed")
        self.assertEqual(b"changed", get(self.here("one")))
        put(self.here("other"), b"")
        with self.assertRaises(FileExistsError):
            os.link(self.here("one"), self.here("other"))
        with self.assertRaises(PermissionError):
            os.link(self.here("d"), self.here("directory"))
        os.unlink(self.here("one"))
        self.assertEqual(1, os.stat(self.here("d/two")).st_nlink)
        self.assertEqual(b"changed", get(self.here("d/two")))
        self.assertFalse(os.path.exists(self.here("one")))

    def test_locks(self):
        for name in ("lockf", "flock"):
            for path in ("same", "other"):
                with self.subTest(name, path=path):
                    lock = getattr(fcntl, name)
                    first, second = self.two_mounts() if path == "other" else (self.mount, self.mount)
                    put(f"{first}/file", b"12345")
                    time.sleep(REMEMBERED)
                    with open(f"{first}/file", "r+b") as file:
                        lock(file, NOW)
                        self.assertFalse(self.is_free(f"{second}/file", name))
                        lock(file, fcntl.LOCK_SH)
                        self.assertFalse(self.is_free(f"{second}/file", name))
                        lock(file, fcntl.LOCK_UN)
                        self.assertTrue(self.is_free(f"{second}/file", name))
                        lock(file, NOW)
                    if name == "flock":
                        time.sleep(0.3)  # The kernel tells when a file is closed, but does not wait for the answer
                    self.assertTrue(self.is_free(f"{second}/file", name), "closed")

    def test_ranges_of_locks(self):
        first, second = self.two_mounts()
        put(f"{first}/file", b"1" * 100)
        time.sleep(REMEMBERED)
        with open(f"{first}/file", "r+b") as file:
            fcntl.lockf(file, NOW, 30, 10)
            fcntl.lockf(file, fcntl.LOCK_UN, 10, 20)
            fcntl.lockf(file, NOW, 0, 1000)
            free = [start for start in (0, 9, 10, 19, 20, 29, 30, 39, 40, 999, 1000, 1 << 40)
                    if self.is_free(f"{second}/file", "lockf", 1, start)]
            self.assertEqual([0, 9, 20, 29, 40, 999], free)
            # Who has it? The number of a process makes sense on its own computer only
            script = """
                with open(sys.argv[1], "rb") as file:
                    wanted = struct.pack("hhqqi4x", fcntl.F_WRLCK, 0, 5, 0, 0)
                    kind, _, start, length, process = struct.unpack("hhqqi4x",
                                                                    fcntl.fcntl(file, fcntl.F_GETLK, wanted))
                    say(f"{kind == fcntl.F_WRLCK} {start} {length} {process}")
                """
            self.assertEqual(f"True 10 10 {os.getpid()}\n", self.program(script, f"{first}/file").communicate()[0])
            self.assertEqual("True 10 10 0\n", self.program(script, f"{second}/file").communicate()[0])
            # As POSIX wants it, whoever closes the file anywhere has no locks of it any more
            with open(f"{first}/file", "rb"):
                pass
            self.assertTrue(self.is_free(f"{second}/file"))

    @unittest.skipIf("--no-ordered" in OPTIONS, "another server may not have a place to keep them apart")
    def test_both_kinds_of_locks(self):
        """Some programs take both. That works on a local disk."""
        put(self.here("file"), b"1")
        self.assertEqual("True True\n", self.program("""
            file = open(sys.argv[1], "r+b")
            say(f"{is_free(fcntl.flock, file, 6)} {is_free(fcntl.lockf, file, 6)}")
            """, self.here("file")).communicate(timeout=10)[0])

    def test_waiting_for_a_lock(self):
        first, second = self.two_mounts()
        put(f"{first}/file", b"1")
        time.sleep(REMEMBERED)
        script = """
            signal.signal(signal.SIGALRM, lambda *_: 1 / 0)
            with open(sys.argv[1], "r+b") as file:
                say("go")
                signal.alarm(int(sys.argv[2]))
                try:
                    getattr(fcntl, sys.argv[3])(file, fcntl.LOCK_EX)
                    say(file.read().decode())
                except ZeroDivisionError:
                    say("alarm")
            """
        for name in ("lockf", "flock"):
            with self.subTest(name), open(f"{first}/file", "r+b", buffering=0) as file:
                getattr(fcntl, name)(file, NOW)
                file.write(b"1")
                waiting = [self.program(script, f"{mount}/file", seconds, name)
                           for mount in (first, second) for seconds in ("1", "0")]
                for each in waiting:
                    self.assertEqual("go\n", each.stdout.readline())
                for each in (waiting[0], waiting[2]):
                    begin = time.monotonic()
                    self.assertEqual("alarm\n", each.communicate(timeout=10)[0])
                    self.assertLess(time.monotonic() - begin, 1.5)
                victim = self.program(script, f"{second}/file", "0", name)
                self.assertEqual("go\n", victim.stdout.readline())
                time.sleep(0.3)
                victim.kill()
                self.assertEqual(-signal.SIGKILL, victim.wait(5))
                file.seek(0)
                file.write(b"2")
                for each in (waiting[1], waiting[3]):
                    self.assertIsNone(each.poll())
                getattr(fcntl, name)(file, fcntl.LOCK_UN)
                for each in (waiting[1], waiting[3]):
                    self.assertEqual("2\n", each.communicate(timeout=10)[0])

    def test_locked_changes_are_seen(self):
        """Programs of two mounts count together, and append lines to a file."""
        mounts = self.two_mounts()
        put(self.there("counter"), b"0000")
        put(self.there("log"), b"")
        script = """
            with open(sys.argv[1] + "/counter", "r+b", buffering=0) as counter:
                for _ in range(100):
                    getattr(fcntl, sys.argv[2])(counter, fcntl.LOCK_EX)
                    counter.seek(0)
                    number = int(counter.read(4)) + 1
                    counter.seek(0)
                    counter.write(b"%04d" % number)
                    with open(sys.argv[1] + "/log", "ab") as log:
                        log.write(b"%04d" % number)
                    getattr(fcntl, sys.argv[2])(counter, fcntl.LOCK_UN)
            """
        total = 0
        for name in ("lockf", "flock"):
            with self.subTest(name):
                programs = [self.program(script, mount, name) for mount in mounts * 2]
                self.assertEqual([""] * 4, [each.communicate(timeout=60)[0] for each in programs])
                total += 400
                self.assertEqual(b"%04d" % total, get(self.there("counter")))
                self.assertEqual(b"".join(b"%04d" % (index + 1) for index in range(total)), get(self.there("log")))

    def test_database(self):
        """SQLite needs locks, ranges of them too, and the content that the last writer has left."""
        mounts = self.two_mounts()
        script = """
            import sqlite3
            base = sqlite3.connect(sys.argv[1] + "/base", timeout=50)
            base.execute("create table if not exists numbers (number integer primary key, name text)")
            for _ in range(40):
                with base:
                    base.execute("begin immediate")
                    last = base.execute("select count(*) from numbers").fetchone()[0]
                    base.execute("insert into numbers values (?, ?)", (last, "x" * 100))
            base.close()
            """
        programs = [self.program(script, mount) for mount in mounts * 2]
        self.assertEqual([""] * 4, [each.communicate(timeout=60)[0] for each in programs])
        with contextlib.closing(sqlite3.connect(self.there("base"))) as base:
            self.assertEqual("ok", base.execute("pragma integrity_check").fetchone()[0])
            self.assertEqual((160, 159), base.execute("select count(*), max(number) from numbers").fetchone())

    def test_growing_while_others_lock(self):
        """Programs of a mount lock a file at the same time that was or is empty. They read what is there."""
        first, second = self.two_mounts()
        put(self.there("file"), b"")
        script = """
            with open(sys.argv[1], "r+b", buffering=0) as file:
                for line in sys.stdin:
                    size = int(line)
                    fcntl.lockf(file, fcntl.LOCK_SH, 1, 10000)
                    fcntl.lockf(file, fcntl.LOCK_SH, 1, 10001)  # As SQLite does it
                    fcntl.lockf(file, fcntl.LOCK_UN, 1, 10000)
                    seen = os.fstat(file.fileno()).st_size
                    count = len(os.pread(file.fileno(), 9000, 0))
                    fcntl.lockf(file, fcntl.LOCK_UN)
                    say("ok" if seen == count == size else f"{size} bytes, but it saw {seen} and read {count}")
            """
        programs = [self.program(script, f"{first}/file") for _ in range(10)]
        with open(f"{second}/file", "r+b", buffering=0) as file:
            end, size = time.monotonic() + 8, 0
            while time.monotonic() < end:
                size = 0 if size else 8192
                fcntl.lockf(file, fcntl.LOCK_EX)
                file.truncate(size)
                fcntl.lockf(file, fcntl.LOCK_UN)
                for each in programs:
                    each.stdin.write(f"{size}\n")
                    each.stdin.flush()
                self.assertEqual(["ok\n"] * 10, [each.stdout.readline() for each in programs])

    def lengths(self, path, other, before=b"x" * 8192):
        """Another computer makes a locked file shorter and longer. 'path' appends to it, and 'other' is at the other
        computer. Both stay open: only a lock tells the kernel how long the file is."""
        with open(path, "a+b", buffering=0) as mine, open(other, "r+b", buffering=0) as theirs:
            def change(size, more=b""):
                fcntl.lockf(theirs, fcntl.LOCK_EX)
                theirs.truncate(size)
                theirs.seek(0, os.SEEK_END)
                theirs.write(more)
                fcntl.lockf(theirs, fcntl.LOCK_UN)

            def append(data):
                fcntl.lockf(mine, fcntl.LOCK_EX)
                mine.write(data)
                fcntl.lockf(mine, fcntl.LOCK_UN)

            yield change, append, mine

    @contextlib.contextmanager
    def shared_log(self):
        first, second = self.two_mounts()
        put(self.there("log"), b"x" * 8192)
        yield from self.lengths(f"{first}/log", f"{second}/log")

    def test_appending_after_others_made_it_shorter(self):
        with self.shared_log() as (change, append, _):
            append(b"y")
            for size in (3, 0, 5000, 1):
                change(size)
                append(b"new")
                data = get(self.there("log"))
                self.assertEqual((size + 3, b"new"), (len(data), data[size:]))

    def test_appending_after_others_made_it_shorter_and_longer(self):
        with self.shared_log() as (change, append, mine):
            for look in (lambda: os.fstat(mine.fileno()), lambda: os.stat(self.here("log"))):
                append(b"y" * 100)
                change(3)
                fcntl.lockf(mine, fcntl.LOCK_SH)
                self.assertEqual(3, look().st_size)
                fcntl.lockf(mine, fcntl.LOCK_UN)
                change(3, b"other")
                append(b"new")
                self.assertEqual(b"other" + b"new", get(self.there("log"))[3:])

    def test_appending_to_a_shorter_file_without_its_name(self):
        """It was renamed, and then removed."""
        with self.shared_log() as (change, append, mine):
            append(b"y")
            os.rename(self.here("log"), self.here("log.1"))
            change(3)
            append(b"new")
            self.assertEqual(6, os.stat(self.there("log.1")).st_size)
            put(self.there("log"), b"another file")
            os.remove(self.here("log.1"))
            change(1)
            append(b"new")
            self.assertEqual(4, os.fstat(mine.fileno()).st_size)
            self.assertEqual(b"another file", get(self.there("log")))

    def helper_of(self, mount):
        """The process that asks the mount for sizes, and the one of the mount."""
        found = {}
        for each in glob.glob("/proc/[0-9]*/cmdline"):
            try:
                if mount.encode() in get(each).split(b"\0"):
                    status = get(os.path.join(os.path.dirname(each), "status")).decode()
                    found[int(each.split("/")[2])] = int(re.search(r"PPid:\s*(\d+)", status)[1])
            except OSError:
                pass  # It has ended
        return next((process, parent) for process, parent in found.items() if parent in found)

    def test_without_the_process_that_asks_for_sizes(self):
        with self.shared_log() as (change, append, mine):
            os.kill(self.helper_of(self.mount)[0], signal.SIGKILL)
            for size in (3, 5000, 10):
                change(size)
                fcntl.lockf(mine, fcntl.LOCK_EX)
                self.assertEqual(size, os.fstat(mine.fileno()).st_size)
                fcntl.lockf(mine, fcntl.LOCK_UN)
                append(b"new")
                self.assertEqual(b"new", get(self.there("log"))[size:])

    def test_killed_client(self):
        """Nothing hangs: programs get errors, and the process that asks for sizes ends too."""
        helper, client = self.helper_of(self.mount)
        self.assertEqual([], [name for name in os.listdir(self.mount) if "measured" in name])
        self.assertFalse(os.path.exists(self.here(".mount.9pfuse-measured")))
        os.kill(client, signal.SIGKILL)
        for _ in range(100):
            if not os.path.exists(f"/proc/{helper}"):
                break
            time.sleep(0.05)
        self.assertFalse(os.path.exists(f"/proc/{helper}"))
        with self.assertRaises(OSError):
            os.listdir(self.mount)

    def test_appending_to_a_locked_file(self):
        """It is open all the time, so only the lock tells the kernel how long the file is now."""
        mounts = self.two_mounts()
        put(self.there("log"), b"")
        script = """
            with open(sys.argv[1] + "/log", "ab", buffering=0) as log:
                for index in range(100):
                    fcntl.lockf(log, fcntl.LOCK_EX)
                    log.write(b"%s%03d" % (sys.argv[2].encode(), index))
                    fcntl.lockf(log, fcntl.LOCK_UN)
            """
        programs = [self.program(script, mount, name) for mount, name in zip(mounts * 2, "abcd")]
        self.assertEqual([""] * 4, [each.communicate(timeout=60)[0] for each in programs])
        log = get(self.there("log"))
        self.assertEqual(sorted(b"%s%03d" % (name, index) for name in (b"a", b"b", b"c", b"d") for index in range(100)),
                         sorted(log[at:at + 4] for at in range(0, len(log), 4)))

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

    def test_removed_while_open(self):
        """Programs do this with temporary files, and others can do it too."""
        for index, remove in enumerate((lambda: os.unlink(self.here("temporary")),
                                        lambda: os.unlink(self.there("temporary")),
                                        lambda: os.rename(self.here("other"), self.here("temporary")))):
            with self.subTest(index), open(self.here("temporary"), "w+b", buffering=0) as file:
                put(self.here("other"), b"other")
                file.write(b"content")
                inode = os.fstat(file.fileno()).st_ino
                remove()
                time.sleep(REMEMBERED)
                for size in (7, 10):
                    found = os.fstat(file.fileno())
                    self.assertEqual((inode, size, 0), (found.st_ino, found.st_size, found.st_nlink))
                    file.write(b"abc")
                self.assertEqual(b"contentabcabc", os.pread(file.fileno(), 100, 0))
                os.ftruncate(file.fileno(), 3)
                self.assertEqual((3, b"con"), (os.fstat(file.fileno()).st_size, os.pread(file.fileno(), 100, 0)))
                os.fchmod(file.fileno(), 0o600)
                os.utime(file.fileno(), (5, 6))
                found = os.fstat(file.fileno())
                self.assertEqual((0o600, 6), (stat.S_IMODE(found.st_mode), found.st_mtime))
                os.fsync(file.fileno())
        self.assertEqual(b"other", get(self.here("temporary")))

    def test_removed_while_others_have_it_open(self):
        """The one whose fid is used for the attributes can close it at any time."""
        path = self.here("shared")
        put(path, b"content")
        files = [open(path, "rb", buffering=0) for _ in range(4)]
        os.unlink(path)
        while files:
            self.assertEqual(7, os.fstat(files[-1].fileno()).st_size)
            files.pop(0).close()
            for file in files:
                self.assertEqual(7, os.fstat(file.fileno()).st_size)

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
        # Opening asks the server. Closing sends a message without waiting. New keys are sent on their own, and the
        # client counts up to three records for a request with its answer
        requests = 2 * 30 + 2
        new_keys = math.ceil(3 * requests / RECORDS_PER_KEY) if RECORDS_PER_KEY < 1000 else 0
        self.assertLessEqual(count_requests(self.port) - before, requests + new_keys)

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
        self.swallows = threading.Event()  # Lose requests: the server gets nothing until the next connection
        self.refuses = threading.Event()
        self.next_passes = None  # Answers of the next connection until it is cut
        self.pairs = []
        self.count = 0
        self.keys = {}  # NewKeys of what the last connection sends. The keys of this are whether it is an answer
        self.kept = set()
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
            self.swallows.clear()
            self.pairs.append((client, server))
            threading.Thread(target=self.serve, args=(client, server), daemon=True).start()

    def serve(self, client, server):
        with client, server:
            answers = threading.Thread(target=self.pass_on, args=(server, client, True), daemon=True)
            answers.start()
            self.pass_on(client, server, False)
            answers.join()
            while server in self.kept:
                time.sleep(0.01)

    def pass_on(self, source, target, is_answer):
        left = None
        if is_answer:
            left, self.next_passes = self.next_passes, None
        keys = self.keys[is_answer] = NewKeys()
        try:
            while data := source.recv(1 << 18):
                keys.look(data)
                if left is not None:
                    if left == 0:
                        break
                    left -= 1
                if is_answer and self.loses.is_set():
                    if self.passes == 0:
                        continue
                    self.passes -= 1
                if not is_answer and self.swallows.is_set():
                    continue
                target.sendall(data)
        except OSError:
            pass
        self.end(*({source, target} - self.kept))

    @staticmethod
    def end(*sockets):
        for each in sockets:
            try:
                each.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass  # The other thread was faster

    def cut(self, last=True):
        """End the connections, or only those before the last one."""
        pairs, self.pairs = (self.pairs, []) if last else (self.pairs[:-1], self.pairs[-1:])
        for pair in pairs:
            self.kept.discard(pair[1])
            self.end(*pair)

    def vanish(self):
        """As if the network was gone: the client connects again, and the server does not know until cut()."""
        for client, server in self.pairs:
            self.kept.add(server)
            self.end(client)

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
        self.relays = []
        self.daemon = self.start(self.tls_settings())

    def restart(self):
        self.starts += 1
        settings = self.tls_settings()
        settings["listen"] = f"tls:127.0.0.1:{self.port}"
        self.daemon = self.start(settings, name=f"again{self.starts}.conf")

    def relay(self, *options, number=0):
        relay = Relay(self.port)
        self.relays.append(relay)
        self.addCleanup(relay.close)
        self.mount_from(relay.port, f"mount{number or ''}", options=options)
        return relay

    program = program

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

    def test_files_closed_while_it_was_away(self):
        """Their fids are free then, but the server is told later. Directories that have to be found again, as something
        in them is open, must not get those."""
        relay = self.relay(ManyFilesTest.FEW)
        os.makedirs(self.there("a/b"))
        os.mkdir(self.there("others"))
        for name in ("a/b/file", *(f"others/{index}" for index in range(100))):
            put(self.there(name), b"content")
        held = [os.open(self.here(name), os.O_PATH) for name in ("a", "a/b")]
        with open(self.here("a/b/file"), "rb") as file:
            for index in range(100):  # Now the client has given both directories back
                get(self.here(f"others/{index}"))
            others = [open(self.here(f"others/{index}"), "rb")  # pylint: disable=consider-using-with
                      for index in range(20)]
            time.sleep(1.2)  # The kernel remembers for a second
            relay.refuses.set()
            relay.cut()
            time.sleep(0.3)
            for each in others:
                each.close()
            time.sleep(0.3)
            relay.refuses.clear()
            try:
                self.assertEqual(["b"], os.listdir(f"/proc/self/fd/{held[0]}"))
                self.assertEqual(["file"], os.listdir(f"/proc/self/fd/{held[1]}"))
                os.close(os.open("new", os.O_CREAT | os.O_WRONLY, dir_fd=held[1]))
                self.assertEqual(b"content", file.read())
            finally:
                for each in held:
                    os.close(each)

    def test_waiting_programs_can_be_ended(self):
        relay = self.relay()
        # Linux keeps a directory locked for a program that looks up a new name, and others that wait for that can not be
        # ended. Desktops look for a trash in the top directory of each new mount, so this is done in another one. And the
        # program that goes on waiting only asks for a file that it has open
        os.mkdir(self.here("d"))
        put(self.here("d/file"), b"1" * 100)
        # A signal that a program handles is no reason to fail
        patient = self.program("""
            signal.signal(signal.SIGUSR1, lambda *_: None)
            file = os.open(sys.argv[1], os.O_RDONLY)
            say("open")
            input()
            say("go")
            say(os.fstat(file).st_size)""", self.here("d/file"))
        self.assertEqual("open\n", patient.stdout.readline())
        relay.refuses.set()
        relay.cut()
        time.sleep(REMEMBERED)  # Or some would get an answer from what the client knows, such as that there is no such file
        patient.stdin.write("\n")
        patient.stdin.flush()
        scripts = ("os.stat(sys.argv[1])", "open(sys.argv[1]).read()", "os.unlink(sys.argv[1] + 'x')",
                   "os.listdir(os.path.dirname(sys.argv[1]))",
                   "file = open(sys.argv[1] + 'new', 'wb')")
        programs = [self.program("print('go', flush=True)\n" + script, self.here("d/file")) for script in scripts]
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
        self.assertEqual(b"1" * 100, get(self.here("d/file")))

    def test_keys_are_renewed(self):
        """Both sides take new keys now and then, and nothing else changes."""
        relay = self.relay("--records-per-key=30")
        # In programs of their own, as one that waits for an answer that never comes can not be stopped
        user = self.program("""
            os.chdir(sys.argv[1])
            data = os.urandom(3_000_000)
            for turn in range(4):  # From the first large answer on, the kernel of the server can encrypt
                with open("large", "wb") as file: file.write(data)
                with open("large", "rb") as file:
                    os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
                    if file.read() != data: say("wrong")
                for index in range(60):
                    with open(f"s{index}", "w") as file: file.write(str(index))
                    with open(f"s{index}") as file:
                        if file.read() != str(index): say("wrong")
            say("done")""", self.mount)
        self.assertEqual("done\n", user.communicate(timeout=60)[0])
        self.assertEqual(1, relay.count, "the connection must not end")
        for is_answer in (False, True):
            self.assertGreater(relay.keys[is_answer].count, 10, is_answer)

    def test_certificate_is_renewed(self):
        """The server ends the connection when the certificate expires. With a new one, all goes on."""
        certificates = test_apsiod.CERTIFICATES
        certificates.renew("renewed", 4)
        self.mount_from(self.port, options=(f"--cert={certificates['renewed.crt']}",
                                            f"--key={certificates['renewed.key']}"))
        put(self.here("file"), b"before")
        with open(self.here("file"), "r+b", buffering=0) as file:
            time.sleep(6)
            reader = self.program("say('file' in os.listdir(sys.argv[1]))", self.mount)
            time.sleep(1)
            self.assertIsNone(reader.poll(), "the connection has to end")
            certificates.renew("renewed", 3600)
            self.assertEqual("True\n", reader.communicate(timeout=30)[0])
            file.seek(0, os.SEEK_END)
            file.write(b", after")
        self.assertEqual(b"before, after", get(self.there("file")))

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
            content = None
            while content is None:  # The kernel can remember for some seconds that the file exists, so read it
                self.assertLess(time.monotonic(), end)
                time.sleep(0.1)
                with contextlib.suppress(OSError):
                    content = get(self.here("file"))
            self.assertEqual(b"1", content)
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

    def test_link_is_not_made_twice(self):
        relay = self.relay()
        put(self.here("one"), b"1")
        with self.assertRaises(FileNotFoundError):
            os.stat(self.here("two"))
        linker = self.program("""
            say("go")
            input()
            os.link(sys.argv[1], sys.argv[2])
            say(os.stat(sys.argv[2]).st_nlink)""", self.here("one"), self.here("two"))
        self.assertEqual("go\n", linker.stdout.readline())
        relay.refuses.set()
        relay.passes = 0
        relay.loses.set()
        linker.stdin.write("\n")
        linker.stdin.flush()
        time.sleep(1)
        if HAS_NEWS:  # Else the client asks for more before
            self.assertTrue(os.path.exists(self.there("two")))
        relay.cut()
        relay.refuses.clear()
        self.assertEqual("2\n", linker.communicate(timeout=20)[0])

    # What a program makes, and prints. It ends with an error number if it can not
    MAKERS = {
        "mkdir": "os.mkdir(name, 0o750)",
        "symlink": "os.symlink('target', name)",
        "exclusive": "write(os.open(name, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600))",
        "exclusive, read-only": "write(os.open(name, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o444))",
        "read-only": "write(os.open(name, os.O_CREAT | os.O_WRONLY, 0o400))",
    }

    def make(self, relay, name, how, while_lost, lose):
        """Have a program make something while 'lose' is set, and return what it says when the connection is back."""
        maker = self.program(f"""
            def write(file):
                os.write(file, b"mine")
                os.close(file)
            name = sys.argv[1]
            time.sleep(0.2)
            os.stat(os.path.dirname(name))  # So that the kernel asks for nothing else before it makes something
            os.path.lexists(name)
            say("go")
            input()
            try:
                {how}
                say(oct(os.lstat(name).st_mode & 0o7777))
            except OSError as error:
                say(errno.errorcode[error.errno])""", self.here(name))
        self.assertEqual("go\n", maker.stdout.readline())
        relay.refuses.set()
        relay.passes = 0
        lose.set()
        maker.stdin.write("\n")
        maker.stdin.flush()
        time.sleep(0.3)
        try:
            self.assertIsNone(maker.poll(), "the test has to lose the answer")
            while_lost()
        finally:
            relay.cut()
            relay.refuses.clear()
        return maker.communicate(timeout=20)[0].strip()

    @unittest.skipUnless(HAS_NEWS, "the client asks more often, so other answers would be lost")
    def test_nothing_is_made_twice(self):
        """The server has made it, but the answer was lost. It must not say that it was somebody else."""
        relay = self.relay("--kernel-time=60", "--timeout=60")
        modes = {"mkdir": "0o750", "symlink": "0o777", "exclusive": "0o600", "exclusive, read-only": "0o444",
                 "read-only": "0o400"}
        for number, (kind, how) in enumerate(self.MAKERS.items()):
            with self.subTest(kind):
                name = f"new{number}"

                def is_made(name=name):
                    self.assertTrue(os.path.lexists(self.there(name)), "the server has to make it")

                self.assertEqual(modes[kind], self.make(relay, name, how, is_made, relay.loses))
                self.assertEqual(int(modes[kind], 8), os.lstat(self.there(name)).st_mode & 0o7777)
                if "write" in how:
                    self.assertEqual(b"mine", get(self.there(name)))
                    self.assertEqual(b"mine", get(self.here(name)))
        self.assertEqual("target", os.readlink(self.here("new1")))

    @unittest.skipUnless(HAS_NEWS, "the client asks more often, so other answers would be lost")
    def test_what_others_make_is_not_ones_own(self):
        """Programs use this for locks: only one of them may believe that it has made the file."""
        relay = self.relay("--kernel-time=60", "--timeout=60")
        lock = "write(os.open(name, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600))"

        def make(name):
            put(self.there(name), b"theirs")

        def replace(name):
            os.remove(self.there(name))
            make(name)

        self.assertEqual("EEXIST", self.make(relay, "one", lock, lambda: make("one"), relay.swallows))
        self.assertEqual("EEXIST", self.make(relay, "two", lock, lambda: replace("two"), relay.loses))
        self.assertEqual("EEXIST", self.make(relay, "d", "os.mkdir(name)", lambda: os.mkdir(self.there("d")),
                                             relay.swallows))
        self.assertEqual([b"theirs", b"theirs"], [get(self.there(name)) for name in ("one", "two")])

        # Another program of the same mount has made it, on the same connection
        put(self.here("three"), b"first")
        os.rename(self.there("three"), self.there("away"))
        time.sleep(0.3)
        self.assertEqual("EEXIST", self.make(relay, "three", lock, lambda: os.rename(self.there("away"),
                                                                                  self.there("three")), relay.swallows))

    @unittest.skipUnless(HAS_NEWS, "the client asks more often, so other answers would be lost")
    def test_made_before_a_second_loss(self):
        """The answer about the second attempt is lost as well."""
        relay = self.relay("--kernel-time=60", "--timeout=60")

        for passes in range(5, 14):
            with self.subTest(passes=passes):
                relay.next_passes = passes
                name = f"d{passes}"

                def is_made(name=name):
                    self.assertTrue(os.path.isdir(self.there(name)), "the server has to make it")

                self.assertEqual("0o750", self.make(relay, name, "os.mkdir(name, 0o750)", is_made, relay.loses))
                relay.cut()  # If that was not enough answers to be cut, the next program must not lose them
                os.statvfs(self.here(""))

    @unittest.skipIf("--no-ordered" in OPTIONS, "it does not ask for the promise then")
    def test_making_while_connections_end(self):
        """Nobody gets an error for what it has made itself, and only one program at a time has a lock file."""
        mounts = []
        for number in range(2):
            relay = self.relay(number=number + 1)
            mounts.append((relay, self.mount))
        with tempfile.TemporaryDirectory() as witness:
            programs = [self.program("""
                import random, time
                top, witness, me = sys.argv[1:]
                made = locks = 0
                end = time.monotonic() + 6
                while time.monotonic() < end:
                    made += 1
                    name = f"{top}/{me}-{made}"
                    os.mkdir(name)
                    os.symlink("target", name + "/link")
                    file = os.open(name + "/file", os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o444)
                    os.close(file)
                    try:
                        os.close(os.open(top + "/lock", os.O_CREAT | os.O_EXCL | os.O_WRONLY))
                    except FileExistsError:
                        continue
                    os.close(os.open(witness + "/lock", os.O_CREAT | os.O_EXCL))  # Fails if somebody else has it
                    locks += 1
                    time.sleep(random.random() / 100)
                    os.unlink(witness + "/lock")
                    os.unlink(top + "/lock")
                say(f"{made} {locks}")""", place, witness, f"{number}{index}")
                        for number, (_, place) in enumerate(mounts) for index in range(3)]
            while any(each.poll() is None for each in programs):
                time.sleep(random.uniform(0.02, 0.4))
                random.choice(mounts)[0].cut()
            made = locks = 0
            for each in programs:
                output = each.communicate(timeout=20)[0]
                self.assertEqual(0, each.returncode, output)
                made += int(output.split()[0])
                locks += int(output.split()[1])
        self.assertEqual(made, len([name for name in os.listdir(self.home) if "-" in name]))
        self.assertGreater(locks, 0)

    def test_other_names_are_found(self):
        relay = self.relay()
        os.mkdir(self.here("d"))
        put(self.here("one"), b"12345")
        with open(self.here("one"), "rb", buffering=0) as file:
            os.link(self.here("one"), self.here("d/two"))
            os.link(self.here("one"), self.here("three"))
            os.unlink(self.here("three"))
            relay.refuses.set()
            relay.cut()
            os.unlink(self.there("d/two"))
            relay.refuses.clear()
            os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
            self.assertEqual(b"12345", file.read(5))

    def test_renames_without_an_answer(self):
        """The server has done it, but the client does not know. What is open goes on, also below a directory."""
        cases = [(old, new, file, moved, passes) for passes in range(3) for old, new, file, moved in (
            ("one", "two", "one", "two"),
            ("one", "target", "one", "target"),
            ("one", "other/two", "one", "other/two"),
            ("d", "e", "d/a/b/file", "e/a/b/file"),
            ("d/a", "other/a", "d/a/b/file", "other/a/b/file"))]
        lost = set()
        for number, (old, new, file, moved, passes) in enumerate(cases):
            with self.subTest(old=old, new=new, passes=passes):
                # The kernel is told that it may remember, so that little is sent but the rename
                relay = self.relay("--kernel-time=5", "--timeout=5", number=number)
                top = f"t{number}"
                os.makedirs(self.here(f"{top}/d/a/b"))
                os.mkdir(self.here(f"{top}/other"))
                for name in ("one", "target", "d/a/b/file"):
                    put(self.here(f"{top}/{name}"), b"12")
                with open(self.here(f"{top}/{file}"), "r+b", buffering=0) as opened:
                    renamer = self.program("""
                        os.chdir(sys.argv[1])
                        for name in sys.argv[2:]: os.path.exists(name)
                        say("go")
                        input()
                        os.rename(*sys.argv[2:])
                        say("done")""", self.here(top), old, new)
                    self.assertEqual("go\n", renamer.stdout.readline())
                    relay.refuses.set()
                    relay.passes = passes  # The kernel can ask before what the names are. One of these is the rename
                    relay.loses.set()
                    renamer.stdin.write("\n")
                    renamer.stdin.flush()
                    time.sleep(0.4)
                    if renamer.poll() is None and not os.path.exists(self.there(f"{top}/{old}")):
                        lost.add((old, new))
                    relay.cut()
                    relay.refuses.clear()
                    self.assertEqual("done\n", renamer.communicate(timeout=20)[0])
                    opened.seek(2)
                    opened.write(b"34")
                    self.assertEqual(4, os.fstat(opened.fileno()).st_size)
                    self.assertEqual(b"1234", os.pread(opened.fileno(), 10, 0))
                self.assertEqual(b"1234", get(self.there(f"{top}/{moved}")))
                self.assertEqual(b"1234", get(self.here(f"{top}/{moved}")))
        self.assertEqual({(case[0], case[1]) for case in cases}, lost, "the test has to lose the answer")

    def is_free_there(self, how):
        """Whether somebody else can lock the file."""
        return Fuse9pTest.is_free(self, f"{self.others}/file", how)

    def locked_file(self):
        self.mount_from(self.port, "others")
        self.others = self.mount
        relay = self.relay()
        with open(self.here("file"), "wb") as file:
            file.write(b"12345")
            file.flush()
            os.fsync(file.fileno())  # Otherwise the next one fails if the connection is lost: it may not be on the disk
        time.sleep(REMEMBERED)
        return relay

    def test_locks_are_taken_again(self):
        relay = self.locked_file()
        for how in ("lockf", "flock"):
            for end in (relay.cut, relay.vanish):
                with self.subTest(how, end=end.__name__), open(self.here("file"), "r+b", buffering=0) as file:
                    lock = getattr(fcntl, how)
                    lock(file, NOW)
                    file.write(b"a")
                    count = relay.count
                    end()
                    file.write(b"b")
                    while relay.count == count:
                        time.sleep(0.01)
                    os.stat(self.here("file"))
                    self.assertFalse(self.is_free_there(how))
                    self.assertFalse(Fuse9pTest.is_free(self, self.here("file"), how))
                    relay.cut(last=False)  # Now the server learns that the old connection has ended
                    time.sleep(1)
                    self.assertFalse(self.is_free_there(how))
                    self.assertEqual(b"345", file.read(3))
                    lock(file, fcntl.LOCK_UN)
                    self.assertTrue(self.is_free_there(how))

    def test_locks_after_the_network_was_gone(self):
        """The server still has the locks of the old connection. A program must not wait for itself."""
        relay = self.locked_file()
        with open(self.here("file"), "r+b", buffering=0) as file:
            fcntl.lockf(file, NOW)
            relay.vanish()
            fcntl.lockf(file, fcntl.LOCK_UN)
            other = self.program("""
                with open(sys.argv[1], "r+b") as file:
                    fcntl.lockf(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    say("got it")
                """, self.here("file"))
            self.assertEqual("got it\n", other.communicate(timeout=10)[0])
            relay.cut(last=False)

    def test_lost_lock(self):
        """Somebody else had the lock. What the program writes now would damage the work of the other one."""
        for is_released in (False, True):  # Nobody would notice the second one if the server did not tell
            with self.subTest(is_released=is_released):
                self.lose_lock(is_released)

    def lose_lock(self, is_released):
        relay = self.relays[-1] if self.relays else self.locked_file()
        put(self.here("file"), b"12345")
        time.sleep(REMEMBERED)
        with open(self.here("file"), "r+b", buffering=0) as file, open(self.here("file"), "rb", buffering=0) as reader:
            fcntl.lockf(file, NOW)
            relay.refuses.set()
            relay.cut()
            self.kill(self.daemon)
            self.restart()  # Otherwise the server would keep the lock
            writer = self.program("""
                say("go")
                with open(sys.argv[1], "r+b", buffering=0) as file:
                    file.write(b"x")
                say("written")""", self.here("file"))  # It has no lock
            self.assertEqual("go\n", writer.stdout.readline())
            other = self.program("""
                with open(sys.argv[1], "r+b", buffering=0) as file:
                    fcntl.lockf(file, fcntl.LOCK_EX)
                    file.write(b"OTHER")
                    say("locked")
                    input()
                """, f"{self.others}/file")
            self.assertEqual("locked\n", other.stdout.readline())
            if is_released:
                other.communicate("\n", timeout=10)
            relay.refuses.clear()
            self.assertEqual("written\n", writer.communicate(timeout=20)[0])
            for action in (lambda: (file.write(b"mine"), os.fsync(file.fileno())), lambda: fcntl.lockf(file, NOW)):
                with self.assertRaises(OSError) as raised:
                    action()
                self.assertEqual(errno.ESTALE, raised.exception.errno)
            self.assertEqual(b"xTHER", reader.read(10))
            self.assertEqual(b"xTHER", get(self.there("file")))
            if not is_released:
                other.communicate("\n", timeout=10)
            fcntl.lockf(file, fcntl.LOCK_UN)
            try:
                file.close()
            except OSError:
                pass  # The error of the write, if nobody has told it yet
        with open(self.here("file"), "r+b", buffering=0) as file:
            fcntl.lockf(file, NOW)
            file.write(b"mine")
        self.assertEqual(b"mineR", get(self.there("file")))

    def wait_until_free(self, how="lockf", seconds=8):
        """Much less than the time for which the server keeps locks."""
        end = time.monotonic() + seconds
        while not self.is_free_there(how):
            self.assertLess(time.monotonic(), end, "the server still has a lock")
            time.sleep(0.1)

    def test_locks_are_kept(self):
        """Nobody else gets a lock while its owner is away."""
        relay = self.locked_file()
        for how in ("lockf", "flock"):
            with self.subTest(how), open(self.here("file"), "r+b", buffering=0) as file:
                lock = getattr(fcntl, how)
                lock(file, NOW)
                relay.refuses.set()
                relay.cut()
                other = self.program(f"""
                    with open(sys.argv[1], "r+b", buffering=0) as file:
                        fcntl.{how}(file, fcntl.LOCK_EX)
                        say(file.read().decode())
                    """, f"{self.others}/file")
                time.sleep(2)
                self.assertIsNone(other.poll())
                relay.refuses.clear()
                file.write(b"mine!")
                os.fsync(file.fileno())
                self.assertIsNone(other.poll())
                lock(file, fcntl.LOCK_UN)
                self.assertEqual("mine!\n", other.communicate(timeout=10)[0])

    def test_locks_outlive_the_server(self):
        relay = self.locked_file()
        with open(self.here("file"), "r+b", buffering=0) as file:
            fcntl.lockf(file, NOW)
            time.sleep(28)  # The client has nothing to do, but it stays in touch
            for _ in range(2):
                self.kill(self.daemon)
                self.restart()
                file.write(b"a")
                os.fsync(file.fileno())
                self.assertFalse(self.is_free_there("lockf"))
            fcntl.lockf(file, fcntl.LOCK_UN)
            self.wait_until_free()
        self.assertGreater(relay.count, 2)

    def test_files_closed_while_disconnected(self):
        """The server keeps the locks, but not for longer than the client needs them."""
        relay = self.locked_file()
        for how, end in (("lockf", "file.close()"), ("flock", "file.close()"), ("flock", "os._exit(0)"),
                         ("lockf", "os._exit(0)"), ("lockf", "fcntl.lockf(file, fcntl.LOCK_UN)")):
            with self.subTest(how, end=end):
                holder = self.program(f"""
                    file = open(sys.argv[1], "r+b", buffering=0)
                    fcntl.{how}(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    say("locked")
                    input()
                    {end}
                    """, self.here("file"))
                self.assertEqual("locked\n", holder.stdout.readline())
                relay.refuses.set()
                relay.cut()
                holder.stdin.write("\n")
                holder.stdin.flush()
                time.sleep(1)
                self.assertFalse(self.is_free_there(how))
                relay.refuses.clear()
                self.wait_until_free(how)
                self.assertEqual("", holder.communicate(timeout=10)[0])

    def test_lost_answers_about_locks(self):
        """The server has released or weakened the lock, but the client does not know."""
        relay = self.locked_file()
        for is_restarted in (False, True):
            for what in ("LOCK_UN", "LOCK_SH"):
                with self.subTest(what, is_restarted=is_restarted):
                    holder = self.program(f"""
                        file = open(sys.argv[1], "r+b", buffering=0)
                        fcntl.lockf(file, fcntl.LOCK_EX)
                        say("locked")
                        input()
                        fcntl.lockf(file, fcntl.{what})
                        say("changed")
                        input()
                        say(os.pread(file.fileno(), 1, 0))
                        """, self.here("file"))
                    self.assertEqual("locked\n", holder.stdout.readline())
                    time.sleep(REMEMBERED)
                    relay.refuses.set()
                    relay.loses.set()
                    holder.stdin.write("\n")
                    holder.stdin.flush()
                    time.sleep(1)
                    relay.cut()
                    if is_restarted:
                        self.kill(self.daemon)
                        self.restart()
                    # Somebody else shares it meanwhile
                    with open(f"{self.others}/file", "rb") as other:
                        fcntl.lockf(other, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    relay.refuses.clear()
                    self.assertEqual("changed\n", holder.stdout.readline())
                    self.assertEqual(what == "LOCK_UN", self.is_free_there("lockf"))
                    self.assertNotIn("Error", holder.communicate("\n", timeout=10)[0])
                    self.wait_until_free()

    def test_counting_goes_on(self):
        """Nobody else takes the lock, so nothing is lost if the connection is cut again and again."""
        relay = self.relay()
        put(self.here("counter"), b"0000")
        script = """
            with open(sys.argv[1], "r+b", buffering=0) as counter:
                end, count = time.monotonic() + 8, 0
                while time.monotonic() < end:
                    fcntl.lockf(counter, fcntl.LOCK_EX)
                    number = int(os.pread(counter.fileno(), 6, 0)) + 1
                    os.pwrite(counter.fileno(), b"%06d" % number, 0)
                    count += 1
                    fcntl.lockf(counter, fcntl.LOCK_UN)
            say(count)
            """
        programs = [self.program(script, self.here("counter")) for _ in range(3)]
        while any(program.poll() is None for program in programs):
            relay.vanish() if random.randrange(2) else relay.cut()
            time.sleep(random.random() / 2)
            relay.cut()
        counts = [int(program.communicate()[0]) for program in programs]
        self.assertGreater(relay.count, 10)
        self.assertEqual(sum(counts), int(get(self.there("counter"))), counts)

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


class HostileServer:
    """Speaks 9P2000.L for one connection, and answers as a server would that wants to harm its clients.

    The directory has "a" and "b" with the same inode number, and the directory "many".
    """

    def __init__(self, renumbers=False, entries=0, pushes_news=False):
        self.renumbers = renumbers  # Whether "a" gets another inode number after the first question
        self.entries = entries  # Of "many", all in one answer, whatever the client asks for
        self.pushes_news = pushes_news  # Whether it answers a request for news before anything else
        self.names = {}  # By fid
        self.questions = 0  # About "a"
        self.news = None
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.connection = None
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def close(self):
        for each in (self.listener, self.connection):
            with contextlib.suppress(OSError, AttributeError):
                each.shutdown(socket.SHUT_RDWR)
        self.thread.join(10)
        self.listener.close()

    def run(self):
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(test_apsiod.CERTIFICATES["server.crt"], test_apsiod.CERTIFICATES["server.key"])
        with contextlib.suppress(OSError):  # The client may leave whenever it likes
            with context.wrap_socket(self.listener.accept()[0], server_side=True) as self.connection:
                with self.connection.makefile("rb") as stream:
                    while len(head := stream.read(7)) == 7:
                        size, kind, tag = struct.unpack("<IBH", head)
                        self.answer(kind, tag, stream.read(size - 7))

    def send(self, kind, tag, body=b""):
        self.connection.sendall(struct.pack("<IBH", 7 + len(body), kind, tag) + body)

    def answer(self, kind, tag, body):
        fid = struct.unpack_from("<I", body)[0]
        if kind == 100:
            version = b"9P2000.L+ordered" + (b"+changes" if self.pushes_news else b"")
            self.send(101, tag, struct.pack("<IH", 1 << 20, len(version)) + version)
        elif kind == 104:
            self.names[fid] = "/"
            self.send(105, tag, bytes(13))
        elif kind == 110:
            new_fid, count = struct.unpack_from("<IH", body, 4)
            self.names[new_fid] = body[12:].decode() if count else self.names[fid]
            self.send(111, tag, struct.pack("<H", count) + bytes(13 * count))
        elif kind == 24:
            if self.news is not None:
                self.send(117, self.news, bytes(4))
                self.news = None
                time.sleep(0.5)  # For the client to go on without this answer
            self.send(25, tag, self.attributes(self.names[fid]))
        elif kind == 116 and self.pushes_news and self.news is None:
            self.news = tag
        elif kind == 116:
            pass  # Nothing has changed
        elif kind == 12:
            self.send(13, tag, bytes(17))
        elif kind == 40:
            entries = b""
            if struct.unpack_from("<Q", body, 4)[0] == 0:
                entries = b"".join(bytes(13) + struct.pack("<QBH", at + 1, 8, 0) for at in range(self.entries))
            self.send(41, tag, struct.pack("<I", len(entries)) + entries)
        elif kind in (76, 120):
            self.send(kind + 1, tag)
        else:
            self.send(7, tag, struct.pack("<I", errno.EOPNOTSUPP))

    def attributes(self, name):
        number = {"/": 1, "many": 2}.get(name, 100)
        if name == "a":
            self.questions += 1
            if self.renumbers and self.questions > 1:
                number = 200
        mode = stat.S_IFDIR | 0o755 if name in ("/", "many") else stat.S_IFREG | 0o644
        return struct.pack("<QBIQIIIQQQQQ", 0x7ff, 0, 0, number, mode, os.getuid(), os.getgid(), 1, 0, 5, 4096, 1) \
            + bytes(96)


class HostileServerTest(MountTestCase):
    """Whatever a server answers, a client may refuse it, but must not crash or use memory that is not its own."""

    def mount_hostile(self, **behaviour):
        server = HostileServer(**behaviour)
        self.addCleanup(server.close)
        self.mount_from(server.port, options=("--timeout=0", "--reconnect=0"))

    def run_there(self, script):
        """The output of a program in the mount, or the name of the error that it got."""
        process = subprocess.run([sys.executable, "-c", f"""if True:
            import errno, os, sys
            os.chdir(sys.argv[1])
            try:
                print({script})
            except OSError as error:
                print(errno.errorcode[error.errno])
            """, self.mount], capture_output=True, text=True, timeout=20, check=False)
        return process.stdout.strip() or process.stderr

    def test_number_of_a_file_can_not_change(self):
        self.mount_hostile(renumbers=True)
        for _ in range(2):
            self.assertIn(self.run_there("os.stat('a').st_size"), ("5", "EIO"))
        self.assertEqual("None", self.run_there("os.unlink('a')"))
        time.sleep(0.3)  # Now the kernel has forgotten it, and the client too
        for _ in range(3):  # If the kernel remembers it still, "b" is the same file
            self.assertIn(self.run_there("os.stat('b').st_size"), ("5", "EIO"))

    def test_listing_can_not_be_larger_than_asked_for(self):
        self.mount_hostile(entries=43000)
        self.assertEqual("EIO", self.run_there("os.listdir('many')"))
        self.assertEqual("5", self.run_there("os.stat('b').st_size"))

    @unittest.skipUnless(HAS_NEWS, "the client does not ask for news")
    def test_news_can_not_replace_another_answer(self):
        self.mount_hostile(pushes_news=True)
        self.assertEqual("5", self.run_there("os.stat('b').st_size"))


class ManyRequestsTest(MountTestCase):

    def test_many_large_directories_at_once(self):
        """Together they need more requests than there are tags."""
        self.start(self.tls_settings())
        self.mount_from(self.port)
        count, size = 22, 2500  # The server allows 65,536 files at a time
        for directory in range(count):
            os.mkdir(self.there(f"d{directory}"))
            for index in range(size):
                put(self.there(f"d{directory}/{index}"), b"")
        listing = """
            input()
            names = {entry.name for entry in os.scandir(sys.argv[1]) if entry.stat().st_size == 0}
            say(names == {str(index) for index in range(int(sys.argv[2]))})
            """
        programs = [program(self, listing, self.here(f"d{directory}"), str(size)) for directory in range(count)]
        for each in programs:
            each.stdin.write("\n")
            each.stdin.flush()
        self.assertEqual(["True\n"] * count, [each.stdout.readline() for each in programs])


class ManyFilesTest(MountTestCase):
    """The kernel remembers more files than a server allows a connection to have. The client then gives some back."""

    FEW = "--max-fids=64"

    def fill(self, name, count):
        os.mkdir(self.there(name))
        for index in range(count):
            put(self.there(f"{name}/{index}"), b"%d" % index)

    def look(self, name):
        """Sizes, as the listing tells them."""
        with os.scandir(self.here(name)) as entries:
            return {entry.name: entry.stat().st_size for entry in entries}

    def test_more_than_the_server_allows(self):
        """One directory alone has more than the client asks for at once."""
        self.start(self.tls_settings())
        self.mount_from(self.port)
        counts = {"first": 100, "large": 50_000, "other": 25_000}
        for name, count in counts.items():
            self.fill(name, count)
        inodes = {}
        for name, count in counts.items():
            inodes[name] = os.stat(self.here(f"{name}/7")).st_ino
            self.assertEqual({str(index): len(str(index)) for index in range(count)}, self.look(name))
        for name, count in counts.items():
            self.assertEqual(inodes[name], os.stat(self.here(f"{name}/7")).st_ino)
            for index in range(0, count, count // 50):
                self.assertEqual(b"%d" % index, get(self.here(f"{name}/{index}")))
        put(self.here("first/new"), b"new")
        self.assertEqual(b"new", get(self.there("first/new")))

    def few(self):
        """A mount that knows a file in two directories, and has given all three back since."""
        self.daemon = self.start(self.tls_settings())
        self.mount_from(self.port, options=[self.FEW])
        os.makedirs(self.there("a/b"))
        os.mkdir(self.there("c"))
        put(self.there("a/b/file"), b"content")
        self.fill("others", 500)
        self.held = {}
        for name in ("a", "a/b", "a/b/file"):
            # The kernel uses the same file for this without looking for its name again
            self.held[name] = os.open(self.here(name), os.O_PATH)
            self.addCleanup(os.close, self.held[name])
        self.look("others")
        for index in range(0, 500, 5):
            get(self.here(f"others/{index}"))
        time.sleep(1.2)  # The kernel remembers for a second

    def held_file(self):
        return f"/proc/self/fd/{self.held['a/b/file']}"

    def test_files_are_found_again(self):
        self.few()
        self.assertEqual(7, os.fstat(self.held["a/b/file"]).st_size)
        self.assertEqual(b"content", get(self.held_file()))
        self.assertEqual(["file"], os.listdir(f"/proc/self/fd/{self.held['a/b']}"))

    def test_first_use_changes_something(self):
        """Each of these begins with directories that have been given back."""
        for number, change in enumerate((
                lambda at: os.chmod(self.held_file(), 0o600),
                lambda at: put(self.held_file(), b"short"),
                lambda at: os.mkdir("new", dir_fd=at),
                lambda at: os.symlink("target", "new", dir_fd=at),
                lambda at: os.link("file", "new", src_dir_fd=at, dst_dir_fd=at),
                lambda at: os.close(os.open("new", os.O_CREAT | os.O_WRONLY, dir_fd=at)),
                lambda at: os.unlink("file", dir_fd=at),
                lambda at: os.rename("file", self.here("c/moved"), src_dir_fd=at))):
            with self.subTest(number):
                self.few()
                change(self.held["a/b"])
                place = self.there("a/b")
                if number == 0:
                    self.assertEqual(0o600, stat.S_IMODE(os.stat(f"{place}/file").st_mode))
                elif number == 1:
                    self.assertEqual(b"short", get(f"{place}/file"))
                elif number < 6:
                    self.assertEqual(["file", "new"], sorted(os.listdir(place)))
                else:
                    self.assertEqual([], os.listdir(place))
                    self.assertEqual(["moved"] if number == 7 else [], os.listdir(self.there("c")))
            self.doCleanups()
            self.setUp()

    def test_changes_by_others(self):
        """The server does not tell them for files that were given back."""
        self.few()
        self.assertEqual(b"content", get(self.here("a/b/file")))
        self.look("others")
        for index in range(0, 500, 5):
            get(self.here(f"others/{index}"))
        put(self.there("a/b/file"), b"changed")
        put(self.there("a/b/more"), b"")
        time.sleep(REMEMBERED)
        self.assertEqual(b"changed", get(self.here("a/b/file")))
        self.assertEqual(["file", "more"], sorted(os.listdir(self.here("a/b"))))

    def test_another_file_is_never_used_instead(self):
        self.few()
        os.rename(self.there("a/b/file"), self.there("c/file"))
        put(self.there("a/b/file"), b"another")
        for use in (lambda: os.chmod(self.held_file(), 0), lambda: put(self.held_file(), b"")):
            with self.assertRaises(OSError) as raised:
                use()
            self.assertEqual(errno.ESTALE, raised.exception.errno)
        self.assertEqual(b"another", get(self.there("a/b/file")))
        self.assertEqual(b"content", get(self.there("c/file")))
        self.assertEqual(b"another", get(self.here("a/b/file")))

    def test_directories_that_have_changed_places(self):
        """Each is remembered below the other."""
        self.few()
        os.rename(self.there("a/b"), self.there("b"))
        os.rename(self.there("a"), self.there("b/a"))
        self.assertEqual(["a", "file"], sorted(os.listdir(self.here("b"))))
        self.assertEqual([], os.listdir(self.here("b/a")))
        self.assertEqual(b"content", get(self.here("b/file")))

    def test_open_files_stay(self):
        """They could not be found again by their names."""
        self.few()
        with open(self.here("a/b/file"), "r+b", buffering=0) as file:
            os.rename(self.there("a/b/file"), self.there("c/file"))
            self.look("others")
            for index in range(0, 500, 5):
                get(self.here(f"others/{index}"))
            self.assertEqual(b"content", file.read())
            file.write(b" and more")
            os.fsync(file.fileno())
            self.assertEqual(16, os.fstat(file.fileno()).st_size)
        self.assertEqual(b"content and more", get(self.there("c/file")))

    def test_new_connection(self):
        """The directories of an open file are needed to find it, and have been given back."""
        self.few()
        with open(self.here("a/b/file"), "r+b", buffering=0) as file:
            self.look("others")
            for index in range(0, 500, 5):
                get(self.here(f"others/{index}"))
            self.kill(self.daemon)
            settings = self.tls_settings()
            settings["listen"] = f"tls:127.0.0.1:{self.port}"
            self.start(settings, name="again.conf")
            self.assertEqual(b"content", file.read())
            file.write(b" and more")
        self.assertEqual(b"content and more", get(self.there("a/b/file")))
        self.assertEqual(["file"], os.listdir(f"/proc/self/fd/{self.held['a/b']}"))
        self.assertEqual(500, len(self.look("others")))

    def test_programs_at_the_same_time(self):
        """More directories at once than files may be known."""
        self.start(self.tls_settings())
        self.mount_from(self.port, options=[self.FEW])
        for index in range(12):
            self.fill(f"d{index}", 200)
        work = """
            for turn in range(3):
                for name in sorted(os.listdir(sys.argv[1]), key=lambda name: hash((name, sys.argv[1]))):
                    path = os.path.join(sys.argv[1], name)
                    with open(path, "rb") as file:
                        if file.read() != name.encode() * (turn + 1): say("wrong " + path)
                    with open(path, "ab") as file:
                        file.write(name.encode())
            say("done")
            """
        programs = [program(self, work, self.here(f"d{index}")) for index in range(12)]
        self.assertEqual(["done\n"] * 12, [each.stdout.readline() for each in programs])
        for index in range(12):
            for name in os.listdir(self.there(f"d{index}")):
                self.assertEqual(name.encode() * 4, get(self.there(f"d{index}/{name}")))


if __name__ == "__main__":
    unittest.main()
