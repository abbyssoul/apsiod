# Proposal: a server for a million clients

**Status:** proposed on 27 December 2026. The parts with the most risk were tried with throwaway code on the same day, see
[What was tried](#what-was-tried). The first step [is built](#after-step-3): a client takes 5 to 7 KiB instead of 61, and a
Raspberry Pi 5 with 8 GiB holds 500,000 clients instead of 100,000. File descriptors are the limit now, and not memory. The
throwaway server held [1,000,000 on the same Pi](#a-million-clients-on-a-raspberry-pi).

The question: knowing what the [load tests](../load-test-monitoring.md) taught us, how would we design the service anew for
1,000,000 connected and active clients? libapsio and libkasofs exist for apsiod, so any of their code can be replaced.

## In short

- **One shard for each processor core**, with its own listeners, sessions and buffers. The files can stay with one thread
  at first, and be divided among the shards when that thread is the limit.
- **An explicit Reactor in each shard**, in place of Asio, for connections. Work that waits for disks stays on threads of
  the application, which report back to the shard. io_uring can take the place of `epoll` later: it was the fastest.
- **A session of a few KiB.** OpenSSL does the handshake and is then freed. An idle session has no buffers. In a trial, a
  client took 5 KiB instead of 61.
- **Clients are let in by budget:** only as many as can be served, and only as many handshakes at once as can be finished.
- **Several processes** on one computer, so that a crash or an update does not concern everybody.

This is for clients of few accounts, such as a fleet of devices. A million different users are
[another matter](#open-decisions).

## What limits us today

From the runs with up to 1,000,000 clients on 27 December 2026, on a computer with 15 GiB:

| For 1,000,000 clients | Today | |
| --- | --- | --- |
| Memory, idle | 60 KiB each, 57 GiB | 193,503 clients fitted. The others were refused |
| Small requests | 7 µs of the server's thread, 13 µs of the computer | With 100,000 clients. One request a second from each of a million takes 13 such cores |
| Network | about 320 bytes for the answer to a `getattr` | 2.6 Gb/s at one request a second each, without any data of files |
| Handshakes | 2,900/s on one thread | All need 6 minutes to come back |
| File descriptors | 2 when idle with an open file, 4 when active | 2 to 4 million. The units allow 524,288. [Fewer since](#shared-descriptors) |
| Clients for one listener | 65,535, as `max-clients` has 16 bits | |
| All write at once | A waiting packet can hold 32 KiB with some network cards | Up to 31 GiB that no counter shows |

- **Memory is the first limit, not speed.** If each client asks once in ten seconds, that is 100,000 requests/s. One thread
  did 143,000.
- **Work is wasted in a storm.** When all clients connected in the same instant, apsiod accepted 163,857 connections. Only
  11,513 of them attached, and 151,391 sessions ended with a timeout. It accepted clients faster than it could finish
  their handshakes, so most of its work was for clients that had given up.
- **Not explained yet:** with 193,503 clients and mixed work, 1% of the requests took more than 1.3 s, while the thread was
  44% busy. 28,585 packets were sent again in that time, so lost packets are likely. More shards would not help then.

## Design

### Shards

A shard is one thread on one core with everything it needs: listeners on the same ports as the others (`SO_REUSEPORT`),
a table of sessions, memory for buffers, a queue for large answers, and metrics. The application
starts the threads, as [everywhere](../coding_convention.md#library-design-principles). A connection stays with its shard.

**Files, first step: one thread for all shards,** as in the
[older proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/ten-thousand-clients.md#3-several-threads-for-connections).
Shards pass requests to it and get answers back. The VFS, locks, news and renames then stay as they are, without locks in
the code. We expected that passing on each request would cost too much, but [it did not](#shards-1). For `getattr`, one such
thread is enough for about 10 shards. To walk, open and list files takes longer, so there it will be fewer.

**Second step: a view of the files for each shard,** when that thread is the limit. This is possible because:

- **9P promises an order only within a connection.** Clients on different connections have to expect any order already.
- **The files on the disk are the state that is shared**, and the kernel looks after it. What the VFS keeps is a table of
  files in use, and each shard can have one.
- **Qids come from the inode numbers**, so all shards give a file the same one without asking each other.

Some things do concern several shards. For each file, one shard is responsible for them, chosen by its inode number, and
the others send it messages:

| | Why |
| --- | --- |
| Locks | Two clients of different shards want the same file |
| News about changes | A write in one shard has to reach the watchers in others. Files that nobody watches cost nothing |
| Rename and remove | A fid remembers the link it was reached by. Other shards that use the directory have to be told |
| Files in memory | They have no other home. One shard owns them all |

The order of news and answers has to be decided then: today a watcher's news is queued before the writer gets its answer.

### The Reactor

The question was whether the Reactor pattern is what we have been building anyway. It is, but hidden:

- **Asio has the interface of a Proactor:** begin an operation, and be called when it is done. On Linux it is built on
  `epoll`, which is a Reactor.
- **Our TLS connection turns that around again.** `TlsStream` lets Asio wait until the socket is ready, and then calls
  `recv`, `send` or OpenSSL itself.

So there are two translations, and we pay for the promise of a Proactor without using it. An operation that has begun
refers to our memory until its handler was called, even after the session has ended. Much of the difficult code in libapsio
exists for this: storage reserved for each handler, guards around handlers, sessions kept alive by their operations, and
handlers that run after the end and have to notice it.

With a Reactor, the kernel holds nothing of ours between two events, only a number that names the session. To end a session
is to close it and free its slot. An event that is late has the number of an earlier generation, and is ignored, as with the
ids of nodes. To wait takes no memory, so it can not fail for lack of it.

**It does not fit files.** For `epoll`, a file on a disk is always ready, and then the read waits. So this work stays on
threads, as now. They put what is done into a queue of the shard, which is one more source of events for its Reactor.

```
        epoll ──> Reactor ──> listener    accept, if the budget allows
                     │ ├────> session     receive, decrypt, handle, answer
                     │ ├────> queue       work that threads for files or sending have done
                     │ ├────> messages    from other shards: locks, news, renames
                     │ └────> clock       deadlines, once in a while for all sessions
                     └─ one thread, one core
```

**io_uring is a real Proactor**, and was the [fastest in the trial](#event-loops). The code of the session was the same for
all three loops there: it gets bytes that have arrived, and gives bytes to send. If we keep that boundary, the ring can be
added on Linux without another redesign. Memory of the shard, not of the session, is then what the kernel refers to, so a
session can still be freed at once. We begin with the Reactor, as it works on more systems, takes less memory for each
client, and is easier to get right.

Asio can stay for what is not in a hurry: signals, telemetry, and other platforms.

### Session

| | Today | New |
| --- | --- | --- |
| OpenSSL | about 33 KiB | Freed after the handshake. Keys and the name of the user are kept |
| Buffers for small messages | 16 KiB, always | None. The shard receives into one of its own |
| Bytes received ahead | 4 KiB, always | Memory only for a message or record that is incomplete |
| Deadlines | Two timers | A place in the shard's clock |
| Place | Several objects on the heap | A slot in a table, with what each request needs next to each other |

The certificate is needed again when the lists of users are reloaded. A session keeps what identifies it (its key's
fingerprint, serial number, issuer and end), not the certificate itself.

### TLS

Small answers are encrypted by the shard. The kernel gets the keys for sending with the first large answer, so files still
go out without copies, see [below](#who-encrypts-small-answers). What is received can be decrypted in three ways:

- **By the kernel.** It takes no memory of ours, but packets wait in the kernel until a record of 16 KiB is whole. That was
  part of [running out of memory](../load-test-monitoring.md#6-100000-clients-that-write-at-once-need-too-much-memory).
- **By OpenSSL's connection**, as now with many clients. It takes 33 KiB each.
- **By a record reader of our own**, which uses the cipher of OpenSSL. *Proposed.* It takes what has arrived out of the
  socket at once. Incomplete records are then our memory, which we can count and limit.

The last is code where a mistake is a security hole, so it has to stay small: records, their numbers, padding, new keys, and
nothing else. OpenSSL still does the handshake and all of the certificates. It needs a review of its own, a fuzzer, and tests
against other implementations before anybody uses it.

### Letting clients in

- **Memory is planned, not watched.** A client is let in if there is room for its session, its part of the kernel's memory,
  and a reserve for bursts. `MemoryGuard` stays for what the plan has missed.
- **A limited number of handshakes at once.** Others are refused at once or stay in the kernel's queue, so that each
  handshake that begins is finished before its client gives up.
- **Clients wait for a random and growing time** before they connect again. This has to be part of our client.
- **Resuming sessions** would save most of the work of a handshake. We do not offer it, so that each client is verified by
  its certificate. If we do, revocation has to be checked again each time.

### Processes and updates

For example 4 processes with 250,000 clients each. A crash then ends a quarter of the sessions, and each has a thread for
files of its own. News of what other processes change works already, as `HostFS` uses `fanotify`. Locks between them do not:
they could be those of the kernel (`F_OFD_SETLK`), which was not looked at. If all that makes up a
session can be written down, a new version of the server can take over the connections of the old one: the socket can be
passed on, as the gateway does already.

### Log and metrics

A client that comes and goes is 4 lines now, so 4,000,000 when all of them return. One line at the end of a session can say
the same. The lines before it are only needed when something fails, or for a sample. Each shard counts for itself, and
`Telemetry` adds the numbers up.

## What stays

- libstyxe's parser, the promised order of requests, and closing the connection for an ill-formed one
- Large buffers that are lent, `SendGate`, the long `stallTimeout`, and acknowledgements within 2 ms
- Files sent without copies, and threads for disks and for closing files
- The driver for files, `SharedContent` and operations in parts, in libkasofs
- No allocation where a failure could not be handled, and a log and metrics that nobody waits for

The session, its connection, the listener and the use of Asio in libapsio are written anew. So is the table of nodes in
libkasofs, at least so that there can be one for each shard.

## Computer

An estimate: 64 GiB of memory at least, better 128, 16 to 32 cores, and a network card with many queues for 25 Gb/s or more.
The queues matter as much as the speed: with one, [about 350,000 small requests/s](#over-the-network) were the limit.

## What was tried

A server of about 500 lines, thrown away afterwards, that knows `version`, `attach`, `walk`, `open`, `getattr` and `clunk`,
with real files and TLS 1.3 with certificates on both sides. The clients were those of our load tests. If nothing else is
said, all ran on one notebook (i7-1370P, Linux 6.17), the server on its 8 small cores and the clients on the others.

**How far to trust this:**

- The server lacks most of what apsiod does for a request: users, locks, news, deadlines, metrics and the log. So the
  distance to apsiod is what can be gained at most.
- With all cores busy, the notebook lowered its clock from about 1.9 to 0.7 GHz, so requests per second can not be compared.
  We compare **processor cycles for each request** there. [Shards](#shards-1) were measured again on a desktop.
- Clients on the same computer do a part of the kernel's work for the network.

### Memory

8,000 clients, idle, with an open file. Counted by the control group of the server:

| KiB for each client | Process | Kernel | Together |
| --- | --- | --- | --- |
| apsiod | 55.4 | 4.9 | **60.7** |
| Trial, OpenSSL's connection is kept | 33.5 | 4.1 | 37.6 |
| **Trial, own record reader** | 0.7 | 4.0 | **4.7** |
| The same, with a cipher context for each session | 1.8 | 4.0 | 5.8 |
| Trial, the kernel decrypts | 0.7 | 4.0 | 4.8 |
| Trial, own record reader, with Asio | 1.0 | 4.0 | 5.1 |
| Trial, own record reader, with io_uring | 1.7 | 4.1 | 5.8 |

- **100,000 clients on 8 shards** took 4.6 KiB each, 0.45 GiB together. All connected, in 39 s, and all requests were
  answered. A `getattr` took 36,100 cycles then, 9% more than with 1,024 clients. One run.
- **The kernel takes more than is counted here.** On the computer of the load tests, all of its memory for objects grew by
  6.6 KiB for each client, 4.8 of them in the control group. With what the trial lacks, we expect 8 to 10 KiB in total, so
  8 to 10 GiB for a million idle clients.
- **A record that arrives in halves** costs as much as has arrived. With 8 KiB of a 16 KiB record from each of 1,000 clients:
  8 KiB with our reader, 12 with OpenSSL, 12 in the kernel's buffers. So a burst from all clients still has to be
  planned for: 8 GiB for a million of them.

### The record reader

It passed each check: records in pieces from 1 byte on, several messages in one record and one message in two, padding, new
keys from the client and in both directions, and changed bytes, which ended the connection. With AES-128 and AES-256, and
under all three event loops. The kernel took new keys to send with, which older versions of Linux do not support.

The keys come from OpenSSL's callback for logging them (`SSL_CTX_set_keylog_callback`), the only public way that we know.

### Who encrypts small answers

For a `getattr`, encrypting in the shard took 25,200 cycles for the whole request, and 28,900 when the kernel encrypted
(notebook, medians of 3 rounds). So the kernel should get the keys only when a client reads the first large file. A
later test showed that it can take over then, even with 2.5 MB of our own records on their way, and that its keys take
1.6 KiB for each connection. From then on the kernel has to encrypt everything for that connection.

### Event loops

The same session with `getattr` as fast as possible, 1,024 clients, medians of 3 rounds, in thousands of cycles for a
request:

| | 1 shard | (range) | 8 shards | (range) |
| --- | --- | --- | --- | --- |
| Asio | 33.1 | 32.8–39.4 | 37.1 | 36.2–37.6 |
| **Reactor on `epoll`** | 29.8 | 29.7–30.3 | 33.0 | 32.8–33.0 |
| io_uring | 23.0 | 21.3–24.6 | 26.2 | 25.8–27.0 |
| apsiod, for comparison | 39.6 | 36.6–46.2 | | |

- **The Reactor takes 10% less than Asio,** and its code for ending a session is simpler.
- **io_uring takes 21 to 23% less than the Reactor.** An [earlier experiment](../io-uring.md) found 10 to 35% more requests.
  Our own record reader helps: the socket is plain TCP for receiving, so the kernel can fill buffers of the shard itself.
- **With 20,000 clients instead of 1,024,** a request took 26% more in apsiod (49.9), and 8% more in the trial (32.3). One
  run each. It is what one expects of sessions that take less room in the caches.

### Shards

Measured again on the desktop computer of the load tests (i7-14700, Linux 7.3), 2,048 clients, medians of 3 rounds. Shards on
8 of its small cores, clients on its other cores. The prototype encrypted by itself there, as the kernel's module for TLS was
not loaded. All cores of the shards were 100% busy.

| Requests/s | 1 shard | 2 | 4 | 8 | 8 to 1 |
| --- | --- | --- | --- | --- | --- |
| **Reactor** | 138,000 | 268,000 | 477,000 | **831,000** | **6.0** |
| io_uring | 174,000 | | | **991,000** | 5.7 |
| Asio | 125,000 | | | 751,000 | 6.0 |
| One thread for all files, on a core of its own | 150,000 | | | 800,000 with 7 shards | |
| Clock of the shards | 4.2 GHz | 4.1 | 3.8 | 3.3 | |

- **8 shards do 6 times the work of one,** although the clock falls by a fifth when all cores are busy. At the same clock it
  would be 7.6 times. We had said that less than 5 would be a reason to stop.
- **One thread for files is enough for 7 shards:** it was 63% busy at 800,000 requests/s. With the same 8 cores, that is 4%
  less than a view of the files for each shard.
- **Connections were spread well:** the busiest of 8 shards had 2% more requests than the average.
- **24,000 clients** cost more: 115,000 requests/s with one shard and 662,000 with 8, so 5.8 times. A request took 20% more
  time with one shard than with 2,048 clients. On the notebook it was 8%. One run each.
- **Connecting** 24,000 clients took 15.3 s with one shard and 3.3 s with 8, with the first requests of each client.

The notebook had shown 11% more cycles for a request with 8 shards than with one, which agrees.

#### Over the network

The same server, now on its large cores, and another computer as the client, with 1 Gb/s between them:

| | 1 shard | 2 | 4 | 8 |
| --- | --- | --- | --- | --- |
| Requests/s, Reactor | 358,000 | 340,000 | 324,000 | 322,000 |
| Each shard is busy | 99% | 51% | 28% | 14% |

**More shards do not help here, as the network card is the limit.** It has one queue, so one core takes in all packets,
whatever the number of shards. That core was 100% busy, and the card dropped about 20,000 packets in 2.4 s. So shards need a
card with several queues. Linux can also divide the packets among cores itself (`rps_cpus`), which only an administrator
can set. It was not tried.

### A million clients on a Raspberry Pi

On 28 December 2026 the same throwaway server ran on a Raspberry Pi 5 with 8 GiB and 1 Gb/s, as two processes with two
shards each. The clients were on four other computers. Each had a certificate, TLS 1.3, and one of four files open. Nobody
had changed a setting of the Pi, and nothing ran as root.

| | |
| --- | --- |
| Connected | **1,000,000 of 1,000,000,** none failed, in 8.6 minutes |
| Memory | **3.4 KiB for each client,** all included: 3.3 GiB, and 3.9 GiB were left |
| 20,000 `getattr`/s from all of them | Half in 0.71 ms, 99% in 1.4 ms. 0.6 of the 4 cores were busy |
| 50,000 `getattr`/s from all of them | Half in 0.66 ms, 99% in 1.4 ms. 1.2 cores |
| As many as possible, from 4,000 of them | 121,000/s. One core was full with packets from the network card |
| After that, and 20 s of silence | All 1,000,000 still connected |

- **It is not apsiod.** It can not read, write or lock, has no deadlines, and knows one user. It shows that TLS, the
  kernel and the hardware allow a million clients on such a computer, and how much room the rest may take: about 3 KiB
  for each client.
- **File descriptors ended the first try,** at 524,000 clients. That is 524,288 for each process, and each client had its
  own descriptor for a file that others had open too. With one for all who read the same file, as in
  [NGINX](#compared-with-nginx), it worked.
- **Letting them in takes longest:** 2,700/s until the slowest computer with clients had no processor time left.
- **The clients had to change too.** With OpenSSL each took 38 KiB, so the test program now has records of its own.

### After step 2

apsiod with the TLS of [libapsio's plan](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/reactor-session-tls.md),
28 December 2026. It still has one thread for all clients, and Asio. No settings of the computers were changed, and nothing
ran as root, so 524,288 descriptors were the limit. The mixed work reads, writes, opens and creates files, from 4 to 256 KiB.

| | i7-14700, 15 GiB | Raspberry Pi 5, 8 GiB |
| --- | --- | --- |
| **Most clients held** | 240,000, more were not tried | **241,112,** then the memory guard refused more |
| Before | 193,503 | 100,462 |
| Memory for each client, idle, all included | 26.7 KiB | 26.5 KiB at 100,000, 29.5 KiB at 241,000 |
| New clients | 2,600/s | 740/s |
| `getattr` from all of them | 24,000/s, half in 0.66 ms, 99% in 1.5 ms | 12,000/s, half in 0.79 ms, 99% in 15 ms |
| The server's thread meanwhile | 21% busy | 30% busy |
| Mixed work, as fast as possible | 165,000 clients: **14 were lost** | 100,000 clients: 16,647 were closed for lack of memory. Before, 86,000 |

- **More than 200,000 clients that are served are possible today on both.** What is served at that number are small requests
  and reads. Three things limit more work:
- **File descriptors.** A client that works on a file of its own takes four: its connection, the file it reads, and two for
  its own. So on the i7 some requests of 165,000 clients failed with `EMFILE` or `EIO`. No session ended for that reason.
- **The disk of the Pi,** an SD card. After 12 s of mixed work it took more than two minutes to write what it had. Requests
  waited for it for up to 70 s, while the server's thread had nothing to do.
- **Memory for the files.** With 241,000 clients, 400 MiB were left on the Pi, so files were read from the card again and
  again. Half of the reads of 4 KiB took longer than 1.9 s.
- **At the start of the mixed work,** all clients of the i7 sent at once, and 100,000 to 500,000 packets were sent again.
  Some requests waited for more than a minute for that. It is TCP's doubled waiting time, and not the server.
- **A mistake of ours showed up here:** each session counted 16.6 KiB for a record that arrives in parts. Few have one, so
  clients would have been refused at 166,000 on the Pi with memory to spare. It is only counted when it is needed now.

### After step 3

The new session, shard and Reactor of libapsio, 28 December 2026, on the Raspberry Pi 5 with 8 GiB. Still one thread for all
clients, no root, and no changed settings. Four computers were the clients, over 1 Gb/s:

| | After step 2 | Now |
| --- | --- | --- |
| **Clients held** | 241,112, then memory ran out | **500,000 of 500,000,** none failed, with 4.7 GiB left |
| Memory for each client, idle, all included | 29.5 KiB | **5.3 KiB,** of which 2.2 KiB in the process |
| New clients | 740/s | 755/s |
| `getattr` from all of them | 12,000/s, half in 0.79 ms, 99% in 15 ms | 25,000/s, half in 0.84 ms, 99% in 29 ms |
| The server's thread meanwhile | 30% busy | 48% busy |
| Reading 4 KiB, by all of them | 3,800/s, half in 1.9 s | 10,000/s, half in 0.89 ms, 99% in 15 ms |
| `getattr` as fast as possible, from 1,024 of them | | 63,500/s, half in 14 ms |

- **Reads are fast now** because the memory that sessions do not take holds the files.
- **By memory, a million would fit:** 5.3 GiB of 7.4. It needs a higher `LimitNOFILE`, which only the administrator can set,
  and 16 listeners, as each takes at most 65,535 clients. This was not tried. *`max-clients` goes further now, so one
  listener is enough.*
- **Writing is still limited by descriptors.** A client that writes a file of its own needs two more. With 500,000 clients,
  only about 24,000 descriptors were left. When all of them wanted to write, 455,000 requests got `EMFILE`, as they should,
  and no client was closed.
- **The same moment showed a limit of the kernel.** 190,000 clients had sent something at once, TCP used 1.4 GiB, more than
  `tcp_mem` allows, and Linux dropped requests. 33,000 waited for TCP to send them again, for minutes, as it doubles its wait
  each time. The server had nothing to do meanwhile. We compared both ends: each missing answer belonged to a request that had
  never arrived. A higher `tcp_mem` or a limit for clients at work would help.

### Shared descriptors

Built on 28 December 2026, in libkasofs. Whoever only reads a file gets the descriptor that others have for it.
5,000 clients on one computer, each with one of 4 large files open. The mixed work is that of the tests above:

| Descriptors of the server | Before | Now |
| --- | --- | --- |
| Idle | 10,024 | 5,088 |
| Mixed work, at most | 20,180 | 15,254 |
| To open a file that others have open | 1.9 to 2.8 µs | 1.4 µs |

- **An idle client takes one now, its connection.** So 524,288 are enough for 500,000 of them, and no longer for
  250,000, as was [seen](#after-step-3). A million in one process needs a higher `LimitNOFILE`, and Linux allows
  1,048,576 (`fs.nr_open`) unless that is raised too.
- **One for each file would be a mistake,** although it was enough for the throwaway server. The kernel notes for each
  descriptor how far it was read, to read ahead. When four clients read different parts of one file in pieces of 4 KiB, they
  got 50 instead of 72 MB/s from the SD card of the Pi, and 1.6 instead of 3.1 GB/s from an SSD. So only files of up to
  128 KiB have a single one. Larger ones have up to 16.
- **Permissions are still checked** each time a file is opened. NGINX does not do that while a file is in its cache.
- **Files that are written are not shared.** A client with a file of its own still takes two for it. The node could do
  without its own while the file is open, which would save one of them.

### Compared with NGINX

NGINX is the usual example of a server with very many connections. We compared the design. We did not measure NGINX.

**What we do in the same way,** or plan to: an event loop for each core that shares nothing (`worker_processes`), a
listening socket for each of them (`reuseport`), buffers only while there is a request, timers that are not moved for each
byte, threads for slow disks, and files that go out without copies.

**What we can still learn:**

| NGINX | For us |
| --- | --- |
| **`open_file_cache`:** connections share the descriptors of files | The most useful one. It is what made a million possible above. [Built](#shared-descriptors) for files that are only read |
| **Idle connections are closed** when there is no room for new ones | We close the newest. An idle HTTP client loses nothing, but a 9P client loses its open files and locks. Clients without either could go first |
| **A new version takes over the listening sockets,** and the old one serves its clients until they leave | Our clients stay for days. But with our own TLS we can do more: a gateway passes whole connections on already, and a session could go the same way |
| **`sendfile_max_chunk`:** nobody keeps a worker busy for long | We have it for large answers. The shard needs the same limit for each turn |

**About the numbers that one reads:**

- **"2 to 4 KiB for each connection"** is for idle connections without TLS. NGINX says itself that 10,000 of them take
  [2.5 MB](https://nginx.org/en/), which are 250 bytes each. The kernel's part comes on top, 3 to 4 KiB in our tests. The
  throwaway server is in that range, with TLS and an open file. apsiod was at 27 KiB, and is at 5 to 7 now.
- **With TLS it is more.** NGINX keeps OpenSSL's connection. In our own server, that took 33 KiB for each client.
- **Ephemeral ports do not limit a server.** All its connections have the same port on its side. They limit whoever
  connects: about 28,000 for each address of a client and each port of the server. So a test needs several computers or
  ports, and a proxy needs many for the servers behind it. Our gateway uses Unix sockets there, so it needs none, and then
  hands the connection over.
- **"200,000 when it serves files":** in the same range as what apsiod holds today, but the figures that we found do not say
  what each client does. So this is no claim to be faster.

### Not tried

With the throwaway server: reading and writing, opening files on a slow disk, locks and news between shards, a limit for
handshakes in a storm, lost packets, and a network card with several queues.

## Open decisions

- **Who are the clients?** One process serves one user, which is a good limit for the damage of a mistake. A million users
  would need processes that are started when they are needed, or one that can act as any user, which gives that limit up.
- **How active are they?** With 10 requests a second each, it is 130 cores, so several computers.
- **Is service guaranteed?** At full speed, about 60% of 100,000 clients were closed on our computer. To promise service to
  all that are let in means to let in fewer.

## Steps

1. **Session, Reactor and TLS.** They belong together, and every server gains, also a Raspberry Pi. [Built](#after-step-3). There
   is a [detailed plan](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/reactor-session-tls.md).
2. **Shared descriptors for files that are only read.** [Built](#shared-descriptors).
3. **A limit for handshakes.** It is part of that plan now.
4. **Shards for connections, with one thread for files.** Over a real network, this needs a card with several queues.
5. **Sessions that can be passed on,** and several processes.
6. **If measurements ask for it:** io_uring in place of `epoll`, and files divided among the shards.

