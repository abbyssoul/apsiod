#!/bin/bash
# Runs in a container that is thrown away, see test-install.sh
# usage: test-inside.sh install|use deb|archive
set -Eeuo pipefail
trap 'echo "line $LINENO: $BASH_COMMAND failed" >&2' ERR
export DEBIAN_FRONTEND=noninteractive
step=$1 kind=$2

say() { echo "  $*"; }
quiet() { "$@" > /tmp/log 2>&1 || { cat /tmp/log; return 1; }; }

unpack() {
    mkdir -p /tmp/archive
    tar -xzf /packages/apsiod-*-linux-"$(uname -m)".tar.gz -C /tmp/archive --strip-components=1
}

if [[ $step = install ]]; then
    if command -v apt-get > /dev/null; then
        quiet apt-get update
        # What an ordinary system has, and minimal images do not
        quiet apt-get install -y --no-install-recommends systemd-sysv openssl procps
        if [[ $kind = deb ]]; then
            arch=$(dpkg --print-architecture)
            quiet apt-get install -y --no-install-recommends /packages/apsiod_*_"$arch".deb /packages/apsiod-client_*_"$arch".deb
        else
            quiet apt-get install -y --no-install-recommends fuse3
        fi
    else
        quiet dnf install -y systemd openssl procps-ng util-linux fuse3 diffutils
    fi
    if [[ $kind = archive ]]; then
        unpack
        quiet /tmp/archive/install.sh
    fi
    # They use up what one user may have of inotify, in containers of a desktop
    systemctl mask -q systemd-resolved systemd-homed systemd-oomd systemd-networkd
    say "installed"
    exit
fi

for _ in $(seq 60); do
    state=$(systemctl is-system-running 2> /dev/null || true)
    [[ $state != running && $state != degraded ]] || break
    sleep 0.5
done
systemctl daemon-reload
id apsiod > /dev/null 2>&1 || systemd-sysusers  # An archive that was installed before systemd ran
id apsiod > /dev/null
[[ -d /etc/apsiod ]]

# Accounts and certificates, as docs/setup.md has them
useradd -m alice
echo "from the server" > /home/alice/file
chown -R alice: /home/alice
mkdir /certs && cd /certs
issue() {  # <name> <authority> <subject> <usage>
    openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout "$1.key" -subj "/CN=$1" -out "$1.csr"
    printf 'subjectAltName=%s\nextendedKeyUsage=%s\n' "$3" "$4" > "$1.ext"
    openssl x509 -req -in "$1.csr" -CA "$2.crt" -CAkey "$2.key" -CAcreateserial -days 2 -extfile "$1.ext" -out "$1.crt"
}
for authority in servers users; do
    quiet openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout $authority.key -days 2 \
        -subj "/CN=$authority" -out $authority.crt
done
quiet issue server servers DNS:localhost serverAuth
quiet issue alice users email:alice@example.org clientAuth
install -m 644 server.crt /etc/apsiod
install -m 644 users.crt /etc/apsiod/users-ca.crt
install -m 600 -o alice server.key /etc/apsiod/alice.key
install -m 600 -o apsiod server.key /etc/apsiod/server.key
chown alice alice.key

prefix=/usr
[[ $kind = deb ]] || prefix=/usr/local
examples=$prefix/share/apsiod/examples
PATH=$PATH:/usr/local/sbin:/usr/sbin

as_alice() { runuser -u alice -- "$@"; }
options=cert=/certs/alice.crt,key=/certs/alice.key,ca=/certs/servers.crt

use_mounts() {  # <what>
    install -d -o alice /mnt/alice
    for _ in $(seq 20); do  # The gateway needs a moment to start the daemon
        as_alice "$prefix/sbin/mount.9pfuse" localhost:/home /mnt/alice -o $options && break
        sleep 0.5
    done
    [[ $(as_alice cat /mnt/alice/file) = "from the server" ]]
    as_alice bash -c 'head -c 3000000 /dev/urandom > /mnt/alice/large && sync /mnt/alice/large'
    cmp <(as_alice cat /mnt/alice/large) /home/alice/large
    grep -q ' /mnt/alice fuse.9pfuse ' /proc/mounts
    as_alice fusermount3 -u /mnt/alice
    say "$1: mount.9pfuse"
    # The kernel of the computer may not have 9P, so this only connects and asks the server
    as_alice "$prefix/sbin/mount.9ps" localhost:/home /mnt/alice -o $options -f > /dev/null
    say "$1: mount.9ps"
    mount -t 9pfuse localhost:/home /mnt/alice -o $options,allow_other,_netdev
    [[ $(as_alice cat /mnt/alice/file) = "from the server" ]]
    umount /mnt/alice
    say "$1: mount -t 9pfuse"
}

# The example works after nothing but the changes that it asks for
cp "$examples/example.conf" /etc/apsiod/alice.conf
as_alice "$prefix/sbin/apsiod" --check --config /etc/apsiod/alice.conf
systemctl enable -q --now apsiod@alice
use_mounts "one user"
systemctl reload apsiod@alice
systemctl disable -q --now apsiod@alice

cp "$examples/gateway.conf" "$examples/users.conf" /etc/apsiod
systemctl enable -q --now apsiod-gateway apsiod-user@alice.socket
use_mounts "gateway"
[[ $(ps -o user= -C apsiod | sort | tr -d ' ' | tr '\n' ' ') = "alice apsiod " ]]

if [[ $kind = deb ]]; then
    man_pages=(/usr/share/man/man8/{apsiod,mount.9ps,mount.9pfuse}.8*)
    # Images for containers leave out manual pages, so look into the packages
    [[ -e ${man_pages[0]} ]] || dpkg -L apsiod apsiod-client | grep -c 'man[58]/' | grep -qx 4
    pid=$(systemctl show -P MainPID apsiod-gateway)
    quiet apt-get install -y --reinstall /packages/apsiod_*_"$(dpkg --print-architecture)".deb
    [[ $(systemctl show -P MainPID apsiod-gateway) = "$pid" ]]
    say "an update leaves services alone"
    quiet apt-get remove -y apsiod apsiod-client
    systemctl is-active -q apsiod-gateway && exit 1
    [[ -L /etc/systemd/system/multi-user.target.wants/apsiod-gateway.service ]]
    quiet apt-get purge -y apsiod apsiod-client
    [[ ! -L /etc/systemd/system/multi-user.target.wants/apsiod-gateway.service ]]
else
    unpack
    quiet /tmp/archive/install.sh --uninstall
    systemctl is-active -q apsiod-gateway && exit 1
    [[ ! -L /sbin/mount.9ps && ! -e /usr/local/sbin/apsiod && ! -e /usr/local/share/apsiod ]]
fi
[[ -f /etc/apsiod/alice.key ]]
pgrep -x apsiod > /dev/null && exit 1
say "removed"
