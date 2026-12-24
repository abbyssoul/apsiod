#!/bin/bash
#  Copyright 2026 Ivan Ryabov
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# Try real.sh in a virtual machine, with two network namespaces as the two computers. It checks that the server lets in
# only the client, and that nothing is left at the end. The figures mean nothing: there is one kernel, and little work.
#
#   COMMAND="exec bash $PWD/test/speed/rehearse.sh $PWD/build/Release/bin/apsiod" ../9p-serial/tests/vm/run.sh
set -u

[ $$ = 1 ] && [ "$(stat -f -c %T /)" = overlayfs ] \
	|| { echo "This is not the virtual machine for tests: see the start of $0" >&2; exit 2; }
trap 'echo "exit status: $?"; echo o > /proc/sysrq-trigger; while :; do :; done' EXIT

real=$(dirname "$(realpath "$0")")/real.sh
export APSIOD=$1 SERVER=10.99.0.1 CLIENT=10.99.0.2 ACCOUNT=alice ACCOUNT_ID=64121 FILES=/srv/disk/files
export RESULTS=/run/results IDLE=2 OPTIONS="--size 16 --files 30 --requests 50"
stranger=10.99.0.3
failures=0

check() {  # <what> <command>...
	if "${@:2}" > /run/check.log 2>&1; then
		echo "ok: $1"
	else
		echo "NOT OK: $1"; tail -n 20 /run/check.log; failures=$((failures + 1))
	fi
}
not() { ! "$@"; }

echo "alice:x:$ACCOUNT_ID:$ACCOUNT_ID::/:/bin/bash" >> /etc/passwd
echo "alice:x:$ACCOUNT_ID:" >> /etc/group
modprobe -a veth 9p 9pnet_fd aesni_intel
modprobe brd rd_nr=1 rd_size=524288
mkdir -p /srv/disk
mkfs.ext4 -q /dev/ram0 && mount /dev/ram0 /srv/disk || exit 1
ip netns add server
ip link add near type veth peer name far netns server
ip address add $CLIENT/24 dev near; ip address add $stranger/24 dev near; ip link set near up
# A process that keeps the "server" with its mounts, as those of "ip netns exec" end with it
ip netns exec server sleep infinity &
keeper=$!
sleep 0.5
export ON_SERVER="nsenter --target $keeper --mount --net sh"
in_server() { nsenter --target $keeper --mount --net "$@"; }
in_server ip address add $SERVER/24 dev far; in_server ip link set far up; in_server ip link set lo up
sleep 1

server() {  # <command of real.sh> [<setting>=<value>]...
	in_server env CERTIFICATES=/run/certificates/server "${@:2}" bash "$real" "$1"
}
connect() {  # <own address> <port>
	timeout 3 python3 -c "import socket, sys
socket.create_connection(('$SERVER', int(sys.argv[2])), 1, (sys.argv[1], 0))" "$@"
}
mount_nfs() {
	timeout 20 mount -i -t nfs4 -o vers=4.2,proto=tcp,port=2049,addr=$SERVER,clientaddr=$1,soft,timeo=20,retrans=1 \
		$SERVER:/ /mnt && ls /mnt && umount /mnt
}

cd /run || exit 1
check "makes certificates" bash "$real" certificates /run/certificates
check "the authority can issue no more" not test -e /run/certificates/ca.key

# If it can not start, it leaves nothing. In the last case, all is up before that is noticed
check "refuses a directory that exists" not server server-up FILES=/srv/disk
check "refuses root" not server server-up ACCOUNT=root
printf '#!/bin/sh\n[ "$1" = --version ]\n' > /run/broken; chmod 755 /run/broken
check "fails if apsiod does not run" not server server-up APSIOD=/run/broken
cp /run/check.log /run/failed.log
check "has undone everything then" grep "as it was" /run/failed.log

check "server-up" server server-up
check "refuses to start twice" not server server-up
check "the client gets to apsiod" connect $CLIENT 5640
check "the client gets to NFS" connect $CLIENT 2049
check "others do not get to apsiod" not connect $stranger 5640
check "others do not get to NFS" not connect $stranger 2049
check "the client can mount NFS" mount_nfs $CLIENT

check "disk" server disk
# Stands for sftp, which needs a server that is not here
mkdir /run/bin
printf '#!/bin/sh\nread -r what from to\n[ $what = rm ] || exec cp "$from" "$to"\n' > /run/bin/sftp
chmod 755 /run/bin/sftp
check "baselines" env PATH="/run/bin:$PATH" SFTP=me@server:/run SFTP_SIZE=8 bash "$real" baselines
export CERTIFICATES=/run/certificates/client
check "measure, cold" env ROUNDS=2 bash "$real" measure
check "measure, warm" env ROUNDS=1 MEMORY=warm SYSTEMS="nfs-mtls fuse-sync" bash "$real" measure
check "measure repeated work" env ROUNDS=1 MEMORY=warm SYSTEMS="nfs-mtls fuse-no-news fuse-sync" \
	OPTIONS="--files 30 --pause 1 --only again_list,again_read,again_git,again_missing,again_make" bash "$real" measure
check "no test has failed" not grep -E "FAILED|left out" $RESULTS
check "the client has no mounts left" not grep -E " nfs4 | fuse| 9p .*trans=fd" /proc/self/mounts
check "the client has no helper left" not pgrep -f "handshakes.py.*client.crt"
modprobe -r nfsv4 nfs  # Of the client, but here both have the same kernel
check "server-down" server server-down
check "nothing runs on the server" not pgrep -f "exports.py|handshakes.py|apsiod-speed"
check "nothing is left" not ls -d /run/apsiod-speed $FILES

# Without the firewall, NFS itself has to turn away others. And a file of somebody else is not deleted
check "server-up again" server server-up
in_server nft delete table inet apsiod_speed
ip address flush dev near; ip address add $stranger/24 dev near
check "without the firewall, others get to NFS" connect $stranger 2049
check "but it does not serve them" not mount_nfs $stranger
echo mine > $FILES/other
check "server-down says that something is left" not server server-down
check "and leaves it" grep mine $FILES/other

python3 "$(dirname "$real")/table.py" $RESULTS
[ $failures = 0 ]
