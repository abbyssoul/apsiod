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
# Compare apsiod with the NFS server of the Linux kernel on two computers. The plan is docs/real-machines.md.
#
#   real.sh certificates <directory>   on the client: makes <directory>/{server,client}
#   real.sh server-up                  on the server, as root
#   real.sh disk                       on the server, as root: its disk without a network
#   real.sh baselines                  on the client: the network without a file server
#   real.sh measure                    on the client, as root
#   real.sh server-down                on the server, as root: undoes server-up, and checks that
#
# The server needs the files of this directory, <directory>/server, the binary of apsiod, and Python. Nothing is
# installed there. The settings are taken from the environment, and paths must not have spaces:
#
#   SERVER, CLIENT  addresses of the two
#   ACCOUNT         account on the server that owns the files and runs apsiod: it has to exist, and not be root
#   ACCOUNT_ID      its number, for the client
#   CERTIFICATES    <directory>/server or <directory>/client
#   APSIOD          the binary
#   OTHER_APSIOD    for "server-up", if wanted: a second binary, to compare two versions. It is the system fuse-other
#   FILES           directory on the disk to measure: server-up creates it, and server-down removes it
#   RESULTS         file that results are added to: table.py shows them
#   ON_SERVER       for "measure", a command that starts a shell on the server which reads commands from its input, as
#                   root, e.g. "sudo -u me ssh server.example sudo sh"
#   MEMORY          "cold", which empties the memory of the server before each test, or "warm"
#   SYSTEMS, ROUNDS, OPTIONS (of speed.py), MOUNT_9PS, FUSE9P
#   SFTP            for "baselines", if wanted, e.g. "me@server.example:/srv/directory"
set -u

here=$(dirname "$(realpath "$0")")
state=/run/apsiod-speed
nfsd=/proc/fs/nfsd
tls_port=5640
other_port=5641  # Of OTHER_APSIOD
nfs_port=2049
our_modules='^(nfsd|nfs_acl|lockd|auth_rpcgss|grace|sunrpc|nfs_localio|nfs_ssc|rpcsec_gss_krb5|tls)$'
helper=
mnt=

fail() { echo "real.sh: $*" >&2; exit 1; }
need() { local name; for name in "$@"; do [ -n "${!name:-}" ] || fail "set $name"; done; }
need_root() { [ "$(id -u)" = 0 ] || fail "this has to run as root"; }

certificates() {
	need SERVER ACCOUNT
	umask 077
	mkdir "$1" "$1/server" "$1/client" && cd "$1" || exit 1
	local new_key=(-newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days "${DAYS:-4}")
	local issue=(openssl req -x509 "${new_key[@]}" -CA ca.crt -CAkey ca.key -addext basicConstraints=critical,CA:FALSE)
	openssl req -x509 "${new_key[@]}" -subj "/CN=apsiod speed test" -addext keyUsage=critical,keyCertSign,cRLSign \
		-keyout ca.key -out ca.crt 2> /dev/null \
		&& "${issue[@]}" -subj /CN=server -addext extendedKeyUsage=serverAuth -addext "subjectAltName=IP:$SERVER" \
			-keyout server/server.key -out server/server.crt 2> /dev/null \
		&& "${issue[@]}" -subj /CN=client -addext extendedKeyUsage=clientAuth \
			-addext "subjectAltName=email:$ACCOUNT@speed.test" \
			-keyout client/client.key -out client/client.crt 2> /dev/null \
		|| fail "openssl has failed"
	cp ca.crt server/ && cp ca.crt client/ && rm ca.key  # Nobody can issue more
	echo "copy $1/server to the server"
}

#
# Server
#

# All that server-up may change, to compare before and after
snapshot() {
	echo "ports:"; ss -Hltn | awk '{print $4}' | sort -u
	echo "mounts:"; awk '{print $2, $3}' /proc/self/mounts | grep -vE "^/run/(user|credentials)" | sort
	echo "firewall:"; command -v nft > /dev/null && nft list tables 2> /dev/null
	echo "nfsd:"; [ -e $nfsd/threads ] && cat $nfsd/threads $nfsd/versions $nfsd/nfsv4gracetime
	echo "modules:"; awk '{print $1}' /proc/modules | grep -E "$our_modules" | sort
	echo "files:"; ls -d "$FILES" 2> /dev/null
}

started_at() { sed 's/.*) //' "/proc/$1/stat" 2> /dev/null | cut -d " " -f 20; }

start() {  # <name> <command>...: in the background, until server-down
	setsid "${@:2}" > "$state/$1.log" 2>&1 < /dev/null &
	echo "$! $(started_at $!)" > "$state/$1.pid"
}

# The program, or a copy if the account may not run it. Not always a copy, as no program can run from some /run
usable() {  # <program> <name of the copy>
	if "${as_account[@]}" test -x "$1"; then
		realpath "$1"
	else
		install -m 755 "$1" "$state/$2" && echo "$state/$2"
	fi
}

is_running() {  # <pid file>: with the time of its start, as numbers are used again
	local pid begin
	read -r pid begin < "$1"
	[ -n "$begin" ] && [ "$begin" = "$(started_at "$pid")" ]
}

undo_and_exit() {
	echo "server-up has failed: undoing it" >&2
	tail -n 5 $state/*.log >&2
	server_down
	exit 1
}

server_up() {
	need_root
	need SERVER CLIENT ACCOUNT FILES APSIOD CERTIFICATES
	[ ! -e $state ] || fail "it is up already: run server-down first"
	[[ $FILES = /*/* ]] || fail "FILES has to be a full path"
	[ ! -e "$FILES" ] || fail "$FILES exists: choose a directory that does not"
	[ -d "$(dirname "$FILES")" ] || fail "$(dirname "$FILES") does not exist"
	id "$ACCOUNT" > /dev/null || exit 1
	[ "$(id -u "$ACCOUNT")" != 0 ] || fail "ACCOUNT must not be root"
	"$APSIOD" --version > /dev/null || fail "$APSIOD does not run here"
	! pgrep -x "rpc.mountd|tlshd" > /dev/null || fail "NFS or its TLS service runs here already"
	[ "$(cat $nfsd/threads 2> /dev/null || echo 0)" = 0 ] || fail "NFS is served here already"
	[ -z "$(ss -Hltn "sport = :$tls_port or sport = :$other_port or sport = :$nfs_port")" ] \
		|| fail "port $tls_port, $other_port or $nfs_port is in use"

	mkdir -m 711 $state || exit 1
	declare -p SERVER CLIENT ACCOUNT FILES > $state/settings
	awk '{print $1}' /proc/modules > $state/modules
	snapshot > $state/before
	trap undo_and_exit EXIT
	trap 'exit 1' INT TERM
	set -e
	local group own=$state/apsiod pid
	group=$(id -g "$ACCOUNT")
	install -d -m 755 -o "$ACCOUNT" -g "$group" "$FILES"

	# Only the client gets to the ports, as NFS believes it about who the user is
	if command -v nft > /dev/null; then
		nft -f - <<-RULES
			table inet apsiod_speed {
				chain input {
					type filter hook input priority -10; policy accept;
					ip saddr != $CLIENT tcp dport { $tls_port, $other_port, $nfs_port } drop
					meta nfproto ipv6 tcp dport { $tls_port, $other_port, $nfs_port } drop
				}
			}
		RULES
	else
		echo "without nft, others can connect. They are not served: NFS checks the address, apsiod the certificate" >&2
	fi

	install -d -m 700 -o "$ACCOUNT" $own
	install -m 600 -o "$ACCOUNT" "$CERTIFICATES"/{ca.crt,server.crt,server.key} $own
	local as_account=(setpriv --reuid "$ACCOUNT" --regid "$group" --clear-groups --no-new-privs)
	cat > $own/apsiod.conf <<-CONF
		listen: tls:$SERVER:$tls_port
		share: files $FILES
		auth: certificate
		tls-certificate: $own/server.crt
		tls-key: $own/server.key
		tls-user-ca: $own/ca.crt
		tls-user-domain: speed.test
	CONF
	start apsiod "${as_account[@]}" "$(usable "$APSIOD" binary)" --config $own/apsiod.conf
	if [ -n "${OTHER_APSIOD:-}" ]; then
		sed "s/^listen: .*/listen: tls:$SERVER:$other_port/" $own/apsiod.conf > $own/other.conf
		start other "${as_account[@]}" "$(usable "$OTHER_APSIOD" other-binary)" --config $own/other.conf
	fi

	modprobe -a nfsd tls
	if ! mountpoint -q $nfsd; then
		mount -t nfsd nfsd $nfsd
		touch $state/mounted
	fi
	cat $nfsd/nfsv4gracetime > $state/gracetime
	cat $nfsd/versions > $state/versions
	start exports python3 -u "$here/exports.py" "$FILES" "client=$CLIENT"
	start handshakes python3 -u "$here/handshakes.py" $own/server.crt $own/server.key $own/ca.crt
	sleep 1
	echo 10 > $nfsd/nfsv4gracetime
	echo "-2 -3" > $nfsd/versions  # Version 3 would need rpcbind
	echo "tcp $nfs_port" > $nfsd/portlist
	echo 16 > $nfsd/threads
	if command -v iperf3 > /dev/null; then start iperf3 iperf3 --server --bind "$SERVER"; fi
	sleep 12  # Files can not be opened during the grace period
	for pid in $state/*.pid; do is_running "$pid" || fail "$(basename "$pid" .pid) does not run"; done
	set +e
	trap - EXIT
	echo "up, for $CLIENT only. Use ACCOUNT_ID=$(id -u "$ACCOUNT")"
}

server_down() {
	need_root
	[ -e $state/settings ] || fail "it is not up"
	set +e
	# shellcheck disable=SC1091
	. $state/settings
	local file pid cache module status=0
	if [ -e $state/versions ]; then
		echo 0 > $nfsd/threads
		cat $state/versions > $nfsd/versions
		cat $state/gracetime > $nfsd/nfsv4gracetime
	fi
	for file in $state/*.pid; do
		[ -e "$file" ] && is_running "$file" || continue
		read -r pid _ < "$file"
		kill "$pid"
		for _ in $(seq 50); do is_running "$file" || break; sleep 0.1; done
		is_running "$file" && kill -KILL "$pid"
	done
	for cache in nfsd.fh nfsd.export auth.unix.ip; do  # The kernel forgets what it was told
		[ -e $state/versions ] && [ -e /proc/net/rpc/$cache/flush ] && date +%s > /proc/net/rpc/$cache/flush
	done
	[ -e $state/mounted ] && umount $nfsd
	command -v nft > /dev/null && nft list table inet apsiod_speed > /dev/null 2>&1 && nft delete table inet apsiod_speed
	# Only what the tests make. If there is more, somebody else has put it there
	if [ -d "$FILES" ]; then
		[ -d "${FILES:?}/speed-test" ] && rm -r --one-file-system -- "${FILES:?}/speed-test"
		rmdir -- "$FILES" || echo "look at what is in $FILES, and remove it" >&2
	fi
	for _ in 1 2 3 4; do  # Modules that were not there, each after those that use it
		awk '{print $1}' /proc/modules | grep -E "$our_modules" | grep -vxFf $state/modules | while read -r module; do
			rmmod "$module" 2> /dev/null
		done
	done
	if snapshot | diff $state/before -; then
		echo "down, and everything is as it was"
	else
		echo "down, but the lines above differ (<: before, >: now)" >&2
		status=1
	fi
	rm -r $state
	return $status
}

disk() {
	need_root
	[ -e $state/settings ] || fail "run server-up first"
	need RESULTS
	# shellcheck disable=SC1091
	. $state/settings
	mnt=$state/mnt
	mkdir -p $mnt
	# shellcheck disable=SC2086
	python3 "$here/speed.py" --user "$(id -u "$ACCOUNT")" --mount "mount --bind $FILES $mnt" --unmount "umount $mnt" \
		--cold --label "RESULT cold 1 disk " \
		${OPTIONS:---size 1024 --files 500} $mnt | tee -a "$RESULTS"
	local status=${PIPESTATUS[0]}
	rmdir $mnt
	return "$status"
}

#
# Client
#

result() { echo "$*" | tee -a "$RESULTS"; }

baselines() {
	need SERVER RESULTS
	local reply name file remote command begin size=${SFTP_SIZE:-1024}
	reply=$(ping -q -i 0.2 -c 25 "$SERVER") || fail "$SERVER does not answer"
	result "RESULT cold 1 network ping $(echo "$reply" | awk -F/ '/^rtt/ {printf "%.0f", $5 * 1000}') us"
	for name in write read; do
		command -v iperf3 > /dev/null || { echo "left out: iperf3 is not installed" >&2; break; }
		if [ $name = read ]; then set -- --reverse; else set --; fi
		reply=$(iperf3 --client "$SERVER" --time 5 --json "$@") || { echo "left out: no iperf3 on the server" >&2; break; }
		result "RESULT cold 1 network $name $(echo "$reply" | python3 -c \
			'import json, sys; print(round(json.load(sys.stdin)["end"]["sum_received"]["bits_per_second"] / 8e6, 1))') MB/s"
	done
	[ -n "${SFTP:-}" ] || return 0
	remote=${SFTP#*:}/apsiod-speed-sftp
	file=$(mktemp) || exit 1
	head -c "${size}M" /dev/urandom > "$file"
	for name in write read; do
		if [ $name = write ]; then command="put $file $remote"; else command="get $remote $file"; fi
		begin=$(date +%s%N)
		echo "$command" | sftp -q -b - "${SFTP%%:*}" > /dev/null || { echo "sftp has failed" >&2; break; }
		result "RESULT cold 1 sftp $name $((size * 1048576 * 1000 / ($(date +%s%N) - begin))) MB/s"
	done
	echo "rm $remote" | sftp -q -b - "${SFTP%%:*}" > /dev/null
	rm "$file"
}

clean_client() {
	mountpoint -q "$mnt" && umount -l "$mnt"
	rmdir "$mnt"
	[ -z "$helper" ] || kill "$helper"
}

measure() {
	need_root
	need SERVER CERTIFICATES ON_SERVER ACCOUNT_ID RESULTS
	local client nfs tls fuse round shift system wanted systems=() cold=() stat first last idle=${IDLE:-10}
	local memory=${MEMORY:-cold}
	stat="echo 'head -n 1 /proc/stat' | $ON_SERVER"
	case $memory in
	cold) cold=(--cold) ;;
	warm) ;;
	*) fail "MEMORY is cold or warm" ;;
	esac
	[ "$(echo "test -e $state/settings && id -u" | $ON_SERVER)" = 0 ] || fail "ON_SERVER is not root, or the server is not up"
	CERTIFICATES=$(realpath "$CERTIFICATES")
	client=$(ip route get "$SERVER" | sed -n 's/.* src \([^ ]*\).*/\1/p')
	mnt=$(mktemp -d) || exit 1
	chmod 755 "$mnt"
	trap clean_client EXIT
	trap 'exit 1' INT TERM

	nfs="mount -i -t nfs4 -o vers=4.2,proto=tcp,port=$nfs_port,addr=$SERVER,clientaddr=$client"
	tls="cert=$CERTIFICATES/client.crt,key=$CERTIFICATES/client.key,ca=$CERTIFICATES/ca.crt"
	fuse="${FUSE9P:-mount.9pfuse} --allow-other --${tls//,/ --} $SERVER:/files $mnt"
	declare -A how=(
		[nfs]="$nfs $SERVER:/ $mnt"
		[nfs-mtls]="$nfs,xprtsec=mtls $SERVER:/ $mnt"
		[9p]="${MOUNT_9PS:-mount.9ps} $SERVER:/files $mnt -o $tls,access=any"
		[fuse]="$fuse"
		[fuse-sync]="$fuse --sync-on-close"
		[fuse-no-news]="$fuse --sync-on-close --no-news"
		[fuse-other]="$fuse --sync-on-close --port=$other_port"
	)

	# Leave out what does not work here
	modprobe -a nfsv4 tls 2> /dev/null
	read -r -a wanted <<< "${SYSTEMS:-nfs nfs-mtls fuse-sync fuse 9p}"
	for system in "${wanted[@]}"; do
		[ -n "${how[$system]:-}" ] || fail "there is no system $system"
		if [ "$system" = nfs-mtls ]; then
			! pgrep -x tlshd > /dev/null || fail "tlshd runs here: stop it, as it would use other certificates"
			python3 -u "$here/handshakes.py" "$CERTIFICATES"/client.{crt,key} "$CERTIFICATES/ca.crt" > /dev/null &
			helper=$!
			sleep 1
		fi
		if timeout 60 bash -c "${how[$system]}" && mountpoint -q "$mnt" && umount "$mnt"; then
			systems+=("$system")
		else
			result "# left out, as it can not be mounted: $system"
		fi
	done
	[ ${#systems[@]} -gt 0 ] || fail "nothing to measure"

	first=$(bash -c "$stat"); sleep "$idle"; last=$(bash -c "$stat")
	result "# $(date --utc +%FT%TZ) $memory. Other programs keep this many processors of the server busy:" \
		"$(printf '%s\n' "$first" "$last" | awk -v ticks="$(getconf CLK_TCK)" -v seconds="$idle" \
			'{busy = $2 + $3 + $4 + $7 + $8 + $9; if (NR == 2) printf "%.2f", (busy - old) / ticks / seconds; old = busy}')"

	for round in $(seq "${ROUNDS:-5}"); do
		for shift in "${!systems[@]}"; do  # Another order in each round
			system=${systems[$(((shift + round - 1) % ${#systems[@]}))]}
			# shellcheck disable=SC2086
			timeout "${TIMEOUT:-900}" python3 "$here/speed.py" --user "$ACCOUNT_ID" --mount "${how[$system]}" \
				--unmount "umount $mnt" --server "$ON_SERVER" "${cold[@]}" \
				--label "RESULT $memory $round $system " ${OPTIONS:---size 1024 --files 500} "$mnt" | tee -a "$RESULTS"
			[ "${PIPESTATUS[0]}" = 0 ] && continue
			result "FAILED $memory $round $system"
			mountpoint -q "$mnt" && umount -l "$mnt"
		done
	done
}

case ${1:-} in
certificates) certificates "${2:?directory}" ;;
server-up) server_up ;;
server-down) server_down ;;
disk) disk ;;
baselines) baselines ;;
measure) measure ;;
*) sed -n '/^# Compare/,/^set -u/p' "$0" | sed '$d; s/^# \?//'; exit 2 ;;
esac
