# Setup

This guide serves the home directory of the user alice on a server, and mounts it on a client.

## Certificates

Follow [libapsio's guide](https://github.com/abbyssoul/libapsio/blob/master/docs/tls.md#certificates) on a computer that
you trust most, not on the server. It makes two authorities, a certificate for the server, and one for each user. Use:

- the name of the server that clients use, such as `files.example.org`, in `subjectAltName` of its certificate,
- the name of the account on the server in the certificate of a user, such as `email:alice@example.org`.

Whoever has the key of the users' authority can read and change the files of every user, so keep it offline.

## Server

The daemon of alice needs three of the files. The private key has to be hers alone:

```shell
sudo install -d /etc/apsiod
sudo install -m 644 server.crt users-ca.crt /etc/apsiod
sudo install -m 600 -o alice server.key /etc/apsiod/alice.key
```

Alice can read the key of the server then, and could pretend to be it. With [a gateway](#several-users) she can not.

Copy the [example](example.conf) to `/etc/apsiod/alice.conf` and change it. Then check it, and start:

```shell
sudo -u alice apsiod --check --config /etc/apsiod/alice.conf
sudo systemctl enable --now apsiod@alice
systemctl status apsiod@alice
```

The log, with who connects and who is refused, is in `journalctl -u apsiod@alice`.

## Several users

A gateway lets all users in through one port. It runs as an account of its own, which `make install` describes to
systemd. Create it, and give it the private key:

```shell
sudo systemd-sysusers
sudo install -d /etc/apsiod
sudo install -m 644 server.crt users-ca.crt /etc/apsiod
sudo install -m 600 -o apsiod server.key /etc/apsiod
```

Copy the examples for the [gateway](gateway.conf) and the [users](users.conf) to `/etc/apsiod`, and change them. The
second one is for all users: each gets the same shares, and `~` is their own home directory. Then:

```shell
sudo -u apsiod apsiod --check --config /etc/apsiod/gateway.conf
sudo -u alice apsiod --check --config /etc/apsiod/users.conf
sudo systemctl enable --now apsiod-gateway
sudo systemctl enable --now apsiod-user@alice.socket apsiod-user@bob.socket
```

- **Who is let in:** users whose socket is enabled, and who have a certificate. Nobody else, even with a certificate.
- **To remove a user:** `sudo systemctl disable --now apsiod-user@bob.socket`. It ends their connections too.
- **Shared directories:** each user can do what the permissions of the files allow, as if logged in. For a group,
  use a directory with the set-group-ID bit and `UMask=0002`, see [Later](#later).
- **Logs:** `journalctl -u apsiod-gateway` shows who connects, and `journalctl -u apsiod-user@alice` the rest.
- **Speed:** with the kernel module `tls`, which the services load, the gateway hands each connection over to the daemon
  of its user. The log says so. Otherwise it copies all data.
- **Changed settings:** restart `apsiod-gateway`, or `apsiod-user@alice.service`. Clients have to mount again.

Nothing else may run as the account `apsiod`. The daemons of users trust it to have checked who a client is.

## Client

First check, which does not need root and says what is wrong if something is:

```shell
mount.9ps files.example.org:/home /mnt -o cert=alice.crt,key=alice.key,ca=servers-ca.crt -f
```

Then mount:

```shell
sudo mount -t 9ps files.example.org:/home /mnt -o cert=$PWD/alice.crt,key=$PWD/alice.key,ca=$PWD/servers-ca.crt
```

## On the same computer

A virtual machine or container on the server can use a socket instead, without certificates:

```
listen: unix:/run/apsiod/alice/socket
share: home /home/alice
auth: local
```

```shell
sudo mount -t 9p /run/apsiod/alice/socket /mnt -o trans=unix,version=9p2000.L,uname=alice,aname=home,access=any
```

`access=any` lets every user of this computer use the mount as alice, so put it where only alice can go.

## Later

With a gateway, use `apsiod-gateway` for certificates, and `apsiod-user@alice.service` for the files of a user.

- **Renew a certificate:** replace the file, then `sudo systemctl reload apsiod@alice`. If the new files are wrong, the
  daemon goes on with the old ones and says so in the log.
- **Refuse a user:** add their certificate to the list in `tls-revoked`, or remove their line from `tls-pinned-keys`, and
  reload. Their connections end. A list expires, and then everybody is refused, so renew it in time.
- **Change another setting:** check, then `sudo systemctl restart apsiod@alice`. Clients have to mount again.
- **Share read-only:** `sudo systemctl edit apsiod@alice`, and add:

  ```
  [Service]
  ReadOnlyPaths=/home/alice
  ```
- **Let groups write to new files:** add `UMask=0002` in the same way.
