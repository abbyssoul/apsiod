#!/usr/bin/env bash
# Build the packages in a container, so that they run on older systems too. Needs podman or docker.
# usage: packaging/container.sh <version>    the results are in build/packages
#   CACHE=<directory>              keep the libraries that Conan has built, for the next time
#   MOUNT_HELPER_SOURCE=<directory>  use a local checkout of 9p-serial
#   UPDATE_LOCK=1                  take the newest libraries that are allowed, and write build/packages/conan.lock
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

version=${1:?usage: packaging/container.sh <version>}
runtime=$(command -v podman || command -v docker)
cache=${CACHE:-$here/build/cache}
mkdir -p "$cache" "$here/build/packages"
options=(-v "$here:/source:ro" -v "$cache:/cache" -v "$here/build/packages:/packages")
if [[ -n ${MOUNT_HELPER_SOURCE:-} ]]; then
    options+=(-v "$(realpath "$MOUNT_HELPER_SOURCE"):/9p-serial:ro" -e MOUNT_HELPER_SOURCE=/9p-serial)
fi
[[ -z ${UPDATE_LOCK:-} ]] || options+=(-e UPDATE_LOCK=1)
exec "$runtime" run --rm --security-opt label=disable "${options[@]}" ubuntu:22.04 \
    bash /source/packaging/build.sh "$version" /packages
