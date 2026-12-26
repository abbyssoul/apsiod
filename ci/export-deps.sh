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
export_dependency libtextparse 8ad0d999534ea8d1b5617d5a44a2ba42ec03e7d6
export_dependency libstyxe fd63c57fb2d1da3b8bd9d9579183f85fc42673aa
export_dependency libkasofs 4311ce89dc8cc91c0e8716830c981be7bfc25aec
export_dependency libapsio 9b74ff1deaeefb8a32118d064efcb7c04b0a247c
export_dependency libkvic 046bb259b7ed46ae8b6b09d69fe175cd09ae22a2
export_dependency libclime 6c66de3d8b0cb25c99731fe30817d04c5e3baa4d

# OpenSSL with TLS in the kernel, once the pinned libapsio has the script for it
openssl="${DEPS_SOURCE:-${DEPS_WORK:-build/deps}}/libapsio/ci/export-openssl.sh"
if [[ -f $openssl ]]; then
    bash "$openssl"
fi
