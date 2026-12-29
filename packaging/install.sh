#!/bin/sh
# Installs what is in this archive under /usr/local, or removes it.
# usage: sudo ./install.sh [server] [client]    both without arguments
#        sudo ./install.sh --uninstall
set -eu
umask 022

here=$(cd "$(dirname "$0")" && pwd)
prefix=/usr/local  # The services have this path in them
lists=$prefix/share/apsiod

fail() {
	echo "install.sh: $*" >&2
	exit 1
}

# mount(8) looks for its helpers in /sbin only
unlink_helpers() {
	for name in mount.9ps mount.9pfuse; do
		if [ "$(readlink "/sbin/$name" 2>/dev/null)" = "$prefix/sbin/$name" ]; then
			unlink "/sbin/$name"
		fi
	done
}

uninstall() {
	if [ -f "$lists/server.files" ] && [ -d /run/systemd/system ]; then
		systemctl stop 'apsiod-user@*.socket' 'apsiod-user@*.service' 'apsiod@*.service' apsiod-gateway.service || true
	fi
	[ ! -f "$lists/client.files" ] || unlink_helpers
	for part in server client; do
		[ -f "$lists/$part.files" ] || continue
		while read -r file; do
			rm -f "${prefix:?}/${file:?}"
		done < "$lists/$part.files"
		rm -f "${lists:?}/${part:?}.files"
	done
	for dir in "$lists/examples" "$lists" "$prefix/share/doc/apsiod" "$prefix/share/doc/apsiod-client"; do
		rmdir "$dir" 2>/dev/null || true
	done
	[ ! -d /run/systemd/system ] || systemctl daemon-reload
	echo "Removed. Settings and keys in /etc/apsiod were left."
}

install_part() {
	part=$1
	mkdir -p "$lists"
	(cd "$here/$part" && find . -type f | sed 's|^\./||' | sort) > "$lists/$part.files"
	while read -r file; do
		mode=644
		[ ! -x "$here/$part/$file" ] || mode=755
		mkdir -p "$prefix/$(dirname "$file")"
		# A new file in its place: one that runs can not be written to
		install -m "$mode" "$here/$part/$file" "$prefix/$file.new"
		mv -f "$prefix/$file.new" "$prefix/$file"
	done < "$lists/$part.files"
	echo "Installed the $part in $prefix"
}

for argument in "$@"; do
	case $argument in
	server | client | --uninstall) ;;
	*) fail "usage: $0 [server] [client] | --uninstall" ;;
	esac
done
[ "$(id -u)" = 0 ] || fail "run it as root"
if [ "${1:-}" = --uninstall ]; then
	uninstall
	exit
fi
for package in apsiod apsiod-client; do
	if dpkg-query -W -f '${Status}' "$package" 2>/dev/null | grep -q 'ok installed'; then
		fail "the package $package is installed. Remove it first, or use only packages"
	fi
done

[ $# -gt 0 ] || set -- server client
for part in "$@"; do
	install_part "$part"
	case $part in
	server)
		install -d -m 755 /etc/apsiod
		if [ -d /run/systemd/system ]; then
			systemd-sysusers "$prefix/lib/sysusers.d/apsiod.conf"
			systemctl daemon-reload
		fi
		echo "Next: $prefix/share/doc/apsiod/setup.md. Restart services that already run when it suits their clients."
		;;
	client)
		for name in mount.9ps mount.9pfuse; do
			link=/sbin/$name
			if [ ! -e "$link" ] && [ ! -L "$link" ]; then
				ln -s "$prefix/sbin/$name" "$link"
			elif [ "$(readlink "$link")" != "$prefix/sbin/$name" ]; then
				echo "$link belongs to something else and was left. 'mount -t' uses that one" >&2
			fi
		done
		command -v fusermount3 > /dev/null || echo "mount.9pfuse needs the package fuse3 (fusermount3)" >&2
		;;
	esac
done
