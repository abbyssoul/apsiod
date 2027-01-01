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

The examples are in `/usr/share/apsiod/examples`, or in `/usr/local/share/apsiod/examples` if you did not install a .deb
package. Copy [example.conf](example.conf) to `/etc/apsiod/alice.conf` and change it. Then check it, and start:

```shell
sudo -u alice apsiod --check --config /etc/apsiod/alice.conf
sudo systemctl enable --now apsiod@alice
systemctl status apsiod@alice
```

The log, with who connects and who is refused, is in `journalctl -u apsiod@alice`. Lines about a client on the network
begin with its address and port, so `-g` finds all of one connection. Add `-p warning` to see only errors
and who was refused.

### With many clients

These are for a server that is busy. Measure before and after, as they do not help everyone.

- **Small requests that wait behind large ones.** While some clients read or write large files without a pause, the
  answers to the others wait in the queue of the network card: 12 ms at 1 Gb/s, with the default `pfifo_fast`. `fq` has
  a queue for each connection:

  ```shell
  sudo tc qdisc replace dev eth0 root fq limit 300000
  ```

  On a Raspberry Pi 5, half of the small requests then took less than 2.8 ms instead of 12, and clients wrote twice as
  much. But the slowest 1% got worse, from 39 to 216 ms, so leave it if those matter more. The limit is for all
  connections together, in packets. The default is 10,000, which is little for thousands of clients: what does not fit
  is dropped, and sent again. That was not measured.
  This is gone after a restart of the computer. To keep it, put `[FairQueueing]` with `PacketLimit=300000` into the
  `.network` file of systemd-networkd, if that manages the network.
- **A core for the network card.** Some computers, such as the Raspberry Pi 5, handle everything from the network card on
  core 0. If the thread of apsiod runs there too, they share it. Keep it on the others: `sudo systemctl edit
  apsiod@alice`, and add:

  ```
  [Service]
  CPUAffinity=1-3
  ```

  On the Pi, mixed work of 1,000 clients went from 9,500 to 13,400 requests/s, all that the network carries. It is of no
  use where interrupts are spread over the cores: `grep eth0 /proc/interrupts` shows that.

The [load test on a Raspberry Pi](load-test-arm.md) has the measurements.

## Several users

A gateway lets all users in through one port. It runs as an account of its own, which `make install` describes to
systemd. Create it, and give it the private key:

```shell
sudo systemd-sysusers
sudo install -d /etc/apsiod
sudo install -m 644 server.crt users-ca.crt /etc/apsiod
sudo install -m 600 -o apsiod server.key /etc/apsiod
```

Copy the examples [gateway.conf](gateway.conf) and [users.conf](users.conf) to `/etc/apsiod`, and change them. The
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
- **Speed:** the gateway hands each connection over to the daemon of its user. The log says so. If the two are of versions
  that do not fit together, it copies all data, so restart both after an update.
- **Limits:** a user can have a quarter of the `max-clients` of the gateway, so nobody can lock out the others. Set
  `max-clients-per-user` if users need more. Each mount takes one, and `users.conf` has a `max-clients` too.
- **Changed settings:** restart `apsiod-gateway`, or `apsiod-user@alice.service`. Clients have to mount again.

Nothing else may run as the account `apsiod`. The daemons of users trust it to have checked who a client is.

## Metrics

With one setting, apsiod sends numbers about its work to a collector for OpenTelemetry on the same computer. It is off by
default, and then nothing is measured.

```
telemetry: http://127.0.0.1:4318
```

The collector has to accept metrics by OTLP over HTTP. For Grafana Alloy that is, with the address of your Prometheus:

```
otelcol.receiver.otlp "local" {
  http { endpoint = "127.0.0.1:4318" }
  output { metrics = [otelcol.exporter.otlphttp.local.input] }
}
otelcol.exporter.otlphttp "local" {
  client { endpoint = "http://127.0.0.1:9090/api/v1/otlp" }
}
```

Prometheus accepts that only when it is started with `--web.enable-otlp-receiver`.

Metrics cost [4% of the highest rate](load-test-monitoring.md#what-metrics-cost), and nothing measurable below that.

A gateway and the daemons of users each send their own. The service of a user's daemon has no network at all, so it needs
an exception for this computer, by `systemctl edit apsiod-user@`:

```
[Service]
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
IPAddressDeny=any
IPAddressAllow=localhost
```

| Metric | What it tells |
| --- | --- |
| `apsiod.requests` | Requests by `type` and `result` (`ok`, `error`). An error is often normal, such as a file that is not there |
| `apsiod.request.duration` | Time by `type`, from when a request has arrived until its answer is sent. Slow clients make it longer |
| `apsiod.disk.duration` | Time by `type` on a thread for files, mostly waiting for the disk |
| `apsiod.receive.duration` | How long requests took to arrive, of those that did not arrive at once. If it is long, the network is full, or clients are slow |
| `apsiod.thread.wait.duration` | How long requests waited for such a thread. If it grows, more `file-threads` may help |
| `apsiod.memory.wait.duration` | How long requests waited for memory, of those that had to. If there are many, raise `memory-mib` |
| `apsiod.send.duration` | From when an answer was ready until it was sent: the network and the client |
| `apsiod.loop.delay` | How long a new event waits until the server gets to it, measured once a second. Every client waits that long |
| `apsiod.loop.stalled` | For how long the server has not got to anything. It should be near 0 |
| `apsiod.handshake.duration` | Time of TLS handshakes, with the way to the client and back |
| `apsiod.clients` | Clients by `event`: `connected`, `refused_full`, `handshake_failed`, `login_denied`, `timed_out`, ... If there are any `refused_busy` or `shed`, the computer was [short of memory](#too-many-clients) |
| `apsiod.sessions` | Connections now |
| `apsiod.io` | Bytes of files by `direction` (`read`, `write`) |
| `apsiod.memory.used`, `.limit` | Memory for messages and sessions, and `memory-mib` |
| `apsiod.threads`, `.busy` | Threads there are and that work, `for` `files` and `sending` |
| `apsiod.queue`, `.peak` | What waits now, and the most since the last time, `for` `files`, `sending`, `memory` and `turn` (to send a large answer) |
| `apsiod.log.lost` | Lines that are missing in the log, as it was not read in time |

Prometheus writes these names in its own way: `apsiod_request_duration_seconds_bucket`, for example. This is the time that
99% of the reads take at most:

```
histogram_quantile(0.99, sum by (le) (rate(apsiod_request_duration_seconds_bucket{type="read"}[5m])))
```

## Too many clients

apsiod gives up some clients rather than end for all of them. Every quarter of a second it looks at how much memory the
computer has left, and the limits of its service, such as `MemoryMax`:

- With less than one and a half times `reserve-mib`, it refuses new clients, until there is twice as much.
- With less than `reserve-mib`, it closes the connections of the newest clients of each endpoint, about 500 at a time.
  It stops when there is enough memory, or only 64 clients are left.
- As long as it refuses clients, it gives memory that is no longer used back to the system, at most once a second and
  for less than 5% of the time. Others can wait for that: up to 0.2 s were seen, while it returned 1.6 GB.

By default, `reserve-mib` is a tenth of the memory. The log says when this begins and ends:

```
The system has only 1842 MiB of memory left: no more clients than 100000 for now
```

A client whose connection is closed gets an error for what it was doing, and what it was writing may be written in part.
So this is for emergencies: if it happens, lower `max-clients` or `memory-mib`, or add memory. `memory-mib` alone can not
prevent it, as [the kernel needs memory for each client too](load-test-monitoring.md#6-100000-clients-that-write-at-once-need-too-much-memory).

### Clients without a certificate

They take no place of `max-clients`: only a client whose certificate was accepted does. Those who begin to connect and
then stay silent can only make others wait, as a sixteenth of `memory-mib` limits how many handshakes go on at a time.
On the internet, let a firewall limit how many connections one address can begin, such as this rule of nftables:

```
tcp dport 5640 ct state new meter apsiod { ip saddr limit rate over 20/second burst 100 packets } drop
```

### More than some 100,000 clients

`max-clients` counts for each endpoint, and can be far more than there is room for. Each client takes a file descriptor,
and about three while it works with files. The services allow 524288 of them. If `max-clients` alone needs more than
that, apsiod does not start, and says so. For more:

- Set `LimitNOFILE` with `systemctl edit` for the service that has the clients. It can not be more than
  `sysctl fs.nr_open` tells. The kernel's own value is 1048576, and systemd often raises it.
- Set `memory-mib` too: see [what a client takes](proposals/million-clients.md).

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
- **When the certificate of a user expires,** their connections end, and new ones are refused, unless their key is in
  `tls-pinned-keys`. `mount.9pfuse` reads its files again for each connection: with a new certificate in the same place,
  it goes on, and programs only had to wait. A mount of `mount.9ps` has to be made again.
- **Refuse a user:** add their certificate to the list in `tls-revoked`, or remove their line from `tls-pinned-keys`, and
  reload. Their connections end. A list expires, and then everybody is refused, so renew it in time.
- **Change another setting:** check, then `sudo systemctl restart apsiod@alice`. Clients have to mount again.
- **Share read-only:** `sudo systemctl edit apsiod@alice`, and add:

  ```
  [Service]
  ReadOnlyPaths=/home/alice
  ```
- **Let groups write to new files:** add `UMask=0002` in the same way.
