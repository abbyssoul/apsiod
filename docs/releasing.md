# Release

The [release workflow](../.github/workflows/release.yml) builds the packages for x86_64 and arm64, installs them on
Debian, Ubuntu and Fedora, serves and mounts files there, and publishes a release on GitHub.

1. Set the version in `CMakeLists.txt` (`APSIOD_CORE_VERSION`), `man/apsiod.8`, `man/apsiod.conf.5` and
   `client/mount.9pfuse.8`. `packaging/version.sh 1.2.3` checks that they agree. Merge this into `main`.
2. Rehearse. The packages are artifacts of the run:

   ```shell
   gh workflow run release.yml -f version=1.2.3 -f publish=false
   ```

3. Publish. This makes the tag `v1.2.3` and the release, after the same tests:

   ```shell
   gh workflow run release.yml -f version=1.2.3 -f publish=true
   ```

A version such as `1.2.3-rc1` becomes a pre-release, and Debian sorts it before `1.2.3`.

After a security release of OpenSSL, raise its version in libapsio's `ci/export-openssl.sh` and the one that
`conanfile.py` needs here, move the pin of libapsio in `ci/export-deps.sh`, update `packaging/conan.lock`, and release:
OpenSSL is a part of the programs. Look whether its series [is still
supported](https://openssl-library.org/policies/releasestrat/): 3.6 was not any more, and nothing said so.

## On your own computer

With podman, for the architecture of the computer:

```shell
packaging/container.sh 1.2.3
```

```shell
packaging/test-install.sh build/packages
```

- **Ubuntu 22.04** builds, with GCC 13, as the C library of the build is the oldest one that the programs run with.
  Everything else is linked into them, and `packaging/build.sh` checks that.
- **OpenSSL looks in `/etc/ssl`** (`openssldir`). By default that would be a directory of the build. Whoever could make
  the same directory on another computer would have settings that `mount.9ps` reads as root.
- **Nothing changes unnoticed.** `packaging/conan.lock` has the recipes of all libraries of others, and
  `packaging/requirements.txt` the checksums of what installs Conan. The build fails if it would use anything else. Our own
  libraries are fixed by the commits in `ci/export-deps.sh`, and the actions in `.github/workflows` by theirs, with the
  version behind it. To take newer libraries, run this, look at what has changed, and commit it:

  ```shell
  UPDATE_LOCK=1 packaging/container.sh 1.2.3 && cp build/packages/conan.lock packaging/
  ```

- **Licenses:** `conanfile.py` collects the texts of all libraries that are linked in, as `THIRD-PARTY-LICENSES`. The build
  fails if a library has none.
- **The clients** need the sources of [9p-serial](https://github.com/abbyssoul/9p-serial), which `ci/fetch-mount-helper.sh` pins.
  `MOUNT_HELPER_SOURCE=../9p-serial packaging/container.sh 1.2.3` uses a local checkout.
- **An update never restarts services**, as all clients would lose their mounts. Whoever runs the server does that.
