**Experimental.** Nobody but the author has reviewed the security of apsiod yet. Do not let it be the only thing between the
internet and files that matter. Please [report vulnerabilities](https://github.com/abbyssoul/apsiod/blob/main/SECURITY.md)
in private.

Packages for Linux on x86_64 and arm64, with glibc 2.35 or newer.

| | Debian, Ubuntu, Raspberry Pi OS (64 bit) | Any other |
| --- | --- | --- |
| Server: `apsiod` | `apsiod_*.deb` | `apsiod-*.tar.gz`, `sudo ./install.sh server` |
| Clients: `mount.9pfuse` (FUSE) and `mount.9ps` (9P client of the kernel) | `apsiod-client_*.deb` | the same archive, `sudo ./install.sh client` |

[How to install and set up](https://github.com/abbyssoul/apsiod/blob/main/docs/install.md). `SHA256SUMS` has the
checksums, and `gh attestation verify <file> --repo abbyssoul/apsiod` proves where a file was built.
