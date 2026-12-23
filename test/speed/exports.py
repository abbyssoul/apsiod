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
"""Tell the NFS server of the kernel which directory everyone may use: a tiny exportfs and mountd, for measurements.

The kernel asks, and this answers. It is for measurements on machines without NFS tools. It lets in
every client, or only the one with the given address, whose root is then nobody here.

  exports.py <directory> [async] [client=<address>]
"""

import os
import select
import sys

EXPIRY = 2**31 - 1
# Without subtree checks, as is the default of exportfs, and with a fixed id as the root of NFSv4
FLAGS = 0x0400 | 0x2000 | 0x0002
ROOT_SQUASH = 0x0004
ASYNC = 0x0010
FSID_NUM = "1"


def answer(cache, words, directory, flags, client):
    if cache == "auth.unix.ip":
        known = client in ("", words[1].removeprefix("::ffff:"))
        return f"{words[0]} {words[1]} {EXPIRY}{' everyone' if known else ''}\n"
    if cache == "nfsd.fh":
        known = words[1] == FSID_NUM
        return f"{words[0]} {words[1]} {words[2]} {EXPIRY}{' ' + directory if known else ''}\n"
    known = words[1] == directory
    return f"{words[0]} {words[1]} {EXPIRY}{f' {flags} 65534 65534 0' if known else ''}\n"


def main():
    directory = sys.argv[1]
    flags = FLAGS | (ASYNC if "async" in sys.argv[2:] else 0)
    client = "".join(word.removeprefix("client=") for word in sys.argv[2:] if word.startswith("client="))
    if client:
        flags |= ROOT_SQUASH
    poll = select.poll()
    channels = {}
    for cache in ("auth.unix.ip", "nfsd.fh", "nfsd.export"):
        channel = os.open(f"/proc/net/rpc/{cache}/channel", os.O_RDWR)
        channels[channel] = cache
        poll.register(channel, select.POLLIN)
    print("ready", flush=True)
    while True:
        for channel, _ in poll.poll():
            question = os.read(channel, 8192).decode().split()
            if question:
                os.write(channel, answer(channels[channel], question, directory, flags, client).encode())


if __name__ == "__main__":
    main()
