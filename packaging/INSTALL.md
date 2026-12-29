# apsiod for Linux

This archive has the programs for any Linux with glibc 2.35 or newer, such as Debian 12, Raspberry Pi OS 12 (64 bit), Ubuntu 22.04, Fedora 36,
and what came after. On Debian and Ubuntu, the .deb packages are the better choice.

| Part | What it is for |
| --- | --- |
| `server` | `apsiod`, which serves files, with its systemd services, examples and manual pages |
| `client` | `mount.9pfuse` mounts as a normal user, with FUSE. `mount.9ps` mounts with the 9P client of the kernel |

```shell
sudo ./install.sh            # Both, under /usr/local
sudo ./install.sh server     # One of them
sudo ./install.sh client
sudo ./install.sh --uninstall
```

`mount.9pfuse` needs `fusermount3`, which most distributions have in a package `fuse3`.

- Server: read `/usr/local/share/doc/apsiod/setup.md`, then `man apsiod` and `man apsiod.conf`. Examples of the settings are
  in `/usr/local/share/apsiod/examples`.
- Client: `man mount.9pfuse` or `man mount.9ps`.

An update is the same: unpack the new archive and run `install.sh`. Services that run go on with the old version until
they are restarted, which ends the mounts of their clients.

OpenSSL is a part of these programs, so an update of the system's OpenSSL does not reach them. Watch the
[releases](https://github.com/abbyssoul/apsiod/releases) for security updates.

The server has the license Apache-2.0. The client is under GPL-3.0-or-later as a whole, see `client/share/doc/apsiod-client`.
