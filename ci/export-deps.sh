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

export_dependency libsolace e8d2acb7d2e5af7aebf49b582fbbe1713fb78f7d
export_dependency libtextparse 8ad0d999534ea8d1b5617d5a44a2ba42ec03e7d6
export_dependency libstyxe fd63c57fb2d1da3b8bd9d9579183f85fc42673aa
export_dependency libkasofs a1c907c1246965578bb1c4317cb2b9037c26fd6d
export_dependency libapsio e998ac48f1ce36ca6e66dbc3292d66f44df4d15c
export_dependency libkvic 2ee071be9a1291675fca8c5ad155d281d0eca178
export_dependency libclime 1b6c7353d9b38e56b6eef04acf7b73cbe963a91c
export_dependency liblogq 099dd009bf6995f8e0695e5ba3583cd13279be5e
export_dependency libmetriq cdb5b1990e17440ceb575c8f51fdabd296b2f651

# OpenSSL with TLS in the kernel, once the pinned libapsio has the script for it
openssl="${DEPS_SOURCE:-${DEPS_WORK:-build/deps}}/libapsio/ci/export-openssl.sh"
if [[ -f $openssl ]]; then
    bash "$openssl"
fi
