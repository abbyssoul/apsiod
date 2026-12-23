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
"""Do the TLS handshakes of the kernel's NFS client and server: a tiny tlshd, for measurements.

The kernel passes a socket, this does the handshake with certificates on both sides, gives the keys to the kernel and
returns the socket. All data is then encrypted by the kernel, as with the real tlshd.

  handshakes.py <certificate> <key> <authorities>
"""

import os
import socket
import ssl
import struct
import sys
import threading
import time

GENERIC, GENL_ID_CTRL, CTRL_CMD_GETFAMILY = 16, 16, 3
SOL_NETLINK, NETLINK_ADD_MEMBERSHIP = 270, 1
READY, ACCEPT, DONE = 1, 2, 3
HANDLER_TLSHD, SERVER_HELLO = 1, 2


def attribute(kind, data):
    size = 4 + len(data)
    return struct.pack("=HH", size, kind) + data + bytes(-size % 4)


def attributes(data):
    result = {}
    while len(data) >= 4:
        size, kind = struct.unpack_from("=HH", data)
        result[kind & 0x3fff] = data[4:size]
        data = data[(size + 3) & ~3:]
    return result


def number(value):
    return struct.unpack("=I", value)[0]


class Netlink:
    def __init__(self):
        self.socket = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, GENERIC)
        self.socket.bind((0, 0))

    def call(self, family, command, body):
        """Send a request and return the attributes of the reply."""
        header = struct.pack("=IHHII", 20 + len(body), family, 1 | 4, 1, 0)
        self.socket.send(header + struct.pack("=BBH", command, 1, 0) + body)
        reply = {}
        while True:
            data = self.socket.recv(65536)
            while data:
                size, kind = struct.unpack_from("=IH", data)
                if kind == 2:
                    error = struct.unpack_from("=i", data, 16)[0]
                    if error:
                        raise OSError(-error, os.strerror(-error))
                    return reply
                reply = attributes(data[20:size])
                data = data[(size + 3) & ~3:]


def shake_hands(connection, server, files):
    certificate, key, authorities = files
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if server else ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.check_hostname = False
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_cert_chain(certificate, key)
    context.load_verify_locations(authorities)
    context.set_alpn_protocols(["sunrpc"])
    context.options |= ssl.OP_ENABLE_KTLS
    if server:
        context.num_tickets = 0
    connection.settimeout(None)
    # Without the end of the TLS session that closing it would send: the kernel goes on with it
    context.wrap_socket(connection, server_side=server).detach()


def serve(family, files):
    netlink = Netlink()
    try:
        request = netlink.call(family, ACCEPT, attribute(2, struct.pack("=I", HANDLER_TLSHD)))
    except BlockingIOError:
        return
    if 1 not in request:
        return
    descriptor = number(request[1])
    connection = socket.socket(fileno=os.dup(descriptor))
    status, start = 0, time.perf_counter()
    try:
        shake_hands(connection, number(request[3]) == SERVER_HELLO, files)
    except (OSError, ssl.SSLError) as error:
        print("handshake failed:", error, file=sys.stderr, flush=True)
        status = 13
    body = attribute(1, struct.pack("=I", status)) + attribute(2, struct.pack("=I", descriptor))
    if not status:
        body += attribute(3, struct.pack("=I", 1))
    netlink.call(family, DONE, body)
    print(f"handshake: {time.time():.3f}, took {(time.perf_counter() - start) * 1000:.1f} ms", flush=True)
    os.close(descriptor)


def main():
    events = Netlink()
    family = events.call(GENL_ID_CTRL, CTRL_CMD_GETFAMILY, attribute(2, b"handshake\0"))
    groups = [attributes(group) for group in attributes(family[7]).values()]
    group = next(number(group[2]) for group in groups if group[1] == b"tlshd\0")
    events.socket.setsockopt(SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, group)
    print("ready", flush=True)
    while True:
        events.socket.recv(65536)
        threading.Thread(target=serve, args=(struct.unpack("=H", family[1])[0], sys.argv[1:4])).start()


if __name__ == "__main__":
    main()
