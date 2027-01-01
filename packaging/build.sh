#!/usr/bin/env bash
# Build the archive and the .deb packages. Runs as root in a new container of Ubuntu 22.04: use packaging/container.sh.
# usage: packaging/build.sh <version> <directory for the results>
#
# The programs contain all libraries but the C library. That of Ubuntu 22.04, 2.35, is the oldest one they run with, so
# Debian 12, Raspberry Pi OS 12 and all that is newer can use them.
set -euo pipefail

version=${1:?usage: packaging/build.sh <version> <directory>}
results=$(realpath "${2:?usage: packaging/build.sh <version> <directory>}")
source=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
debian_version=$(bash "$source/packaging/version.sh" "$version")
arch=$(uname -m)

export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -qy --no-install-recommends software-properties-common gpg gpg-agent ca-certificates curl git python3-pip cmake \
    pkg-config patch perl make dpkg-dev file binutils fuse3 iproute2 openssl > /dev/null
add-apt-repository -y ppa:ubuntu-toolchain-r/test > /dev/null
apt-get update -q
apt-get install -qy --no-install-recommends gcc-13 g++-13 > /dev/null
# Meson, for libfuse on arm64, does not use $CC but "gcc"
update-alternatives --quiet --install /usr/bin/gcc gcc /usr/bin/gcc-13 100 --slave /usr/bin/g++ g++ /usr/bin/g++-13
python3 -m pip install --quiet --require-hashes --only-binary :all: -r "$source/packaging/requirements.txt"

export CC=gcc-13 CXX=g++-13 CONAN_HOME=/cache/conan DEPS_WORK=/cache/deps
git config --global --add safe.directory '*'
conan profile detect --force > /dev/null

# A copy, as the sources can not be written to, and without what a developer has built there
work=$(mktemp -d)
mkdir "$work/apsiod"
tar -C "$source" --exclude=./build --exclude=./.git -cf - . | tar -C "$work/apsiod" -xf -
cd "$work/apsiod"
bash ci/export-deps.sh
helper=$(bash ci/fetch-mount-helper.sh)

# OpenSSL looks for the settings and the authorities of the system where Debian has them, and others have links to there.
# The default is a directory of the build, which means nothing on another computer, or something else
options=(--version="$version" -s build_type=Release -s compiler.cppstd=23 -o "&:with_client=True"
    -o "openssl/*:openssldir=/etc/ssl" -c "lib*/*:tools.build:skip_test=True")

# Nobody can give us another version of a library than the one that we have looked at. "partial" is for our own, whose
# commits are in ci/export-deps.sh. To take newer ones: UPDATE_LOCK=1 packaging/container.sh <version>
if [[ -n ${UPDATE_LOCK:-} ]]; then
    locks=()
    for processor in x86_64 armv8; do
        conan lock create . "${options[@]}" --build=missing -s:a arch=$processor --lockfile="" \
            --lockfile-out="$work/$processor.lock"
        locks+=("$work/$processor.lock")
    done
    python3 packaging/check-lock.py --update packaging/conan.lock "${locks[@]}"
    cp packaging/conan.lock "$results"
fi
conan install . "${options[@]}" --build=missing --lockfile=packaging/conan.lock --lockfile-partial \
    --lockfile-out="$work/used.lock"
python3 packaging/check-lock.py packaging/conan.lock "$work/used.lock"

export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$(git -C "$source" log -1 --format=%ct 2>/dev/null || date +%s)}
build=build/Release
configure() {
    cmake -S . -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE=generators/conan_toolchain.cmake \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$1" -DAPSIOD_VERSION="$version" \
        -DAPSIOD_PACKAGE_VERSION="$debian_version" \
        -DAPSIOD_MOUNT_HELPER_DIR="$helper" -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" > "$work/configure.log" ||
        { cat "$work/configure.log"; exit 1; }
}

configure /usr
cmake --build "$build" --target all test_apsiod
(cd "$build" && ctest --output-on-failure --timeout 300)
(cd "$build" && cpack -G DEB)
for package in "$build"/*.deb; do
    file=$(basename "$package")
    mv "$package" "$results/${file//\~/-}"  # GitHub does not keep a "~" in the names of files
done

# The archive: the same programs, for /usr/local
configure /usr/local
name=apsiod-$version-linux-$arch
mkdir -p "$work/$name"
for part in server:daemon client:client; do
    DESTDIR="$work/stage" cmake --install "$build" --strip --component "${part#*:}" > /dev/null
    mv "$work/stage/usr/local" "$work/$name/${part%:*}"
done
cp LICENSE packaging/install.sh "$work/$name"
cp packaging/INSTALL.md "$work/$name/README.md"
cp /usr/share/common-licenses/GPL-3 "$work/$name/client/share/doc/apsiod-client/COPYING"
# That of libfuse, whose Conan package only refers to it. Debian has both
cp /usr/share/common-licenses/LGPL-2.1 "$work/$name/client/share/doc/apsiod-client/COPYING.LGPL-2.1"
for licenses in "$work/$name"/{server/share/doc/apsiod,client/share/doc/apsiod-client}/THIRD-PARTY-LICENSES; do
    grep -q '^openssl ' "$licenses"
done
for package in "$results"/*.deb; do
    dpkg-deb -c "$package" | grep '/THIRD-PARTY-LICENSES$' > /dev/null || { echo "$package has no licenses" >&2; exit 1; }
done
tar -C "$work" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" -cf - "$name" |
    gzip -n > "$results/$name.tar.gz"

# Nothing but the C library, and no version of it that is newer than promised
for program in "$work/$name"/*/sbin/*; do
    needed=$(readelf -d "$program" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | grep -vE '^(libc|libm|ld-linux.*)\.so' || true)
    [[ -z $needed ]] || { echo "$program needs $needed" >&2; exit 1; }
    readelf -h "$program" | grep -q 'DYN (' || { echo "$program is not position independent" >&2; exit 1; }
    says=$("$program" --version)
    echo "$says"
    # mount.9ps has a version of its own
    [[ $program = */mount.9ps || $says = *" $version" ]] || { echo "$program does not say $version" >&2; exit 1; }
done
ls -l "$results"
