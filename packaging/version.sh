#!/usr/bin/env bash
# Check the version of a release: the sources and the manual pages have to say the same.
# usage: packaging/version.sh <version>    such as 1.2.3 or 1.2.3-rc1, without "v". Prints the version for Debian
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

version=${1:?usage: packaging/version.sh <version>}
if [[ ! $version =~ ^([0-9]+\.[0-9]+\.[0-9]+)(-(alpha|beta|rc)[0-9]+)?$ ]]; then
    echo "'$version' is no version such as 1.2.3 or 1.2.3-rc1" >&2
    exit 1
fi
core=${BASH_REMATCH[1]}
grep -qF "set(APSIOD_CORE_VERSION \"$core\")" CMakeLists.txt || { echo "CMakeLists.txt is not at $core" >&2; exit 1; }
for page in man/apsiod.8 man/apsiod.conf.5 client/mount.9pfuse.8; do
    head -n 5 "$page" | grep -qF "\"apsiod $core\"" || { echo "$page is not at $core" >&2; exit 1; }
done
echo "${version/-/\~}"
