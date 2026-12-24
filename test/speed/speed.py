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
"""Measure a network file system by what programs do with it.

Works with any file system: it is given the commands that mount and unmount it. It mounts anew before everything that
reads, so that the client has nothing in memory. The server keeps what it has, so this measures the protocol, the
network and the processors, but not the disk: for that, --cold empties the memory of the server. Run it as root:

  speed.py --user alice --mount 'mount -t nfs4 server:/ /mnt' --unmount 'umount /mnt' /mnt/alice

The results are lines of "<test> <number> <unit> busy <processors>". With --server, a command that starts a shell
there, the busy processors of the server follow.
"""

import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

BLOCK = 1 << 20
READERS = 4


def busy_seconds(line):
    """Time that all processors were busy, in seconds, from the first line of /proc/stat."""
    ticks = [int(value) for value in line.split()[1:9]]
    return (sum(ticks) - ticks[3] - ticks[4]) / os.sysconf("SC_CLK_TCK")


def processor_seconds():
    with open("/proc/stat", encoding="ascii") as stat:
        return busy_seconds(stat.readline())


class Shell:
    """One shell for all commands on the server, as logging in for each would keep its processors busy."""

    def __init__(self, command):
        # pylint: disable-next=consider-using-with
        self.process = subprocess.Popen(command, shell=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, command):
        """Run a command that prints one line, and return that."""
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()
        line = self.process.stdout.readline()
        if not line:
            sys.exit(f"the shell on the server has ended before: {command}")
        return line

    def empty_memory(self):
        if self.ask("sync; echo 3 > /proc/sys/vm/drop_caches && echo done || echo failed") != "done\n":
            sys.exit("cannot empty the memory of the server")

    def busy(self):
        return time.perf_counter(), busy_seconds(self.ask("head -n 1 /proc/stat"))


def in_parallel(count, work):
    """Run work(index) in several processes, and fail if one of them does."""
    children = []
    for index in range(count):
        child = os.fork()
        if child == 0:
            status = 1
            try:
                work(index)
                status = 0
            except OSError as error:
                print(error, file=sys.stderr, flush=True)
            finally:
                os._exit(status)
        children.append(child)
    if any([os.waitpid(child, 0)[1] for child in children]):
        raise RuntimeError("a test has failed")


class Tests:
    """What to measure. Each returns how much it did, and the unit of that."""

    def __init__(self, directory, size, files, requests, pause):
        self.directory = directory
        self.pause = pause
        self.size = size
        self.files = files
        self.requests = requests
        self.archive = ""  # With as many files

    def path(self, *names):
        return os.path.join(self.directory, *names)

    def small_files(self):
        return [self.path(f"d{index % 10}", f"f{index}") for index in range(self.files)]

    def write_file(self, name, size):
        block = os.urandom(BLOCK)
        with open(self.path(name), "wb", buffering=0) as file:
            for _ in range(size):
                file.write(block)
            os.fsync(file.fileno())

    def read_file(self, name, size):
        total = 0
        with open(self.path(name), "rb", buffering=0) as file:
            while data := file.read(BLOCK):
                total += len(data)
        if total != size * BLOCK:
            raise OSError(f"{name} has {total} bytes")

    def random_reads(self, count, seed):
        numbers = random.Random(seed)
        file = os.open(self.path("large"), os.O_RDONLY)
        os.posix_fadvise(file, 0, 0, os.POSIX_FADV_RANDOM)
        for _ in range(count):
            if len(os.pread(file, 4096, numbers.randrange(self.size * BLOCK // 4096) * 4096)) != 4096:
                raise OSError("short read")
        os.close(file)

    def write(self):
        self.write_file("large", self.size)
        return self.size, "MB/s"

    def read(self):
        self.read_file("large", self.size)
        return self.size, "MB/s"

    def write_4(self):
        in_parallel(READERS, lambda index: self.write_file(f"part{index}", self.size // READERS))
        return self.size, "MB/s"

    def read_4(self):
        in_parallel(READERS, lambda index: self.read_file(f"part{index}", self.size // READERS))
        return self.size, "MB/s"

    def random_1(self):
        self.random_reads(self.requests, 1)
        return self.requests, "us"

    def random_16(self):
        in_parallel(16, lambda index: self.random_reads(self.requests // 4, index))
        return self.requests * 4, "/s"

    def create(self):
        for index in range(10):
            os.mkdir(self.path(f"d{index}"))
        data = os.urandom(4096)
        for name in self.small_files():
            with open(name, "wb", buffering=0) as file:
                file.write(data)
        return self.files, "us"

    def open_read(self):
        for name in self.small_files():
            with open(name, "rb", buffering=0) as file:
                if len(file.read(8192)) != 4096:
                    raise OSError("short read")
        return self.files, "us"

    def list_all(self):
        found = 0
        for directory, _, names in os.walk(self.directory):
            for name in names:
                os.stat(os.path.join(directory, name))
                found += 1
        if found < self.files:
            raise OSError(f"only {found} files")
        return self.files, "us"

    def stat_again(self):
        name = self.path("large")
        for _ in range(self.requests):
            os.stat(name)
        return self.requests, "us"

    def unpack(self):
        """What tar does: create, write, and set the mode and the time of each file."""
        os.mkdir(self.path("tree"))
        subprocess.run(["tar", "-xf", self.archive, "-C", self.path("tree")], check=True)
        return self.files, "us"

    def search(self):
        """What grep does: list everything, and read every file."""
        found = subprocess.run(["grep", "-rc", "include", self.path("tree")], check=False, capture_output=True)
        if len(found.stdout.splitlines()) != self.files:
            raise OSError("grep has not seen all files")
        return self.files, "us"

    def remove(self):
        for name in self.small_files():
            os.unlink(name)
        return self.files, "us"

    # The same work again after a pause. Each has files of its own, as one would refresh what the next needs.

    def quietly(self, *command):
        """As a user without settings: this process may still have the home directory of root."""
        environment = dict(os.environ, HOME=self.directory, GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_NOSYSTEM="1")
        subprocess.run(command, check=True, cwd=self.path("again"), env=environment, stdout=subprocess.DEVNULL)

    def make_again(self):
        """Files for the tests that repeat something."""
        os.mkdir(self.path("again"))
        for tree in ("listed", "read", "git", "make"):
            for index in range(10):
                os.makedirs(self.path("again", tree, f"d{index}"))
            for index in range(self.files):
                with open(self.path("again", tree, f"d{index % 10}", f"f{index}"), "wb", buffering=0) as file:
                    file.write(b"text of a file\n" * 256)
        with open(self.path("again", "make", "Makefile"), "w", encoding="ascii") as file:
            sources = [f"d{index % 10}/f{index}" for index in range(self.files)]
            objects = " ".join(f"{name}.o" for name in sources)
            print(f"all: {objects}\n{objects}: %.o: %\n\tcp $< $@", file=file)
        self.quietly("make", "-rs", "-C", "make")
        time.sleep(1.1)  # git reads files again that are as new as its index
        self.quietly("git", "-C", "git", "init", "-q")
        self.quietly("git", "-C", "git", "add", ".")

    def before_again(self):
        """Have the client learn everything, and then wait."""
        for test in (self.again_list, self.again_read, self.again_git, self.again_missing, self.again_make):
            test()
        time.sleep(self.pause)

    def again_list(self):
        found = 0
        for directory, _, names in os.walk(self.path("again", "listed")):
            for name in names:
                os.stat(os.path.join(directory, name))
                found += 1
        if found != self.files:
            raise OSError(f"{found} files")
        return self.files, "us"

    def again_read(self):
        for index in range(self.files):
            with open(self.path("again", "read", f"d{index % 10}", f"f{index}"), "rb", buffering=0) as file:
                if len(file.read(8192)) != 15 * 256:
                    raise OSError("short read")
        return self.files, "us"

    def again_git(self):
        self.quietly("git", "-C", "git", "--no-optional-locks", "status")
        return self.files, "us"

    def again_missing(self):
        """What a compiler does: look for headers in directories that do not have them."""
        for index in range(self.files):
            if os.path.exists(self.path("again", f"missing{index}")):
                raise OSError("a file that should not exist")
        return self.files, "us"

    def again_make(self):
        self.quietly("make", "-rs", "-C", "make")
        return self.files, "us"


# In this order, as later ones need the files of earlier ones. True: with nothing in the client's memory
SEQUENCE = [("write", True), ("read", True), ("write_4", True), ("read_4", True), ("random_1", True),
            ("random_16", True), ("stat_again", False), ("create", True), ("open_read", True), ("list_all", True),
            ("remove", True), ("unpack", True), ("search", True), ("again_list", False), ("again_read", False),
            ("again_git", False), ("again_missing", False), ("again_make", False)]


def pack(archive, count):
    """Make an archive of the kernel's headers, which are small files in some directories."""
    names = []
    for directory, _, files in os.walk("/usr/include/linux"):
        names += [os.path.join(directory, name) for name in files]
    if len(names) < count:
        sys.exit(f"/usr/include/linux has only {len(names)} files")
    subprocess.run(["tar", "-cf", archive, "-C", "/", "-T", "-"], check=True, text=True,
                   input="\n".join(name[1:] for name in sorted(names)[:count]))


def convert(amount, unit, seconds):
    if unit == "MB/s":
        return amount * BLOCK / 1e6 / seconds
    return amount / seconds if unit == "/s" else seconds / amount * 1e6


def main():
    parser = argparse.ArgumentParser(description="Measure a network file system")
    parser.add_argument("directory", help="where the user can write, below the mount point")
    parser.add_argument("--mount", required=True, help="command that mounts")
    parser.add_argument("--unmount", required=True, help="command that unmounts")
    parser.add_argument("--server", default="", help="command that starts a shell on the server, as root")
    parser.add_argument("--cold", action="store_true", help="empty the memory of the server before each test")
    parser.add_argument("--user", type=int, required=True, help="user id that uses the files")
    parser.add_argument("--size", type=int, default=256, help="MiB in large files")
    parser.add_argument("--files", type=int, default=1000, help="number of small files")
    parser.add_argument("--requests", type=int, default=2000, help="number of small requests")
    parser.add_argument("--pause", type=float, default=35,
                        help="seconds before work is repeated. NFS remembers files for 3 to 60, directories from 30")
    parser.add_argument("--only", default="",
                        help="tests, separated by commas. Those that begin with again run only if named")
    parser.add_argument("--label", default="", help="text before each result")
    options = parser.parse_args()
    directory = os.path.join(options.directory, "speed-test")
    tests = Tests(directory, options.size, options.files, options.requests, options.pause)
    archive = tempfile.NamedTemporaryFile(suffix=".tar")
    pack(archive.name, options.files)
    os.chmod(archive.name, 0o644)
    tests.archive = archive.name
    chosen = options.only.split(",") if options.only else [name for name, _ in SEQUENCE if not name.startswith("again")]

    def run(command):
        if subprocess.run(command, shell=True, check=False, timeout=60).returncode:
            sys.exit(f"failed: {command}")

    def unmount():
        """Try again for a while, as a desktop may look at what was mounted, which keeps it busy."""
        for _ in range(20):
            if not subprocess.run(options.unmount, shell=True, check=False, timeout=60).returncode:
                return
            time.sleep(0.25)
        sys.exit(f"failed: {options.unmount}")

    def as_user(work):
        def child(_):
            os.setgroups([])
            os.setgid(options.user)
            os.setuid(options.user)
            work()
        in_parallel(1, child)

    server = Shell(options.server or "sh")
    run(options.mount)
    repeats = any(name.startswith("again") for name in chosen)
    try:
        as_user(lambda: os.mkdir(directory))
        for name, fresh in SEQUENCE:
            if name not in chosen:
                continue
            if fresh:
                unmount()
                run(options.mount)
            if repeats and name.startswith("again"):
                repeats = False
                as_user(tests.make_again)
                unmount()  # So that the client remembers what it has read, and not what it has written
                run(options.mount)
                as_user(tests.before_again)
            elif options.cold:
                server.empty_memory()

            def measure(test=getattr(tests, name), name=name):
                busy, start = processor_seconds(), time.perf_counter()
                amount, unit = test()
                seconds = time.perf_counter() - start
                busy = processor_seconds() - busy
                print(f"{options.label}{name} {convert(amount, unit, seconds):.1f} {unit} busy {busy / seconds:.2f}",
                      end="", flush=True)

            start, busy_before = server.busy()
            as_user(measure)
            end, busy_after = server.busy()
            print(f" server {(busy_after - busy_before) / (end - start):.2f}" if options.server else "", flush=True)
    finally:
        as_user(lambda: shutil.rmtree(directory, ignore_errors=True))
        unmount()


if __name__ == "__main__":
    main()
