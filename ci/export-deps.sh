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

export_dependency libsolace fb406feebd8b86d06d6c0629ba5cf80ed01ba246
export_dependency libtextparse e11b9d658e8bc5709db3a301e200aceff245a55c
export_dependency libstyxe c194209970ef0ea291c367b373afe7553d306683
export_dependency libkasofs d6906a1f4bfb0a4f48aedca1c46c7d535f5a2b33
export_dependency libapsio 4df3ada9c4b42a0fc2ca7109150ebf6dcc86ea16
export_dependency libkvic 0ee4a7e5021dbb6c951a9c7123230927aa1e69ab
export_dependency libclime 49d92df78e98781eed3f1513fe97f30736d107c5
