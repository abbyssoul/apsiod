#!/usr/bin/env bash
# Get the sources of mount.9ps, pinned, for the clients. Set MOUNT_HELPER_SOURCE=../9p-serial to use a local working tree.
# usage: ci/fetch-mount-helper.sh    prints the directory for APSIOD_MOUNT_HELPER_DIR
set -euo pipefail

commit=880fea98ccaf29fb2d59da4c41f726eb95eae81d

if [[ -n ${MOUNT_HELPER_SOURCE:-} ]]; then
    realpath "$MOUNT_HELPER_SOURCE"
    exit
fi
dir="${DEPS_WORK:-build/deps}/9p-serial"
if [[ ! -d $dir/.git ]]; then
    git clone --quiet https://github.com/abbyssoul/9p-serial.git "$dir" >&2
fi
if [[ $(git -C "$dir" rev-parse HEAD) != "$commit" ]]; then
    git -C "$dir" cat-file -e "$commit" 2>/dev/null || git -C "$dir" fetch --quiet origin >&2
    git -C "$dir" checkout --quiet --detach "$commit" >&2
fi
if [[ -n $(git -C "$dir" status --porcelain) ]]; then
    echo "Expected a clean 9p-serial in $dir" >&2
    exit 1
fi
realpath "$dir"
