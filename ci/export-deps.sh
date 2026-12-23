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
export_dependency libtextparse 624d5d5fa5c639843424c59ff5aa7c44af203f13
export_dependency libstyxe e3aaa83b77ae63cc2d7f4dc4f172225aee03e1d7
export_dependency libkasofs 1833198d25f661707dfdcc9812bda358d821628b
export_dependency libapsio 9aca3208ce9a3c7b826d3248e7c0fb54ee16cb6c
export_dependency libkvic bd521c3cb90faa91dc0b81d6cf87a2c812f826d4
export_dependency libclime c10b4875c53056ee74b6b053eb39966c6b73a387
