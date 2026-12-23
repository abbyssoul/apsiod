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
export_dependency libtextparse 511c593db083dc8e192c232de7bdca03e816f5ac
export_dependency libstyxe c194209970ef0ea291c367b373afe7553d306683
export_dependency libkasofs dcfc86c7dd89c6b6ad41b9c0a2013d1ec6c7ec9e
export_dependency libapsio 4df3ada9c4b42a0fc2ca7109150ebf6dcc86ea16
export_dependency libkvic 268fe1375090eb265f46c72cf9de2541bb41c985
export_dependency libclime b010c10a6867b8647edd20348bc3166e2df0af7b
