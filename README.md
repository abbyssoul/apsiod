# apsiod
[![CI][ci-shield]][ci-link]
[![License][license-shield]][license-link]

[ci-shield]: https://github.com/abbyssoul/apsiod/actions/workflows/ci.yml/badge.svg
[ci-link]: https://github.com/abbyssoul/apsiod/actions/workflows/ci.yml
[license-shield]: https://img.shields.io/badge/License-Apache%202.0-blue.svg
[license-link]: https://opensource.org/licenses/Apache-2.0

A server daemon that shares files over the network with the [9P](http://9p.io/sys/man/5/intro) protocol, encrypted by
TLS. Linux mounts them with [`mount.9pfuse`](client/README.md), as any user, or
[`mount.9ps`](https://github.com/abbyssoul/9p-serial), with the 9P client of the kernel.

> **Experimental.** It works, but it is new, and nobody else has reviewed its security yet.
> [Report a vulnerability](SECURITY.md).

- **Always encrypted.** The network gets TLS 1.3 or nothing. Both sides have certificates, or users can be known by
  their keys, like with SSH.
- **Never root.** A daemon runs as the user whose files it serves, and refuses to run as root. The kernel checks every
  access to a file, as for any program of that user.
- **Many users, one port.** A gateway without access to any files verifies who connects, and passes the connection to
  the daemon of that user, which systemd starts when it is needed.
- **No surprises.** A setting that is not known, has no effect, or is missing stops the start. `--check` finds such
  mistakes before.

It is a thin program around [libapsio](https://github.com/abbyssoul/libapsio), which is the actual server.

## Quickstart

It runs on Linux. [Releases](https://github.com/abbyssoul/apsiod/releases) have packages for Debian and Ubuntu, and an archive for others:
see [how to install](docs/install.md).

To build it you need Conan 2, CMake 3.20 or newer, and GCC or Clang with a C++23 standard library:

```shell
bash ci/export-deps.sh  # Libraries that are not released yet
./configure
make && sudo make install
```

`/etc/apsiod/alice.conf` serves a directory of the user alice:

```
listen: tls:[::]:5640
share: home /home/alice
auth: certificate
tls-certificate: /etc/apsiod/server.crt
tls-key: /etc/apsiod/alice.key
tls-user-ca: /etc/apsiod/users-ca.crt
tls-user-domain: example.org
```

```shell
sudo -u alice apsiod --check --config /etc/apsiod/alice.conf
sudo systemctl enable --now apsiod@alice
```

[docs/setup.md](docs/setup.md) shows all steps, with the certificates, several users, and the mount on a client. The manual pages
`apsiod(8)` and `apsiod.conf(5)` have the details.

OpenSSL is a part of the program. So an update of the system's OpenSSL does not reach apsiod: watch for new releases, or
build and install it again after a security release of OpenSSL.

## Limits

- Users behind a gateway do not see the locks of each other.
- Users have certificates or keys. There are no passwords.
- With the Linux kernel's 9P client, it is slower than NFS for many small files, see the
  [comparison](docs/nfs-comparison.md).
- With the Linux kernel's 9P client, files have to be mounted again after a restart of the server. `mount.9pfuse`
  [connects again](client/README.md#a-lost-connection).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md), and [docs/roadmap.md](docs/roadmap.md) for what is next.

## License

[Apache 2.0](LICENSE)
