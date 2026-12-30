# Install

apsiod runs on Linux, on x86_64 and arm64. Each [release](https://github.com/abbyssoul/apsiod/releases) has two parts, which can be used
without each other:

| Part | Package | Programs |
| --- | --- | --- |
| Server | `apsiod` | `apsiod`, its systemd services, and examples |
| Client | `apsiod-client` | `mount.9pfuse` and `mount.9ps` |

They need glibc 2.35 or newer: Debian 12, Raspberry Pi OS 12 (64 bit), Ubuntu 22.04, or what came after.

## Debian, Ubuntu and Raspberry Pi OS

Download the packages for `amd64` or `arm64`, then:

```shell
sudo apt install ./apsiod_*.deb
```

```shell
sudo apt install ./apsiod-client_*.deb
```

This starts nothing. To remove the packages leaves `/etc/apsiod` with your settings and keys, even with `apt purge`.

## Other distributions

The archive has the same programs, for `/usr/local`:

```shell
tar -xzf apsiod-*-linux-x86_64.tar.gz
```

```shell
sudo ./apsiod-*-linux-x86_64/install.sh
```

`install.sh server` or `install.sh client` installs one part, and `install.sh --uninstall` removes both.
`mount.9pfuse` needs `fusermount3`, usually from the package `fuse3`.

## Check a download

```shell
sha256sum --check --ignore-missing SHA256SUMS
```

```shell
gh attestation verify apsiod-*-linux-x86_64.tar.gz --repo abbyssoul/apsiod
```

The second one proves that GitHub built the file from this repository.

## Then

[Setup](setup.md) has the certificates and the settings of the server.

There are two ways to mount, with the same options:

| | `mount.9pfuse` | `mount.9ps` |
| --- | --- | --- |
| Works by | FUSE | The 9P client of the kernel, `CONFIG_NET_9P_FD` |
| Who can mount | Any user | root |
| Many small files | [Quick](nfs-comparison.md#a-client-that-does-not-wait) | One round trip after the other |
| Changes by others | Seen within a second | Seen at once, or never with `cache=loose` |
| Locks after a lost connection | [Kept for 30 seconds](../client/README.md#a-lost-connection) | Lost |
| Files it can remember | Any number | About 65,000 with `cache=loose`, [see below](#many-files-with-cacheloose) |
| After a lost connection | It [connects again](../client/README.md#a-lost-connection), and programs wait | Every operation fails until you mount again |

```shell
mount.9pfuse files.example.org:/home ~/files -o cert=alice.crt,key=alice.key,ca=servers-ca.crt
```

```shell
sudo mount -t 9ps files.example.org:/home /mnt/home -o cert=$PWD/alice.crt,key=$PWD/alice.key,ca=$PWD/servers-ca.crt
```

Without encryption, the kernel can also mount a Unix socket of a server on the same computer: `mount -t 9p` with `trans=unix`.

### Many files with `cache=loose`

With `cache=loose`, the kernel keeps something open on the server for each file that it remembers, and the server allows
65,536 of them for each connection. A program that goes through more files than that, such as `find`, `du` or a backup,
then gets *Too many open files*. Without that option, which is the default, there is no such limit, and `mount.9pfuse` has
none either.

The kernel forgets files when it needs the memory, or when root tells it to: `echo 2 > /proc/sys/vm/drop_caches`.

Each of these files also takes one of the 524,288 descriptors that the service has for all its clients, so about eight such
mounts can use them up for everybody. An apsiod that you start yourself has fewer: see `ulimit -Hn`.

Use `cache=loose` only for trees with fewer files, that nobody else changes meanwhile.

### Locks

A program that waits for a lock gets it as soon as it is free, if that takes less than 5 seconds. For longer ones,
`mount.9ps` asks again after 30 seconds: that is how the kernel's client works. `flock --timeout` can end up to 5 seconds
late there.

## Updates

Install the new version in the same way. Services that run go on with the old one until you restart them, as that ends the
mounts of all their clients:

```shell
sudo systemctl restart 'apsiod@*' 'apsiod-user@*.service' apsiod-gateway
```

OpenSSL is a part of all these programs. An update of the system's OpenSSL does not reach them, so watch the releases: on
GitHub, choose *Watch*, *Custom*, *Releases*.
