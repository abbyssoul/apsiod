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
# Compare apsiod with the NFS server of the Linux kernel, in a virtual machine: the same files on a file system in
# memory, the same client, and the same simulated networks. It changes the network and mounts things, so it only runs as
# the first process of a machine whose files are thrown away: use the script of 9p-serial.
#
#   COMMAND="exec bash $PWD/test/speed/compare.sh $PWD/build/Release/bin/apsiod" ../9p-serial/tests/vm/run.sh
#
# NETWORKS, SYSTEMS, ROUNDS, OPTIONS (of speed.py) and FUSE9P (the client in experiments/fuse) are taken from the
# environment of COMMAND.
set -u

[ $$ = 1 ] && [ "$(stat -f -c %T /)" = overlayfs ] \
	|| { echo "This is not the virtual machine for tests: see the start of $0" >&2; exit 2; }

here=$(dirname "$(realpath "$0")")
apsiod=$1
work=/run/speed
server=10.99.0.1
client=10.99.0.2
user=64121
mkdir -p $work /srv/files /mnt/test
cd $work || exit 1
trap 'echo "exit status: $?"; echo o > /proc/sysrq-trigger; while :; do :; done' EXIT

echo "alice:x:$user:$user::/srv/files:/bin/bash" >> /etc/passwd
echo "alice:x:$user:" >> /etc/group

modprobe -a veth sch_netem tls nfsd nfsv4 9p 9pnet_fd
# Without udev, nothing loads the fast ciphers for this processor: the kernel's TLS would be 20 times as slow
modprobe -a aesni_intel chacha20poly1305 || exit 1
modprobe brd rd_nr=1 rd_size=1572864
mkfs.ext4 -q /dev/ram0 && mount /dev/ram0 /srv/files && chown $user:$user /srv/files || exit 1

in_server() { ip netns exec server "$@"; }
ip netns add server
ip link add near type veth peer name far netns server
ip address add $client/24 dev near; ip link set near up
in_server ip address add $server/24 dev far; in_server ip link set far up; in_server ip link set lo up

network() {  # <name>: sets the delay of each direction, and prints what a connection then gets
	tc qdisc del dev near root 2> /dev/null; in_server tc qdisc del dev far root 2> /dev/null
	local offload=off
	case $1 in
	fast) offload=on ;;
	lan) set -- delay 300us rate 1gbit limit 100000 ;;
	wan) set -- delay 5ms rate 1gbit limit 100000 ;;
	esac
	ethtool -K near tso $offload gso $offload > /dev/null
	in_server ethtool -K far tso $offload gso $offload > /dev/null
	[ $offload = on ] && return
	tc qdisc add dev near root netem "$@"; in_server tc qdisc add dev far root netem "$@"
}

#
# Certificates, the same for both
#
new_key=(-newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2)
openssl req -x509 "${new_key[@]}" -subj /CN=ca -addext keyUsage=critical,keyCertSign,cRLSign \
	-keyout ca.key -out ca.crt 2> /dev/null
issue() {  # <name> <usage> <subject>
	openssl req -x509 "${new_key[@]}" -subj "/CN=$1" -CA ca.crt -CAkey ca.key -addext basicConstraints=critical,CA:FALSE \
		-addext "extendedKeyUsage=$2" -addext "subjectAltName=$3" -keyout "$1.key" -out "$1.crt" 2> /dev/null
}
issue server serverAuth IP:$server
issue alice clientAuth email:alice@example.org
chown $user server.key

#
# Servers
#
cat > apsiod.conf <<CONF
listen: tls:$server:5640
share: files /srv/files
auth: certificate
tls-certificate: $work/server.crt
tls-key: $work/server.key
tls-user-ca: $work/ca.crt
tls-user-domain: example.org
CONF
in_server setpriv --reuid $user --regid $user --clear-groups "$apsiod" --config $work/apsiod.conf > apsiod.log 2>&1 &

in_server python3 -u "$here/exports.py" /srv/files > exports.log 2>&1 &
in_server python3 -u "$here/handshakes.py" server.crt server.key ca.crt > handshakes-server.log 2>&1 &
python3 -u "$here/handshakes.py" alice.crt alice.key ca.crt > handshakes-client.log 2>&1 &
sleep 2
cat > start-nfsd.sh <<'NFSD'
mount -t nfsd nfsd /proc/fs/nfsd
echo 10 > /proc/fs/nfsd/nfsv4gracetime
echo "-2 -3" > /proc/fs/nfsd/versions  # version 3 would need rpcbind
echo "tcp 2049" > /proc/fs/nfsd/portlist
echo 16 > /proc/fs/nfsd/threads
exec sleep infinity  # it stops when nothing has this mounted
NFSD
in_server bash start-nfsd.sh > nfsd.log 2>&1 &
sleep 12  # files can not be opened during the grace period

nfs="mount -i -t nfs4 -o vers=4.2,proto=tcp,port=2049,addr=$server,clientaddr=$client"
nineps="${MOUNT_9PS:-mount.9ps} $server:/files /mnt/test \
	-o cert=$work/alice.crt,key=$work/alice.key,ca=$work/ca.crt,access=any"
fuse="${FUSE9P:-fuse9p} --allow-other --cert=$work/alice.crt --key=$work/alice.key --ca=$work/ca.crt $server:/files /mnt/test"
how_to_mount() {
	case $1 in
	nfs) echo "$nfs $server:/ /mnt/test" ;;
	nfs-mtls) echo "$nfs,xprtsec=mtls $server:/ /mnt/test" ;;
	9p) echo "$nineps" ;;
	9p-ktls) echo "$nineps,ktls" ;;
	9p-loose) echo "$nineps,cache=loose" ;;
	fuse) echo "$fuse" ;;  # The experiment in experiments/fuse, and without some of its ideas
	fuse-1) echo "$fuse --no-known-names --no-open-ahead --no-server-checks" ;;
	fuse-unordered) echo "$fuse --no-ordered" ;;
	fuse-no-news) echo "$fuse --no-news" ;;
	fuse-spin) echo "$fuse --spin=1000" ;;
	fuse-plain)
		echo "$fuse --no-batch --no-prefetch --window=0 --no-write-behind --no-known-names --no-open-ahead --no-server-checks"
		;;
	fuse-sync) echo "$fuse --sync-on-close" ;;
	esac
}

for round in $(seq "${ROUNDS:-1}"); do
	for network in ${NETWORKS:-fast lan wan}; do
		network "$network"
		[ "$round" = 1 ] && echo "network $network: $(ping -q -i 0.05 -c 20 $server | tail -1)"
		case $network in  # less to do where each request takes longer
		fast) options=(--size 256 --files 500 --requests 2000) ;;
		lan) options=(--size 128 --files 200 --requests 500) ;;
		wan) options=(--size 64 --files 50 --requests 100) ;;
		esac
		for system in ${SYSTEMS:-nfs nfs-mtls 9p 9p-ktls 9p-loose}; do
			timeout 200 python3 "$here/speed.py" --user $user --mount "$(how_to_mount "$system")" --unmount "umount /mnt/test" \
				--label "RESULT $network $system " "${options[@]}" ${OPTIONS:-} /mnt/test \
				|| { echo "FAILED $network $system"; umount -l /mnt/test; }
		done
	done
done
echo "encrypted by the kernel for: $(awk '/TlsTxSw|TlsRxSw/{print $1,$2}' /proc/net/tls_stat | tr "\n" " ")"
for log in *.log; do echo "$log:"; tail -n 5 "$log"; done
grep -E '^driver.*(gcm|poly)' /proc/crypto
