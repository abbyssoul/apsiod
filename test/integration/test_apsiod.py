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
"""End-to-end tests of apsiod: the real daemon, with clients over TLS and Unix sockets.

  APSIOD=path     the daemon to test. Required.
  MOUNT_9PS=path  mount.9ps, a separate project, to test with it. Root is needed to mount: the daemon then runs as an
                  ordinary user.

It needs the openssl command, to make certificates for each run.
"""

import concurrent.futures
import contextlib
import hashlib
import http.server
import json
import os
import pwd
import re
import shutil
import signal
import socket
import ssl
import stat
import struct
import subprocess
import tempfile
import threading
import time
import unittest

DAEMON = os.path.abspath(os.environ["APSIOD"])
MOUNT_9PS = os.environ.get("MOUNT_9PS")
IS_ROOT = os.getuid() == 0

# The daemon refuses to run as root, so tests that are run by root need somebody else.
USER = (next(a for a in pwd.getpwall() if 1000 <= a.pw_uid < 60000) if IS_ROOT else pwd.getpwuid(os.getuid()))

NOFID = 0xFFFFFFFF
DEADLINE = 15


def as_user():
    """How to run a process as the user whose files are served."""
    return {"user": USER.pw_uid, "group": USER.pw_gid, "extra_groups": []} if IS_ROOT else {}


class Certificates:
    """Authorities for servers and for users, and what they issued."""

    def __init__(self, directory):
        self.directory = directory
        for name in ("servers", "users"):
            self.openssl("req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                         "-days", "2", "-subj", f"/CN={name}", "-addext",
                         "keyUsage=critical,keyCertSign,cRLSign", "-keyout", self[f"{name}.key"],
                         "-out", self[f"{name}.crt"])
        self.issue("server", "servers", "DNS:localhost,IP:127.0.0.1,IP:::1", "serverAuth")
        self.issue("user", "users", f"email:{USER.pw_name}@example.org", "clientAuth")
        self.issue("guest", "users", "email:somebody-else@example.org", "clientAuth")
        self.issue("other", "users", "email:nobody@example.org", "clientAuth")
        self.issue("stranger", "users", f"email:{USER.pw_name}@example.com", "clientAuth")
        self.issue("foreign", "servers", f"email:{USER.pw_name}@example.org", "clientAuth")
        self.issue("renewed", "users", f"email:{USER.pw_name}@example.org", "clientAuth")

    def __getitem__(self, name):
        return os.path.join(self.directory, name)

    @staticmethod
    def openssl(*arguments):
        subprocess.run(["openssl", *arguments], check=True, capture_output=True)

    def issue(self, name, authority, subject, usage):
        with open(self["extensions"], "w", encoding="ascii") as file:
            file.write(f"subjectAltName={subject}\nextendedKeyUsage={usage}\n")
        self.openssl("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-subj", f"/CN={name}",
                     "-keyout", self[f"{name}.key"], "-out", self["request"])
        self.openssl("x509", "-req", "-in", self["request"], "-days", "2", "-CA", self[f"{authority}.crt"],
                     "-CAkey", self[f"{authority}.key"], "-CAcreateserial", "-extfile", self["extensions"],
                     "-out", self[f"{name}.crt"])

    def renew(self, name, seconds):
        """Issue another certificate for the key of a user, which expires so soon. 'openssl x509' only knows days."""
        with open(self["renew.conf"], "w", encoding="ascii") as file:
            file.write(f"[ca]\ndefault_ca=x\n[x]\ndatabase={self['issued']}\nnew_certs_dir={self.directory}\n"
                       "rand_serial=yes\nunique_subject=no\ndefault_md=sha256\npolicy=p\n[p]\ncommonName=supplied\n")
        with open(self["issued"], "w", encoding="ascii"):
            pass
        with open(self["extensions"], "w", encoding="ascii") as file:
            file.write(f"subjectAltName=email:{USER.pw_name}@example.org\nextendedKeyUsage=clientAuth\n")
        self.openssl("req", "-new", "-key", self[f"{name}.key"], "-subj", f"/CN={name}", "-out", self["request"])
        now = time.time()
        begin, end = (time.strftime("%Y%m%d%H%M%SZ", time.gmtime(at)) for at in (now - 3600, now + seconds))
        made = self[f"{name}.new"]
        self.openssl("ca", "-config", self["renew.conf"], "-batch", "-notext", "-cert", self["users.crt"],
                     "-keyfile", self["users.key"], "-in", self["request"], "-startdate", begin, "-enddate", end,
                     "-extfile", self["extensions"], "-out", made)
        os.replace(made, self[f"{name}.crt"])

    def revocation_list(self, path, *revoked):
        """Write the list of certificates of users that are not valid any more."""
        with open(self["ca.conf"], "w", encoding="ascii") as file:
            file.write(f"[ca]\ndefault_ca=x\n[x]\ndatabase={self['index']}\ncrlnumber={self['number']}\n"
                       "default_md=sha256\ndefault_crl_days=2\n")
        with open(self["index"], "w", encoding="ascii"):
            pass
        with open(self["number"], "w", encoding="ascii") as file:
            file.write("01\n")
        authority = ("-config", self["ca.conf"], "-cert", self["users.crt"], "-keyfile", self["users.key"])
        for name in revoked:
            self.openssl("ca", *authority, "-revoke", self[f"{name}.crt"])
        self.openssl("ca", *authority, "-gencrl", "-out", path)
        os.chmod(path, 0o644)


class RemoteError(Exception):
    pass


class Client:
    """As much of a 9P2000 client as the tests need."""

    def __init__(self, connection):
        self.connection = connection
        self.connection.settimeout(DEADLINE)
        self.tag = 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.connection.close()

    @staticmethod
    def text(value):
        data = value.encode()
        return struct.pack("<H", len(data)) + data

    def receive(self, size):
        data = b""
        while len(data) < size:
            part = self.connection.recv(size - len(data))
            if not part:
                raise EOFError
            data += part
        return data

    def call(self, kind, body):
        self.tag = 0xFFFF if kind == 100 else 1
        self.connection.sendall(struct.pack("<IBH", 7 + len(body), kind, self.tag) + body)
        size, reply, tag = struct.unpack("<IBH", self.receive(7))
        payload = self.receive(size - 7)
        if reply == 107:
            raise RemoteError(payload[2:].decode())
        assert (reply, tag) == (kind + 1, self.tag), (reply, tag)
        return payload

    def version(self, size=65536):
        return self.call(100, struct.pack("<I", size) + self.text("9P2000"))

    def attach(self, tree, user=USER.pw_name):
        return self.call(104, struct.pack("<II", 0, NOFID) + self.text(user) + self.text(tree))

    def walk(self, fid, *names):
        body = struct.pack("<IIH", 0, fid, len(names)) + b"".join(self.text(name) for name in names)
        reply = self.call(110, body)
        if struct.unpack_from("<H", reply)[0] != len(names):
            raise RemoteError("not found")

    def open(self, fid, mode=0):
        self.call(112, struct.pack("<IB", fid, mode))

    def create(self, fid, name, permissions=0o644):
        self.call(114, struct.pack("<I", fid) + self.text(name) + struct.pack("<IB", permissions, 2))

    def read(self, fid, size=60000, offset=0):
        return self.call(116, struct.pack("<IQI", fid, offset, size))[4:]

    def write(self, fid, data):
        return struct.unpack("<I", self.call(118, struct.pack("<IQI", fid, 0, len(data)) + data))[0]

    def list(self, fid=9):
        """Names in the attached directory."""
        self.walk(fid)
        self.open(fid)
        data, names = self.read(fid), []
        while data:
            size = struct.unpack_from("<H", data)[0] + 2
            length = struct.unpack_from("<H", data, 41)[0]
            names.append(data[43:43 + length].decode())
            data = data[size:]
        return sorted(names)


def setUpModule():
    global CERTIFICATES, KEYS
    KEYS = tempfile.mkdtemp(prefix="apsiod-keys-")
    os.chmod(KEYS, 0o755)
    CERTIFICATES = Certificates(KEYS)
    if IS_ROOT:
        os.chown(CERTIFICATES["server.key"], USER.pw_uid, -1)


def tearDownModule():
    shutil.rmtree(KEYS)


class DaemonTestCase(unittest.TestCase):

    def setUp(self):
        # /run, as the file system of /tmp may be one that can not be shared, such as an overlay
        self.directory = tempfile.mkdtemp(prefix="apsiod-", dir="/run" if IS_ROOT else None)
        self.addCleanup(shutil.rmtree, self.directory)
        self.home = self.path("home")
        os.mkdir(self.home)
        with open(self.path("home/hello"), "w", encoding="ascii") as file:
            file.write("Hello\n")
        for path in (self.directory, self.home, self.path("home/hello")):
            os.chown(path, USER.pw_uid, USER.pw_gid)
        self.port = None
        self.socket = self.path("socket")

    def path(self, name):
        return os.path.join(self.directory, name)

    def tls_settings(self, **changes):
        settings = {
            "listen": "tls:127.0.0.1:0", "share": f"home {self.home}", "auth": "certificate",
            "tls-certificate": CERTIFICATES["server.crt"], "tls-key": CERTIFICATES["server.key"],
            "tls-user-ca": CERTIFICATES["users.crt"], "tls-user-domain": "example.org"}
        settings.update({key.replace("_", "-"): value for key, value in changes.items()})
        return settings

    def local_settings(self, **changes):
        settings = {"listen": f"unix:{self.socket}", "share": f"home {self.home}", "auth": "local"}
        settings.update({key.replace("_", "-"): value for key, value in changes.items()})
        return settings

    def configure(self, settings, name="apsiod.conf"):
        with open(self.path(name), "w", encoding="utf-8") as file:
            for key, value in settings.items():
                file.write(f"{key}: {value}\n")
        os.chmod(self.path(name), 0o644)
        return self.path(name)

    def run_daemon(self, *arguments):
        """Run it until it ends by itself."""
        return subprocess.run([DAEMON, *arguments], capture_output=True, text=True, timeout=DEADLINE, check=False,
                              **as_user())

    def check(self, settings):
        return self.run_daemon("--check", "--config", self.configure(settings))

    def assertRefused(self, settings, reason, code=1):
        """It neither passes a check nor starts."""
        checked = self.check(settings)
        self.assertEqual(code, checked.returncode, checked)
        self.assertIn(reason, checked.stderr)
        started = self.run_daemon("--config", self.path("apsiod.conf"))
        self.assertEqual(code, started.returncode, started)
        self.assertIn(reason, started.stderr)

    def start(self, settings, name="apsiod.conf", inherited=None, stderr=None, environment=None):
        """Start it, and wait until it says that it is ready. It can inherit a socket, as from systemd."""
        settings = dict(settings)
        if settings["listen"].endswith(":0"):  # The daemon does not tell which port it got
            address = settings["listen"][len("tls:"):-len(":0")].strip("[]")
            with socket.create_server((address, 0), family=socket.AF_INET6 if ":" in address else socket.AF_INET,
                                      dualstack_ipv6=address == "::") as probe:
                self.port = probe.getsockname()[1]
            settings["listen"] = settings["listen"][:-1] + str(self.port)

        notify = self.path(f"notify-{name}")
        self.notifications = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(self.notifications.close)
        self.notifications.bind(notify)
        self.notifications.settimeout(DEADLINE)
        os.chmod(notify, 0o666)

        log = open(self.path(f"log-{name}"), "w+", encoding="utf-8")
        self.addCleanup(log.close)
        command = [DAEMON, "--config", self.configure(settings, name)]
        if inherited:
            command = ["sh", "-c", f'LISTEN_PID=$$ LISTEN_FDS=1 exec "$@" 3<&{inherited.fileno()}', "sh", *command]
        daemon = subprocess.Popen(command, stdout=log, stderr=stderr or log,
                                  env={**os.environ, "NOTIFY_SOCKET": notify, **(environment or {})},
                                  pass_fds=[inherited.fileno()] if inherited else [], **as_user())
        daemon.log = log
        self.addCleanup(self.kill, daemon)
        try:
            self.assertEqual(b"READY=1", self.notifications.recv(100))
        except TimeoutError:
            self.fail(f"It did not start: {self.log_of(daemon)}")
        return daemon

    @staticmethod
    def kill(daemon):
        if daemon.poll() is None:
            daemon.kill()
            daemon.wait()

    @staticmethod
    def log_of(daemon):
        with open(daemon.log.name, encoding="utf-8") as file:
            return file.read()

    def wait_for_log(self, daemon, text, count=1):
        end = time.monotonic() + DEADLINE
        while self.log_of(daemon).count(text) < count:
            self.assertLess(time.monotonic(), end, f"No '{text}' in: {self.log_of(daemon)}")
            time.sleep(0.01)

    def stop(self, daemon):
        """Stop it as systemd does. Sanitizers report problems by the exit code."""
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self.log_of(daemon))

    def connect_tls(self, certificate="user", address="127.0.0.1"):
        context = ssl.create_default_context(cafile=CERTIFICATES["servers.crt"])
        if certificate:
            context.load_cert_chain(CERTIFICATES[f"{certificate}.crt"], CERTIFICATES[f"{certificate}.key"])
        plain = socket.create_connection((address, self.port), DEADLINE)
        try:
            client = Client(context.wrap_socket(plain, server_hostname=address))
        except OSError:
            plain.close()
            raise
        try:
            client.version()
        except (OSError, EOFError):
            client.connection.close()
            raise
        return client

    def connect_unix(self):
        connection = socket.socket(socket.AF_UNIX)
        try:
            connection.connect(self.socket)
            client = Client(connection)
            client.version()
        except (OSError, EOFError):
            connection.close()
            raise
        return client


class CommandLineTest(DaemonTestCase):

    def test_version_and_help(self):
        version = self.run_daemon("--version")
        self.assertEqual(0, version.returncode)
        # A pre-release says so, such as 1.0.0-rc1
        self.assertRegex(version.stdout + version.stderr, r"^apsiod \d+\.\d+\.\d+(-[0-9A-Za-z.]+)?\n$")
        usage = self.run_daemon("--help")
        self.assertEqual(0, usage.returncode)
        self.assertIn("--config", usage.stdout + usage.stderr)

    def test_unknown_argument(self):
        for argument in ("--chek", "extra"):
            result = self.run_daemon(argument)
            self.assertEqual(1, result.returncode, argument)
            self.assertIn(argument, result.stderr)

    def test_file_that_can_not_be_read(self):
        self.assertIn("No such file", self.run_daemon("-c", self.path("none")).stderr)
        self.assertIn("Is a directory", self.run_daemon("-c", self.home).stderr)

        with open(self.path("large"), "w", encoding="ascii") as file:
            file.write("#" * 65536)
        result = self.run_daemon("-c", self.path("large"))
        self.assertEqual(78, result.returncode)
        self.assertIn("File too large", result.stderr)


class CheckTest(DaemonTestCase):

    def test_valid(self):
        for settings in (self.tls_settings(), self.local_settings()):
            result = self.check(settings)
            self.assertEqual(0, result.returncode, result)
            self.assertIn("no problems found", result.stdout)
        self.assertFalse(os.path.exists(self.socket))

    def test_mistake_has_a_position(self):
        self.assertRefused(self.local_settings(shares="x"), "apsiod.conf: line 4: 'shares': there is no such setting",
                           code=78)

    def test_directory(self):
        self.assertRefused(self.local_settings(share=f"home {self.path('none')}"), "Can not share")
        self.assertRefused(self.local_settings(share=f"home {self.home}/hello"), "Can not share")

    def test_exposed_key(self):
        key = self.path("server.key")
        shutil.copy(CERTIFICATES["server.key"], key)
        os.chown(key, USER.pw_uid, -1)
        settings = self.tls_settings(tls_key=key)
        os.chmod(key, 0o604)
        self.assertRefused(settings, "is accessible to everybody")
        os.chmod(key, 0o640)
        self.assertEqual(0, self.check(settings).returncode)

    def test_files_of_tls(self):
        self.assertRefused(self.tls_settings(tls_key=self.path("none")), "No such file")
        self.assertRefused(self.tls_settings(tls_key=CERTIFICATES["user.key"]), "Can not listen")
        for setting in ("tls-certificate", "tls-user-ca", "tls-revoked", "tls-pinned-keys"):
            with self.subTest(setting):
                self.assertRefused(self.tls_settings(**{setting: self.path("none")}), "Can not listen")

    def test_beside_a_running_daemon(self):
        daemon = self.start(self.tls_settings())
        result = self.run_daemon("--check", "--config", self.path("apsiod.conf"))
        self.assertEqual(0, result.returncode, result)
        self.stop(daemon)

    @unittest.skipUnless(IS_ROOT, "needs root")
    def test_root(self):
        result = subprocess.run([DAEMON, "--check", "--config", self.configure(self.local_settings())],
                                capture_output=True, text=True, check=False)
        self.assertEqual(1, result.returncode)
        self.assertIn("not as root", result.stderr)


class ServeTest(DaemonTestCase):

    def use(self, client):
        """Do what users do."""
        client.attach("home")
        client.walk(1, "hello")
        client.open(1)
        self.assertEqual(b"Hello\n", client.read(1))
        client.walk(2)
        client.create(2, "new")
        self.assertEqual(4, client.write(2, b"data"))
        with open(self.path("home/new"), "rb") as file:
            self.assertEqual(b"data", file.read())
            self.assertEqual(USER.pw_uid, os.fstat(file.fileno()).st_uid)

    def test_tls(self):
        for listen, address in (("tls:127.0.0.1:0", "127.0.0.1"), ("tls:[::1]:0", "::1"), ("tls:[::]:0", "::1")):
            with self.subTest(listen):
                daemon = self.start(self.tls_settings(listen=listen), re.sub(r"\W", "", listen))
                with self.connect_tls(address=address) as client:
                    self.use(client)
                self.stop(daemon)
                os.unlink(self.path("home/new"))

    def test_unix(self):
        daemon = self.start(self.local_settings())
        with self.connect_unix() as client:
            self.use(client)
        self.stop(daemon)
        self.assertFalse(os.path.exists(self.socket))

    def test_shares(self):
        os.mkdir(self.path("with space"))
        os.chown(self.path("with space"), USER.pw_uid, -1)
        settings = self.local_settings()
        settings["share"] += f"\nshare: other {self.path('with space')}"
        self.start(settings)
        with self.connect_unix() as client:
            client.attach("")
            self.assertEqual(["home", "other"], client.list())
            client.walk(1)
            self.assertRaises(RemoteError, client.create, 1, "new")
        with self.connect_unix() as client:
            client.attach("other")
            self.assertEqual([], client.list())
        with self.connect_unix() as client:
            self.assertRaises((RemoteError, EOFError), client.attach, "nothing")

    def test_others_are_denied(self):
        daemon = self.start(self.tls_settings())
        for certificate in ("guest", "stranger", "foreign", None):
            with self.subTest(certificate):
                with self.assertRaises((OSError, EOFError, RemoteError)):
                    with self.connect_tls(certificate) as client:
                        client.attach("home")
        with self.connect_tls("guest") as client:  # Its certificate is valid, but the name is not
            self.assertRaises((RemoteError, EOFError), client.attach, "home", "somebody-else")
        for tree in ("home", ""):  # This one has an account here, but it is not the one that is served
            with self.connect_tls("other") as client:
                self.assertRaises((RemoteError, EOFError), client.attach, tree, "nobody")
        self.wait_for_log(daemon, "Attach denied", 3)
        with self.connect_tls() as client:
            self.assertRaises((RemoteError, EOFError), client.attach, "home", "root")
        with self.connect_tls() as client:
            client.attach("home")

    def test_pinned_key(self):
        key = subprocess.run(["openssl", "x509", "-in", CERTIFICATES["foreign.crt"], "-noout", "-pubkey"], check=True,
                             capture_output=True).stdout
        der = subprocess.run(["openssl", "pkey", "-pubin", "-outform", "DER"], input=key, check=True,
                             capture_output=True).stdout
        with open(self.path("pins"), "w", encoding="ascii") as file:
            file.write(f"{hashlib.sha256(der).hexdigest()} {USER.pw_name}\n")
        settings = self.tls_settings(tls_pinned_keys=self.path("pins"))
        del settings["tls-user-ca"], settings["tls-user-domain"]
        self.start(settings)
        with self.connect_tls("foreign") as client:
            client.attach("home")
        self.assertRaises((OSError, EOFError), self.connect_tls, "user")

    @unittest.skipUnless(IS_ROOT, "needs root")
    def test_local_users(self):
        self.start(self.local_settings())
        with self.connect_unix() as client:  # Root may act for the user, but not for itself
            client.attach("home")
        for name in ("root", "nobody"):
            with self.connect_unix() as client:
                self.assertRaises((RemoteError, EOFError), client.attach, "home", name)

        os.chmod(self.socket, 0o777)
        os.chmod(self.directory, 0o755)
        os.seteuid(pwd.getpwnam("nobody").pw_uid)
        try:
            with self.connect_unix() as client:
                self.assertRaises((RemoteError, EOFError), client.attach, "home")
        finally:
            os.seteuid(0)

    def test_max_clients(self):
        daemon = self.start(self.local_settings(max_clients=2))
        with self.connect_unix(), self.connect_unix():
            with self.assertRaises((OSError, EOFError)):
                self.connect_unix()
        self.wait_for_log(daemon, "Client disconnected", 2)
        with self.connect_unix() as client:
            client.attach("home")

    def test_max_clients_needs_files(self):
        """Each client takes a file descriptor, so more clients than those could never connect."""
        config = self.configure(self.local_settings(max_clients=100000))
        self.assertEqual(0, self.run_daemon("--check", "--config", config).returncode)  # It may run with other limits
        started = subprocess.run(["sh", "-c", 'ulimit -n 4096; exec "$@"', "sh", DAEMON, "--config", config],
                                 capture_output=True, text=True, timeout=DEADLINE, check=False, **as_user())
        self.assertEqual(1, started.returncode, started)
        self.assertIn("There can not be 100000 clients with only 4096 open files", started.stderr)

    def test_newest_clients_go_without_memory(self):
        """No computer has as much memory left as is asked for here, so there always is too little."""
        daemon = self.start(self.local_settings(max_clients=200, reserve_mib=1048576))
        with self.connect_unix() as first:
            first.attach("home")
            others = []
            for _ in range(99):
                try:
                    others.append(self.connect_unix())
                except OSError:  # Closed already
                    pass
            self.wait_for_log(daemon, "64 clients are")
            self.wait_for_log(daemon, "accepting clients again")  # So few are not the reason
            time.sleep(0.3)
            first.walk(1, "hello")
            first.open(1)
            self.assertEqual(b"Hello\n", first.read(1))
            for other in others:  # With more than 64 clients, the late one could be closed again
                other.__exit__(None, None, None)
            self.wait_for_log(daemon, "Clients now: 1\n")
            with self.connect_unix() as late:
                self.use(late)
            self.assertIn("no more clients than", self.log_of(daemon))
        self.stop(daemon)

    def test_reload(self):
        revoked = self.path("revoked")
        CERTIFICATES.revocation_list(revoked)
        daemon = self.start(self.tls_settings(tls_revoked=revoked))
        with self.connect_tls() as client:
            client.attach("home")
            CERTIFICATES.revocation_list(revoked, "guest")
            daemon.send_signal(signal.SIGHUP)
            self.wait_for_log(daemon, "Certificates were read again")
            client.walk(1, "hello")

            CERTIFICATES.revocation_list(revoked, "user")
            daemon.send_signal(signal.SIGHUP)
            self.wait_for_log(daemon, "Certificates were read again", 2)
            self.assertRaises((OSError, EOFError), client.walk, 2, "hello")
        self.assertRaises((OSError, EOFError), self.connect_tls)

        CERTIFICATES.revocation_list(revoked)
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "Certificates were read again", 3)
        self.connect_tls().connection.close()

        with open(revoked, "w", encoding="ascii") as file:
            file.write("damaged")
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "Certificates were NOT read again")
        self.connect_tls().connection.close()
        self.stop(daemon)

    def test_reload_with_exposed_key(self):
        key = self.path("server.key")
        shutil.copy(CERTIFICATES["server.key"], key)
        os.chown(key, USER.pw_uid, -1)
        os.chmod(key, 0o600)
        daemon = self.start(self.tls_settings(tls_key=key))
        os.chmod(key, 0o644)
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "Certificates were NOT read again")
        self.connect_tls().connection.close()
        self.stop(daemon)

    def test_reload_without_tls(self):
        daemon = self.start(self.local_settings())
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "read again")
        self.connect_unix().connection.close()

    def test_signals_while_it_starts(self):
        """They wait until it serves, and never end it. A pipe as the configuration holds up the start."""
        ordinary = self.configure(self.local_settings(), "ordinary.conf")
        pipe = self.path("pipe.conf")
        os.mkfifo(pipe)
        os.chmod(pipe, 0o644)
        with open(self.path("log-pipe"), "w+", encoding="utf-8") as log:
            daemon = subprocess.Popen([DAEMON, "--config", pipe], stdout=log, stderr=log, **as_user())
            daemon.log = log
            self.addCleanup(self.kill, daemon)
            with open(ordinary, "rb") as source, open(pipe, "wb") as settings:  # Waits until the daemon reads
                daemon.send_signal(signal.SIGHUP)
                time.sleep(0.1)
                self.assertIsNone(daemon.poll())
                settings.write(source.read())
            self.wait_for_log(daemon, "read again")
            self.connect_unix().connection.close()
            self.stop(daemon)

    @staticmethod
    def count_threads(daemon):
        return len(os.listdir(f"/proc/{daemon.pid}/task"))

    def test_threads(self):
        """The settings decide how many there are, besides the one that serves, that of the log and that for signals."""
        for changes, count in (({}, 16), ({"file_threads": 0}, 0), ({"file_threads": 2, "send_threads": 3}, 5)):
            with self.subTest(changes):
                daemon = self.start(self.local_settings(**changes), f"threads-{count}")
                self.assertEqual(3 + count, self.count_threads(daemon))
                with self.connect_unix() as client:
                    client.attach("home")
                self.stop(daemon)

    def large_file(self):
        data = os.urandom(3 * 1024 * 1024)
        with open(self.path("home/large"), "wb") as file:
            file.write(data)
        os.chmod(self.path("home/large"), 0o644)
        return data

    def test_large_reads(self):
        """With and without threads to send, over both kinds of endpoints."""
        data = self.large_file()
        part = 1024 * 1024
        for kind, threads in ((k, t) for k in ("tls", "unix") for t in (0, 3)):
            with self.subTest(kind, threads=threads):
                settings = self.tls_settings if kind == "tls" else self.local_settings
                connect = self.connect_tls if kind == "tls" else self.connect_unix
                daemon = self.start(settings(send_threads=threads), f"large-{kind}-{threads}")

                def read_all():
                    with connect() as client:
                        client.version(part + 24)
                        client.attach("home")
                        client.walk(1, "large")
                        client.open(1)
                        received = b""
                        while more := client.read(1, part, len(received)):  # A response can have less than asked for
                            received += more
                        return received

                with concurrent.futures.ThreadPoolExecutor(8) as readers:
                    for result in [readers.submit(read_all) for _ in range(16)]:
                        self.assertTrue(data == result.result())
                self.stop(daemon)

    def test_clients_that_vanish(self):
        """Clients that leave in the middle of large responses harm nobody else."""
        data = self.large_file()
        part = 1024 * 1024
        for kind in ("tls", "unix"):
            with self.subTest(kind):
                settings = self.tls_settings if kind == "tls" else self.local_settings
                connect = self.connect_tls if kind == "tls" else self.connect_unix
                daemon = self.start(settings(send_threads=3), f"vanish-{kind}")
                descriptors = len(os.listdir(f"/proc/{daemon.pid}/fd")) if not IS_ROOT else None

                def leave(number):
                    client = connect()
                    client.version(part + 24)
                    client.attach("home")
                    client.walk(1, "large")
                    client.open(1)
                    for tag in range(4):
                        body = struct.pack("<IQI", 1, tag % 3 * part, part)
                        client.connection.sendall(struct.pack("<IBH", 7 + len(body), 116, tag) + body)
                    client.receive(1 + number * 40000)
                    client.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    client.connection.close()

                with concurrent.futures.ThreadPoolExecutor(8) as clients:
                    list(clients.map(leave, range(48)))
                self.wait_for_log(daemon, "Client disconnected", 48)
                with connect() as client:
                    client.version(part + 24)
                    client.attach("home")
                    client.walk(1, "large")
                    client.open(1)
                    received = client.read(1, part, part)
                    self.assertLess(part // 2, len(received))
                    self.assertTrue(data[part:part + len(received)] == received)
                self.wait_for_log(daemon, "Client disconnected", 49)
                if descriptors is not None:  # It keeps pipes to use them again, and one for the file
                    links = []
                    for descriptor in os.listdir(f"/proc/{daemon.pid}/fd"):
                        with contextlib.suppress(FileNotFoundError):  # Closed since it was listed
                            links.append(os.readlink(f"/proc/{daemon.pid}/fd/{descriptor}"))
                    pipes = sum(link.startswith("pipe:") for link in links)
                    self.assertGreaterEqual(descriptors + 1 + pipes, len(links))
                self.stop(daemon)

    def test_stops_with_clients(self):
        for number in (signal.SIGTERM, signal.SIGINT):
            with self.subTest(number):
                daemon = self.start(self.local_settings(), str(int(number)))
                with self.connect_unix() as client:
                    client.attach("home")
                    daemon.send_signal(number)
                    self.assertEqual(0, daemon.wait(DEADLINE), self.log_of(daemon))
                    self.assertRaises((EOFError, OSError), client.walk, 1)
                self.assertEqual(b"STOPPING=1", self.notifications.recv(100))


class GatewayTest(DaemonTestCase):
    """The gateway and the daemon of a user. Here both run as the same user: see test/vm for several."""

    def setUp(self):
        super().setUp()
        self.sockets = self.path("users")
        os.mkdir(self.sockets)
        self.socket = os.path.join(self.sockets, USER.pw_name)
        self.listening = socket.socket(socket.AF_UNIX)
        self.addCleanup(self.listening.close)
        self.listening.bind(self.socket)
        self.listening.listen()
        os.chmod(self.socket, 0o777)

    def user_settings(self, **changes):
        return self.local_settings(**{"listen": "systemd", "auth": "gateway", "gateway_user": USER.pw_name, **changes})

    def gateway_settings(self, **changes):
        settings = self.tls_settings(forward=self.sockets, **changes)
        del settings["share"]
        return settings

    def test_user(self):
        user = self.start(self.user_settings(), "user", self.listening)
        gateway = self.start(self.gateway_settings(), "gateway")
        with self.connect_tls() as client:
            client.attach("home")
            client.walk(1, "hello")
            client.open(1)
            self.assertEqual(b"Hello\n", client.read(1))
        with self.connect_tls() as client:
            self.assertRaises((RemoteError, EOFError), client.attach, "home", "nobody")
        for certificate in ("other", "guest", "stranger", "foreign", None):
            with self.subTest(certificate):
                self.assertRaises((OSError, EOFError), self.connect_tls, certificate)
        self.wait_for_log(gateway, "user 'nobody' has no server")
        self.wait_for_log(gateway, "was handed over")
        self.stop(user)
        self.assertTrue(os.path.exists(self.socket))
        self.stop(gateway)

    def test_places_are_for_all_users(self):
        """One user can have a quarter of them, and whoever has no certificate has none."""
        self.start(self.user_settings(), "user", self.listening)
        gateway = self.start(self.gateway_settings(max_clients=8), "gateway")
        for _ in range(16):
            stranger = socket.create_connection(("127.0.0.1", self.port))
            self.addCleanup(stranger.close)
        with self.connect_tls() as first, self.connect_tls() as second:
            first.attach("home")
            second.attach("home")
            with self.assertRaises((OSError, EOFError)):
                with self.connect_tls() as third:
                    third.attach("home")
            self.wait_for_log(gateway, f"user '{USER.pw_name}' has too many")

    def test_daemon_of_the_user_restarts(self):
        user = self.start(self.user_settings(), "user", self.listening)
        self.start(self.gateway_settings(), "gateway")
        with self.connect_tls() as client:
            client.attach("home")
            self.stop(user)
            self.assertRaises((OSError, EOFError), client.walk, 1)
        self.start(self.user_settings(), "again", self.listening)
        with self.connect_tls() as client:
            client.attach("home")

    def test_revoked_user(self):
        revoked = self.path("revoked")
        CERTIFICATES.revocation_list(revoked)
        self.start(self.user_settings(), "user", self.listening)
        gateway = self.start(self.gateway_settings(tls_revoked=revoked), "gateway")
        with self.connect_tls() as client:
            client.attach("home")
            CERTIFICATES.revocation_list(revoked, "user")
            gateway.send_signal(signal.SIGHUP)
            self.wait_for_log(gateway, "Certificates were read again")
            self.assertRaises((OSError, EOFError), client.walk, 1)
        self.assertRaises((OSError, EOFError), self.connect_tls)

    def test_only_the_gateway_is_trusted(self):
        self.start(self.user_settings(gateway_user="nobody") if not IS_ROOT else self.user_settings(), "user",
                   self.listening)
        with self.connect_unix() as client:  # Neither the user, nor root
            self.assertRaises((RemoteError, EOFError), client.attach, "home")

    @unittest.skipIf(IS_ROOT, "the home directory may be on a file system that can not be shared")
    def test_home(self):
        self.start(self.user_settings(share="home ~"), "user", self.listening)
        self.start(self.gateway_settings(), "gateway")
        with self.connect_tls() as client:
            client.attach("home")
            self.assertTrue(set(os.listdir(USER.pw_dir)).intersection(client.list()))

    def test_check(self):
        for settings in (self.user_settings(), self.gateway_settings()):
            result = self.check(settings)
            self.assertEqual(0, result.returncode, result)
        self.assertRefused(self.user_settings(gateway_user="no-such-user"), "has no account")

    def test_socket_has_to_be_passed(self):
        result = self.run_daemon("--config", self.configure(self.user_settings()))
        self.assertEqual(1, result.returncode)
        self.assertIn("systemd has to pass one socket", result.stderr)


class GatewayWithoutKernelTest(GatewayTest):
    """The same, but the kernel is not to encrypt. Connections are handed over all the same."""

    def gateway_settings(self, **changes):
        return super().gateway_settings(tls_kernel="no", **changes)


class LogTest(DaemonTestCase):
    """What a daemon does whose log somebody reads, or not."""

    def setUp(self):
        super().setUp()
        self.reader, self.writer = socket.socketpair()  # journald has the other end of such a socket
        self.addCleanup(self.reader.close)
        self.addCleanup(self.writer.close)
        self.writer.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        self.reader.settimeout(DEADLINE)

    def start_logging(self, environment=None, **changes):
        daemon = self.start(self.local_settings(max_clients="1000", **changes), stderr=self.writer,
                            environment=environment)
        self.writer.close()  # Now only the daemon has it
        return daemon

    def read_until(self, text):
        log = b""
        while text not in log:
            part = self.reader.recv(65536)
            self.assertTrue(part, f"The log ended without {text}: {log[-1000:]}")
            log += part
        return log.decode()

    def make_noise(self):
        """Log more than fits into the queue."""
        for _ in range(1000):
            with self.connect_unix() as client:
                client.attach("home")

    def test_clients_are_served_if_nobody_reads_the_log(self):
        daemon = self.start_logging()
        with self.connect_unix() as client:
            client.attach("home")
            self.make_noise()
            self.assertIn("hello", client.list())

            log = self.read_until(b"lines are missing here")
            self.assertRegex(log, r"warning: \d+ lines are missing here")
            self.assertIn("Serving the files of", log)  # What came first is there
            self.connect_unix().connection.close()
            self.read_until(b"Local connection from")  # It goes on
        daemon.send_signal(signal.SIGTERM)
        self.read_until(b"Stopping\n")
        self.assertEqual(0, daemon.wait(DEADLINE))

    def test_stops_if_nobody_reads_the_log(self):
        daemon = self.start_logging()
        self.make_noise()
        begin = time.monotonic()
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE))
        self.assertLess(time.monotonic() - begin, 5)

    def test_goes_on_without_a_reader(self):
        daemon = self.start_logging()
        self.reader.close()
        for _ in range(3):
            with self.connect_unix() as client:
                client.attach("home")
                self.assertIn("hello", client.list())
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE))

    def test_journal_gets_priorities(self):
        status = os.fstat(self.writer.fileno())
        self.start_logging({"JOURNAL_STREAM": f"{status.st_dev}:{status.st_ino}"})
        with self.connect_unix() as client, self.assertRaises(RemoteError):
            client.attach("home", "nobody")
        log = self.read_until(b"Attach denied")
        self.assertRegex(log, r"(?m)^<6>Serving the files of")
        self.assertRegex(log, r"(?m)^<4>Attach denied")  # A client on this computer has no address

    def test_other_readers_get_the_time(self):
        self.start_logging({"JOURNAL_STREAM": "1:2"})  # It is that of a parent, and this one goes elsewhere
        self.assertRegex(self.read_until(b"Serving"), r"(?m)^\d{4}-\d\d-\d\d [\d:.]+ info: Serving")

    def test_level(self):
        daemon = self.start(self.local_settings(log_level="warning"))
        with self.connect_unix() as client:
            client.attach("home")
            with self.assertRaises(RemoteError):
                self.connect_unix().attach("home", "nobody")
        self.wait_for_log(daemon, "Attach denied")
        self.assertNotIn("info", self.log_of(daemon))
        self.stop(daemon)

        daemon = self.start(self.local_settings(log_level="debug"), "second")
        with self.connect_unix() as client:
            client.attach("home")
        self.wait_for_log(daemon, "TAttach")


class Collector:
    """A collector for OTLP over HTTP on this computer. It keeps what it gets, already checked and in simple form."""

    def __init__(self, status=200, address="127.0.0.1", port=0):
        collector = self
        self.status, self.received, self.problems = status, [], []

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_POST(self):
                try:
                    body = self.rfile.read(int(self.headers["Content-Length"]))
                    assert (self.path, self.headers["Content-Type"]) == ("/v1/metrics", "application/json"), self.path
                    collector.received.append(Metrics(json.loads(body)))
                except Exception as problem:  # pylint: disable=broad-except
                    collector.problems.append(repr(problem))
                self.send_response(collector.status)
                self.send_header("Content-Length", "2")
                self.end_headers()
                self.wfile.write(b"{}")

            def log_message(self, *_):  # pylint: disable=arguments-differ
                pass

        class Server(http.server.ThreadingHTTPServer):
            address_family = socket.AF_INET6 if ":" in address else socket.AF_INET

        self.server = Server((address, port), Handler)
        self.port = self.server.server_address[1]
        self.url = f"http://[{address}]:{self.port}" if ":" in address else f"http://{address}:{self.port}"
        self.thread = threading.Thread(target=self.server.serve_forever, args=(0.05,))
        self.thread.start()

    def close(self):
        if self.thread:
            self.server.shutdown()
            self.thread.join()
            self.server.server_close()
            self.thread = None


class Metrics:
    """One request of OTLP: numbers by the name of the metric and the values of its attributes."""

    def __init__(self, request):
        (resource,) = request["resourceMetrics"]
        self.resource = self.attributes(resource["resource"])
        (scope,) = resource["scopeMetrics"]
        self.values = {}
        for metric in scope["metrics"]:
            assert metric["unit"]
            (kind,) = {"sum", "gauge", "histogram"} & set(metric)
            data = metric[kind]
            assert kind == "gauge" or data["aggregationTemporality"] == 2
            assert kind != "sum" or data["isMonotonic"] is True
            assert data["dataPoints"], metric["name"]
            for point in data["dataPoints"]:
                key = (metric["name"].removeprefix("apsiod."), *self.attributes(point).values())
                assert key not in self.values, key
                assert int(point["startTimeUnixNano"]) <= int(point["timeUnixNano"])
                self.values[key] = self.histogram(point) if kind == "histogram" else self.number(point)

    @staticmethod
    def attributes(owner):
        return {a["key"]: a["value"]["stringValue"] for a in owner["attributes"]}

    @staticmethod
    def number(point):
        if "asInt" in point:
            assert isinstance(point["asInt"], str)  # JSON has no integers of 64 bits
            return int(point["asInt"])
        return float(point["asDouble"])

    @staticmethod
    def histogram(point):
        counts = [int(count) for count in point["bucketCounts"]]
        bounds = point["explicitBounds"]
        assert len(counts) == len(bounds) + 1 and bounds == sorted(bounds)
        assert int(point["count"]) == sum(counts)
        return sum(counts), point["sum"]

    def __getitem__(self, key):
        return self.values[key if isinstance(key, tuple) else (key,)]

    def get(self, *key):
        return self.values.get(key, 0)


class TelemetryTest(DaemonTestCase):
    """Metrics for a collector that works, or does not."""

    def collector(self, *arguments, **settings):
        collector = Collector(*arguments, **settings)
        self.addCleanup(collector.close)
        return collector

    def start_measured(self, url, settings=None, name="apsiod.conf"):
        return self.start({**(settings or self.local_settings()), "telemetry": url, "telemetry-interval": 1}, name)

    def wait_for(self, collector, condition):
        """@return The first metrics that it holds for."""
        end = time.monotonic() + DEADLINE
        while True:
            self.assertEqual([], collector.problems)
            for metrics in list(collector.received):
                if condition(metrics):
                    return metrics
            self.assertLess(time.monotonic(), end, collector.received[-1].values if collector.received else "nothing")
            time.sleep(0.02)

    def last(self, daemon, collector):
        """Stop the daemon. @return What it sent at the end."""
        self.stop(daemon)
        self.assertEqual([], collector.problems)
        return collector.received[-1]

    def use(self, client):
        client.attach("home")
        client.walk(1, "hello")
        client.open(1)
        self.assertEqual(b"Hello\n", client.read(1))

    def test_requests_and_sessions(self):
        for connect, settings in ((self.connect_tls, self.tls_settings), (self.connect_unix, self.local_settings)):
            with self.subTest(connect.__name__):
                collector = self.collector()
                daemon = self.start_measured(collector.url, settings(send_threads=2), connect.__name__)
                with connect() as client, connect() as other:
                    self.use(client)
                    self.assertRaises(RemoteError, client.walk, 2, "none")
                    self.assertRaises(RemoteError, other.attach, "home", "nobody")
                    seen = self.wait_for(collector, lambda m: m["sessions"] == 2)
                    self.assertEqual(256 * 1024 * 1024, seen["memory.limit"])
                    self.assertEqual((16, 2), (seen["threads", "files"], seen["threads", "sending"]))
                metrics = self.last(daemon, collector)
                self.assertEqual(1, metrics["requests", "read", "ok"])
                self.assertEqual(1, metrics["requests", "walk", "ok"])
                self.assertEqual(1, metrics["requests", "walk", "error"])
                self.assertEqual(2, metrics["requests", "version", "ok"])
                self.assertEqual(2, metrics["request.duration", "walk"][0])
                self.assertEqual(6, metrics["io", "read"])
                self.assertEqual(0, metrics["io", "write"])
                self.assertEqual(2, metrics["clients", "connected"])
                self.assertEqual(1, metrics["clients", "login_denied"])
                self.assertEqual(2 if connect == self.connect_tls else 0, metrics["handshake.duration"][0])
                self.assertLess(0, metrics["loop.delay"][0])
                self.assertEqual("apsiod", metrics.resource["service.name"])
                self.assertIn(USER.pw_name, metrics.resource["service.instance.id"])

    def test_work_on_threads(self):
        data = os.urandom(3 * 1024 * 1024)
        with open(self.path("home/large"), "wb") as file:
            file.write(data)
        os.chmod(self.path("home/large"), 0o644)
        collector = self.collector()
        daemon = self.start_measured(collector.url, self.tls_settings(send_threads=2))
        with self.connect_tls() as client:
            client.version(1024 * 1024 + 24)
            client.attach("home")
            client.walk(1, "large")
            client.open(1)
            received = 0
            while more := len(client.read(1, 1024 * 1024, received)):
                received += more
            client.walk(2)
            client.create(2, "new")
            client.write(2, data[:50000])
        metrics = self.last(daemon, collector)
        self.assertEqual(len(data), metrics["io", "read"])
        self.assertEqual(50000, metrics["io", "write"])
        self.assertLessEqual(metrics["receive.duration"][0], 1)  # It can have arrived at once, but no other did not
        self.assertLessEqual(1, metrics["disk.duration", "write"][0])
        self.assertLessEqual(metrics["disk.duration", "write"][1], metrics["request.duration", "write"][1])

    def test_ipv6(self):
        collector = self.collector(address="::1")
        self.start_measured(collector.url)
        self.wait_for(collector, lambda m: m["sessions"] == 0)

    def test_threads(self):
        """There is one more, and none if it is off."""
        collector = self.collector()
        for count, settings in ((3, {}), (4, {"telemetry": collector.url})):
            with self.subTest(settings):
                daemon = self.start(self.local_settings(file_threads=0, **settings), f"threads-{count}")
                self.assertEqual(count, len(os.listdir(f"/proc/{daemon.pid}/task")))
                self.stop(daemon)

    def test_collector_that_is_gone(self):
        """It is told once, clients do not notice, and all numbers arrive when there is one again."""
        with socket.create_server(("127.0.0.1", 0)) as probe:
            port = probe.getsockname()[1]
        daemon = self.start_measured(f"http://127.0.0.1:{port}")
        self.wait_for_log(daemon, f"Can not send metrics to 127.0.0.1:{port}: Connection refused")
        with self.connect_unix() as client:
            self.use(client)
            time.sleep(2.2)
            self.assertEqual(1, self.log_of(daemon).count("Can not send metrics"))
            collector = self.collector(port=port)
            self.wait_for(collector, lambda m: m.get("requests", "read", "ok") == 1)
            self.wait_for_log(daemon, "Metrics are sent again")
            collector.close()
            self.wait_for_log(daemon, "Can not send metrics", 2)
        self.stop(daemon)

    def test_collector_that_refuses(self):
        collector = self.collector(status=404)
        daemon = self.start_measured(collector.url)
        self.wait_for_log(daemon, "it answered with status 404")
        self.stop(daemon)

    def test_collector_that_misbehaves(self):
        """It never accepts, never answers, answers slowly, or answers nonsense: nobody else waits."""

        def silent(_):
            time.sleep(DEADLINE)

        def slow(connection):
            for letter in b"HTTP/1.1 200 OK\r\n\r\n":
                connection.sendall(bytes([letter]))
                time.sleep(1)

        def rude(connection):
            connection.recv(10)
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))

        def verbose(connection):
            connection.recv(100000)
            connection.sendall(b"\0\xff\r\n" * 100000)

        # The interval is so long that what is sent at the end is what has to wait, or the first one still does
        for behaviour, problem in ((None, None), (silent, None), (slow, None), (rude, "Can not send metrics"),
                                   (verbose, "its answer is not HTTP")):
            with self.subTest(behaviour), socket.create_server(("127.0.0.1", 0), backlog=1) as listening:

                def serve():
                    while True:
                        try:
                            connection = listening.accept()[0]
                        except OSError:
                            return
                        with connection:
                            try:
                                behaviour(connection)
                            except OSError:
                                pass

                if behaviour:
                    threading.Thread(target=serve, daemon=True).start()
                name = behaviour.__name__ if behaviour else "deaf"
                daemon = self.start(self.local_settings(telemetry=f"http://127.0.0.1:{listening.getsockname()[1]}",
                                                        telemetry_interval=1), name)
                end = time.monotonic() + 1.5  # The first is sent after a second
                longest = 0
                with self.connect_unix() as client:
                    client.attach("home")
                    client.walk(1, "hello")
                    client.open(1)
                    while time.monotonic() < end:
                        begin = time.monotonic()
                        self.assertEqual(b"Hello\n", client.read(1))
                        longest = max(longest, time.monotonic() - begin)
                self.assertLess(longest, 0.8)
                if problem:
                    self.wait_for_log(daemon, problem)
                begin = time.monotonic()
                self.stop(daemon)
                self.assertLess(time.monotonic() - begin, 3.5)  # Once for what is being sent, and once for the last
                listening.shutdown(socket.SHUT_RDWR)

    def test_gateway(self):
        sockets = self.path("users")
        os.mkdir(sockets)
        collector = self.collector()
        settings = self.tls_settings(forward=sockets)
        del settings["share"]
        daemon = self.start_measured(collector.url, settings)
        self.assertRaises((OSError, EOFError), self.connect_tls, None)
        self.assertRaises((OSError, EOFError), self.connect_tls)  # The user has no server
        metrics = self.last(daemon, collector)
        self.assertEqual(1, metrics["handshake.duration"][0])
        self.assertEqual(1, metrics["clients", "handshake_failed"])
        self.assertNotIn(("requests", "attach", "ok"), metrics.values)

    def test_settings(self):
        self.assertRefused(self.local_settings(telemetry="http://192.0.2.1:4318"), "an address of this computer", 78)
        self.assertEqual(0, self.check(self.local_settings(telemetry="http://127.0.0.1:1")).returncode)


class AddressTest(DaemonTestCase):

    def test_socket_of_a_killed_daemon(self):
        self.kill(self.start(self.local_settings()))
        self.assertTrue(os.path.exists(self.socket))
        daemon = self.start(self.local_settings(), "second")
        self.connect_unix().connection.close()
        self.stop(daemon)

    def test_socket_in_use(self):
        self.start(self.local_settings())
        second = self.run_daemon("--config", self.path("apsiod.conf"))
        self.assertEqual(1, second.returncode)
        self.assertIn("Can not listen", second.stderr)
        self.connect_unix().connection.close()

    def test_socket_of_another_kind(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as other:
            other.bind(self.socket)
            os.chmod(self.socket, 0o777)
            result = self.run_daemon("--config", self.configure(self.local_settings()))
        self.assertEqual(1, result.returncode)
        self.assertTrue(os.path.exists(self.socket))

    def test_file_in_place_of_a_socket(self):
        with open(self.socket, "w", encoding="ascii") as file:
            file.write("precious")
        os.chown(self.socket, USER.pw_uid, -1)
        result = self.run_daemon("--config", self.configure(self.local_settings()))
        self.assertEqual(1, result.returncode)
        self.assertTrue(stat.S_ISREG(os.lstat(self.socket).st_mode))

    def test_restart_with_clients(self):
        settings = self.tls_settings()
        first = self.start(settings)
        with self.connect_tls() as client:
            client.attach("home")
            self.stop(first)  # It closes the connection, so the system remembers that for a while
        settings["listen"] = f"tls:127.0.0.1:{self.port}"
        self.start(settings, "second")
        self.connect_tls().connection.close()

    def test_port_in_use(self):
        with socket.create_server(("127.0.0.1", 0)) as other:
            port = other.getsockname()[1]
            result = self.run_daemon("--config", self.configure(self.tls_settings(listen=f"tls:127.0.0.1:{port}")))
        self.assertEqual(1, result.returncode)
        self.assertIn("Can not listen", result.stderr)


@unittest.skipUnless(MOUNT_9PS, "needs MOUNT_9PS")
class MountTest(DaemonTestCase):

    def mount(self, mountpoint, *flags, certificate="user", tree="home", options=""):
        return subprocess.run(
            [MOUNT_9PS, f"localhost:/{tree}", mountpoint, "-o",
             f"cert={CERTIFICATES[certificate + '.crt']},key={CERTIFICATES[certificate + '.key']},"
             f"ca={CERTIFICATES['servers.crt']},port={self.port}{options}", *flags],
            capture_output=True, text=True, timeout=60, check=False)

    def test_dry_run(self):
        self.start(self.tls_settings())
        accepted = self.mount("/mnt", "-f")
        self.assertEqual(0, accepted.returncode, accepted)
        for change in ({"certificate": "guest"}, {"tree": "nothing"}):
            self.assertEqual(1, self.mount("/mnt", "-f", **change).returncode, change)

    @unittest.skipUnless(IS_ROOT, "needs root")
    def test_mount(self):
        daemon = self.start(self.tls_settings())
        for options in (",access=any", ",access=any,ktls"):
            with self.subTest(options):
                mountpoint = tempfile.mkdtemp()
                mounted = self.mount(mountpoint, options=options)
                self.assertEqual(0, mounted.returncode, mounted)
                try:
                    with open(f"{mountpoint}/hello", encoding="ascii") as file:
                        self.assertEqual("Hello\n", file.read())
                    data = os.urandom(5_000_000)
                    with open(f"{mountpoint}/large", "wb") as file:
                        file.write(data)
                    os.rename(f"{mountpoint}/large", f"{mountpoint}/moved")
                    with open(self.path("home/moved"), "rb") as file:
                        self.assertEqual(data, file.read())
                    os.unlink(f"{mountpoint}/moved")
                    self.assertEqual(["hello"], os.listdir(self.home))
                finally:
                    subprocess.run(["umount", mountpoint], check=True)
        self.stop(daemon)

    @unittest.skipUnless(IS_ROOT, "needs root")
    def test_mount_of_a_unix_socket(self):
        self.start(self.local_settings())
        mountpoint = tempfile.mkdtemp()
        subprocess.run(["mount", "-i", "-t", "9p", self.socket, mountpoint, "-o",
                        f"trans=unix,version=9p2000.L,uname={USER.pw_name},aname=home,access=any"], check=True)
        try:
            self.assertEqual(["hello"], os.listdir(mountpoint))
        finally:
            subprocess.run(["umount", mountpoint], check=True)


if __name__ == "__main__":
    unittest.main()
