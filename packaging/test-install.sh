#!/usr/bin/env bash
# Install the packages in new containers, serve files with the installed service, and mount them. Needs podman.
# usage: packaging/test-install.sh <directory with the packages> [image...]
#   Debian and Ubuntu test the .deb packages and the archive, others the archive only.
#   Run one at a time: systemd in several containers runs out of the user's inotify instances (128 by default).
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

packages=$(realpath "${1:?usage: packaging/test-install.sh <packages> [image...]}")
shift
[[ $# -gt 0 ]] || set -- docker.io/library/debian:12 docker.io/library/debian:13 docker.io/library/ubuntu:22.04 \
    docker.io/library/ubuntu:24.04 registry.fedoraproject.org/fedora:latest

failures=0
for image in "$@"; do
    kinds=archive
    [[ $image != *debian* && $image != *ubuntu* ]] || kinds="deb archive"
    for kind in $kinds; do
        name=apsiod-test-$$-$kind
        echo "== $image, $kind"
        if ! podman run --name "$name" -v "$packages:/packages:ro" -v "$here/test-inside.sh:/test.sh:ro" \
                --security-opt label=disable "$image" bash /test.sh install "$kind"; then
            echo "FAILED to install"
            podman rm -f "$name" > /dev/null
            failures=$((failures + 1))
            continue
        fi
        podman commit -q "$name" "localhost/$name" > /dev/null
        podman rm -f "$name" > /dev/null
        # With systemd as in a real system, to use the services as they are
        podman run -d --name "$name" --systemd=always --device /dev/fuse --cap-add SYS_ADMIN,NET_ADMIN \
            --security-opt label=disable --security-opt seccomp=unconfined --security-opt apparmor=unconfined \
            --security-opt unmask=ALL -v "$packages:/packages:ro" -v "$here/test-inside.sh:/test.sh:ro" \
            "localhost/$name" /sbin/init > /dev/null
        if ! podman exec "$name" bash /test.sh use "$kind"; then
            echo "FAILED"
            podman exec "$name" journalctl --no-pager -n 40 || true
            failures=$((failures + 1))
        fi
        podman rm -f "$name" > /dev/null
        podman rmi -f "localhost/$name" > /dev/null
    done
done
[[ $failures = 0 ]] || { echo "$failures failed" >&2; exit 1; }
echo "All passed"
