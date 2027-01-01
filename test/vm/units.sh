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
# Test the installed systemd units with real accounts and mounts, in a virtual machine. It adds accounts and services,
# so it only runs as the first process of a machine whose files are thrown away: use the script of 9p-serial.
#
#   COMMAND="exec bash $PWD/test/vm/units.sh $PWD/build/Release" ../9p-serial/tests/vm/run.sh
set -u

files=/opt/apsiod-test
marker=/run/apsiod-test

if [ $$ = 1 ] && [ "$(stat -f -c %T /)" = overlayfs ]; then
	build=$1
	mkdir -p $files
	cp "$0" $files/units.sh
	cmake --install "$build" --prefix /usr/local > $files/install.log || cat $files/install.log > /dev/ttyS0
	touch $marker
	: > /etc/fstab
	cat > /etc/systemd/system/apsiod-test.service <<-UNIT
		[Unit]
		DefaultDependencies=no
		After=dbus.socket
		Wants=dbus.socket
		[Service]
		Type=oneshot
		ExecStart=/bin/bash $files/units.sh
	UNIT
	systemctl mask -q cups.service cups.socket apparmor.service 2> /dev/null
	exec /usr/lib/systemd/systemd --unit=apsiod-test.service --show-status=no
fi

[ -e $marker ] || { echo "This is not the virtual machine for tests: see the start of $0" >&2; exit 2; }
exec > /dev/ttyS0 2>&1
cd $files || exit 1
failures=0

expect() {  # <what> <command...>
	local what=$1
	shift
	if "$@"; then
		echo "PASS $what"
	else
		echo "FAIL $what"
		failures=$((failures + 1))
	fi
}

refuse() { ! "$@" 2> /dev/null; }

is_state() { [ "$(systemctl is-active "$1")" = "$2" ]; }

# Wait up to five seconds, as clients and services end on their own time.
eventually() {
	for _ in {1..50}; do
		"$@" && return
		sleep 0.1
	done
	return 1
}

#
# Accounts and certificates
#
mkdir -p /run/accounts/etc
systemd-sysusers --root=/run/accounts - < /usr/local/lib/sysusers.d/apsiod.conf 2> /dev/null
expect "the package defines the account of the gateway" grep -q '^apsiod:' /run/accounts/etc/passwd

# The tools for accounts need files that only root can read outside, and that are missing here
add_account() {  # <name> <id> <home>
	echo "$1:x:$2:$2::$3:/bin/bash" >> /etc/passwd
	echo "$1:x:$2:" >> /etc/group
}
add_account apsiod 64120 /
id=64121
for user in alice bob carol; do
	add_account $user $id /run/$user
	install -d -m 700 -o $user -g $user /run/$user
	id=$((id + 1))
done
echo "team:x:64130:alice,bob,carol" >> /etc/group
install -d -o root -g team -m 2770 /run/projects

new_key=(-newkey ed25519 -nodes -days 2)
for name in servers users; do
	openssl req -x509 "${new_key[@]}" -subj "/CN=$name" -addext keyUsage=critical,keyCertSign,cRLSign \
		-keyout $name-ca.key -out $name-ca.crt 2> /dev/null
done
issue() {  # <name> <authority> <usage> <subject>
	openssl req -x509 "${new_key[@]}" -subj "/CN=$1" -CA "$2-ca.crt" -CAkey "$2-ca.key" \
		-addext basicConstraints=critical,CA:FALSE -addext "extendedKeyUsage=$3" -addext "subjectAltName=$4" \
		-keyout "$1.key" -out "$1.crt" 2> /dev/null
}
issue server servers serverAuth DNS:localhost,IP:127.0.0.1
for user in alice bob carol; do issue $user users clientAuth email:$user@example.org; done

install -d /etc/apsiod
install -m 644 server.crt users-ca.crt /etc/apsiod
install -m 600 -o apsiod server.key /etc/apsiod
examples=/usr/local/share/apsiod/examples
install -m 644 $examples/gateway.conf $examples/users.conf /etc/apsiod
echo "share: projects /run/projects" >> /etc/apsiod/users.conf

mount_as() {  # <user> <share> <mountpoint> [port]
	mkdir -p "$3"
	timeout 20 mount -t 9ps "localhost:/$2" "$3" \
		-o "cert=$files/$1.crt,key=$files/$1.key,ca=$files/servers-ca.crt,port=${4:-5640},access=any"
}

#
# Several users behind the gateway
#
systemctl daemon-reload
expect "settings of the gateway are good" runuser -u apsiod -- apsiod --check --config /etc/apsiod/gateway.conf
expect "settings of users are good" runuser -u alice -- apsiod --check --config /etc/apsiod/users.conf
expect "the gateway starts" systemctl start apsiod-gateway
expect "users are enabled" systemctl enable -q --now apsiod-user@alice.socket apsiod-user@bob.socket
expect "nothing runs for a user before they connect" is_state apsiod-user@alice.service inactive

expect "alice mounts" mount_as alice home /run/m/alice
expect "bob mounts at the same time" mount_as bob home /run/m/bob
expect "a user who is not enabled does not" refuse mount_as carol home /run/m/carol
expect "a user can not mount for another" refuse mount -t 9ps localhost:/home /run/m/carol \
	-o "cert=$files/alice.crt,key=$files/alice.key,ca=$files/servers-ca.crt,uname=bob,access=any"

echo "of alice" > /run/m/alice/mine
echo "of bob" > /run/m/bob/mine
expect "each has their own home" [ "$(cat /run/alice/mine /run/bob/mine)" = $'of alice\nof bob' ]
expect "files belong to who made them" [ "$(stat -c %U /run/alice/mine /run/bob/mine)" = $'alice\nbob' ]
expect "large files arrive" bash -c \
	'head -c 50000000 /dev/urandom > /run/m/alice/large && cmp /run/m/alice/large /run/alice/large'

mount_as alice projects /run/m/alice-projects
mount_as bob projects /run/m/bob-projects
(umask 007; echo shared > /run/m/alice-projects/shared; umask 077; echo secret > /run/m/alice-projects/secret)
expect "a group shares files" [ "$(cat /run/m/bob-projects/shared)" = shared ]
expect "but not those of one user" refuse cat /run/m/bob-projects/secret

user_of() { ps -o user= -p "$(systemctl show -p MainPID --value "$1")"; }
expect "the gateway is not root" [ "$(user_of apsiod-gateway)" = apsiod ]
expect "each daemon is its user" [ "$(user_of apsiod-user@alice) $(user_of apsiod-user@bob)" = "alice bob" ]
expect "no daemon is root" refuse pgrep -u root -x apsiod
expect "users can not read the private key" refuse runuser -u alice -- cat /etc/apsiod/server.key
connect='import socket, sys; socket.socket(socket.AF_UNIX).connect("/run/apsiod/users/" + sys.argv[1])'
expect "the gateway can connect to a user" runuser -u apsiod -- python3 -c "$connect" bob
expect "users can not connect to each other" refuse runuser -u alice -- python3 -c "$connect" bob

expect "bob is disabled" systemctl disable -q --now apsiod-user@bob.socket
expect "the daemon of bob stops" eventually is_state apsiod-user@bob.service inactive
expect "the mount of bob ends" refuse timeout 10 cat /run/m/bob/mine
expect "bob can not mount again" refuse mount_as bob home /run/m/carol
expect "alice goes on" cmp /run/m/alice/mine /run/alice/mine

expect "the daemon of alice is killed" systemctl kill -s KILL apsiod-user@alice.service
umount -l /run/m/alice /run/m/alice-projects
expect "alice mounts again" eventually mount_as alice home /run/m/alice
expect "the gateway restarts" systemctl restart apsiod-gateway
umount -l /run/m/alice
expect "alice mounts after that too" mount_as alice home /run/m/alice
expect "the gateway reloads" systemctl reload apsiod-gateway
expect "alice goes on after a reload" cmp /run/m/alice/mine /run/alice/mine

#
# A daemon of one user, without the gateway
#
install -m 600 -o carol server.key /etc/apsiod/carol.key
sed -e 's|^listen:.*|listen: tls:[::]:5641\nlisten: unix:/run/apsiod/carol/socket|' -e 's|/home/alice|/run/carol|' \
	-e 's|^auth:.*|auth: certificate, local|' -e 's|alice.key|carol.key|' $examples/example.conf \
	> /etc/apsiod/carol.conf
expect "settings of carol are good" runuser -u carol -- apsiod --check --config /etc/apsiod/carol.conf
expect "carol's daemon starts" systemctl start apsiod@carol
expect "carol mounts" mount_as carol home /run/m/carol 5641
expect "carol writes" bash -c 'echo x > /run/m/carol/x && cmp /run/m/carol/x /run/carol/x'
mkdir -p /run/m/unix
expect "root mounts the socket for carol" mount -i -t 9p /run/apsiod/carol/socket /run/m/unix \
	-o trans=unix,version=9p2000.L,uname=carol,aname=home,access=any
expect "with the same files" cmp /run/m/unix/x /run/carol/x
umount /run/m/carol /run/m/unix

override=/etc/systemd/system/apsiod@carol.service.d
mkdir -p $override
printf '[Service]\nReadOnlyPaths=/run/carol\n' > $override/test.conf
systemctl daemon-reload
expect "a restart works after clients" systemctl restart apsiod@carol
expect "carol mounts a read-only share" mount_as carol home /run/m/carol 5641
expect "it can be read" cmp /run/m/carol/x /run/carol/x
expect "it can not be written" refuse touch /run/m/carol/y
umount /run/m/carol
printf '[Service]\nUMask=0002\n' > $override/test.conf
systemctl daemon-reload
systemctl restart apsiod@carol
mount_as carol home /run/m/carol 5641
(umask 002; mkdir /run/m/carol/group)
expect "the umask can be set" [ "$(stat -c %a /run/carol/group)" = 775 ]
umount /run/m/carol

systemctl kill -s KILL apsiod@carol
sleep 6  # RestartSec and a little more, but a busy computer can take longer
for _ in $(seq 40); do is_state apsiod@carol active && break; sleep 0.5; done
expect "it starts again after a crash" is_state apsiod@carol active
systemctl stop apsiod@carol
expect "it stops well" [ "$(systemctl show -p Result --value apsiod@carol)" = success ]
expect "it leaves nothing behind" [ ! -e /run/apsiod/carol ]
expect "the sockets of others stay" [ -S /run/apsiod/users/alice ]
echo mistake >> /etc/apsiod/carol.conf
expect "a mistake stops the start" refuse systemctl start apsiod@carol
sleep 6
expect "which is not tried again" [ "$(systemctl show -p NRestarts --value apsiod@carol)" = 0 ]

[ $failures = 0 ] || journalctl -u 'apsiod*' --no-pager -o short-monotonic | cut -c1-220 | tail -120
echo "failures: $failures"
echo "exit status: $((failures > 0))"
systemctl poweroff --force
