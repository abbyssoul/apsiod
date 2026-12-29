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
| After a lost connection | It [connects again](../client/README.md#a-lost-connection), and programs wait | Every operation fails until you mount again |

```shell
mount.9pfuse files.example.org:/home ~/files -o cert=alice.crt,key=alice.key,ca=servers-ca.crt
```

```shell
sudo mount -t 9ps files.example.org:/home /mnt/home -o cert=$PWD/alice.crt,key=$PWD/alice.key,ca=$PWD/servers-ca.crt
```

Without encryption, the kernel can also mount a Unix socket of a server on the same computer: `mount -t 9p` with `trans=unix`.

## Updates

Install the new version in the same way. Services that run go on with the old one until you restart them, as that ends the
mounts of all their clients:

```shell
sudo systemctl restart 'apsiod@*' 'apsiod-user@*.service' apsiod-gateway
```

OpenSSL is a part of all these programs. An update of the system's OpenSSL does not reach them, so watch the releases: on
GitHub, choose *Watch*, *Custom*, *Releases*.
