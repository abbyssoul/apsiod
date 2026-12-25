#!/usr/bin/env bash
# Pin all inputs, in the order in which they need each other. Set DEPS_SOURCE=.. to test local sibling working trees instead.
set -euo pipefail

export_dependency() {
    local dep=$1 expected=$2
    if [[ -n ${DEPS_SOURCE:-} ]]; then
        conan export "$DEPS_SOURCE/$dep"
        return
    fi
    local dir="${DEPS_WORK:-build/deps}/$dep"
    if [[ ! -d $dir/.git ]]; then
        # Keep history and tags for recipes deriving versions from git describe.
        git clone --quiet "https://github.com/abbyssoul/$dep.git" "$dir"
        git -C "$dir" checkout --quiet --detach "${DEPS_REF:-$expected}"
    fi
    if [[ -n ${DEPS_REF:-} ]]; then
        expected=$(git -C "$dir" rev-parse "$DEPS_REF^{commit}")
    fi
    if [[ $(git -C "$dir" rev-parse HEAD) != "$expected" || -n $(git -C "$dir" status --porcelain) ]]; then
        echo "Expected clean $dep at $expected. Set DEPS_SOURCE for edits or DEPS_WORK for a fresh clone." >&2
        exit 1
    fi
    if [[ -n ${DEPS_RECORD:-} ]]; then
        mkdir -p "$DEPS_RECORD"
        conan export "$dir" --format=json > "$DEPS_RECORD/$dep.json"
    else
        conan export "$dir"
    fi
}

export_dependency libsolace bc002cd34a39f4e9f9f6714efba8775e03205398
export_dependency libtextparse 7c9c70609d84f8a8ef9a64a442ad62672bb0b91b
export_dependency libstyxe fd63c57fb2d1da3b8bd9d9579183f85fc42673aa
export_dependency libkasofs c61d9ff721b5dd0a8df94fc62864b1edcfc70416
export_dependency libapsio 17501bcc6554dc0c817244b60448b956f8b5ef49
export_dependency libkvic 48e4d9eed57223b99baa6b218a01ebc72f36c4f6
export_dependency libclime b7a5b9339bcbc647b07850d220a4be2c1df59d9f

# OpenSSL with TLS in the kernel, once the pinned libapsio has the script for it
openssl="${DEPS_SOURCE:-${DEPS_WORK:-build/deps}}/libapsio/ci/export-openssl.sh"
if [[ -f $openssl ]]; then
    bash "$openssl"
fi
