# Load test: 1,000, 10,000 and 100,000 clients

**Status:** run on 25 December 2026 with apsiod f08dca8 and the libraries that it pins (libapsio ad68c2b). The five
fixes at the end are built in the meantime, and the runs that broke were repeated: see [After the fixes](#after-the-fixes).
The sections before it describe the server without them.

One apsiod serves **100,000 clients with mutual TLS** and answers them as fast as 1,000, as long as they connect at a
steady pace and ask for little. It breaks when many connect at the same moment, and when many read at once.

## Setup

| | |
| --- | --- |
| Server | 8 fast and 12 slow cores, 15 GiB of memory, Linux 7.3, 1 Gb/s with one receive queue |
| Clients | a computer with 8 cores and two Raspberry Pi 5, on the same switch. The 1,000 clients came from two of the three |
| Connections | TLS 1.3, a certificate on both sides, encrypted by the kernel, spread over 4 ports. Each client has one file open |
| Settings | `max-clients: 65535` (for each port), `memory-mib: 6144`, `send-threads: 4`, at most 9 GiB for the service |

Delays are measured from the moment a request was due, so waiting in line counts. "Thread" is the one thread that serves
all connections: 100% is its limit.

## Results

| | 1,000 | 10,000 | 100,000 |
| --- | --- | --- | --- |
| Connecting at 1,500/s (1,000: at 500/s) | all | all | all, in 67 s |
| Thread while connecting | 41% | 60% | 74%, at the end 85% |
| Memory of apsiod | 66 MiB | 552 MiB | 5.3 GiB |
| **20,000 small requests/s in total:** half within | 0.73 ms | 0.71 ms | 0.75 ms |
| 99% within | 1.5 ms | 1.3 ms | 1.4 ms |
| Thread | 19% | 18% | 20% |
| **Small requests, as many as possible** | 288,000/s | 150,000/s | about 124,000/s |
| Half within, 99% within | 3.2 ms, 6.4 ms | 66 ms, 79 ms | 0.6 s, 3.9 s (1) |
| **Reading 64 KiB, all at once** | 115 MB/s | 116 MB/s (2) | 118 MB/s (3), or a crash |
| Half within, 99% within | 0.27 s, 3.0 s | 5.6 s, 6.6 s | up to about a minute |
| Thread, memory | 14%, 83 MiB | 8%, 581 MiB | 10%, 5.6 GiB |
| **Writing 64 KiB, all at once** | 108 MB/s | 98 MB/s (4) | not measured |
| Half within, 99% within | 0.20 s, 3.7 s | 1.6 s, 14 s | |

1. Of the 60,000 clients on the two small computers. On the third, thousands waited for TCP to repeat lost packets, for up
   to 14 s and longer.
2. With a longer transmit queue, see [below](#2-clients-that-wait-for-ever).
3. The same, and with `memory-mib: 2048`.
4. By the 8,655 clients that were left after the read before it.

Transfers fill the network at every size, with the thread mostly idle. A faster network was not tested.

## What breaks

### 1. A burst of connections is refused

| Clients at the same moment | Connected | With a trial backlog of 4096 |
| --- | --- | --- |
| 1,000 | 908 | |
| 10,000 | 3,798 | 10,000, in 4.5 s |
| 100,000 | | 58,080 |

libapsio lets 32 connections wait to be accepted (`BaseConfig::backlog`), and apsiod has no setting for it. The kernel
then answers with SYN cookies: a client believes that it is connected, and gets a reset. This happens whenever a server
restarts and its clients come back. The thread was only 30% busy.

**Fix:** a larger default, such as 4096, which is also the system's own limit. Beyond that, one thread completes about
1,600 to 2,200 handshakes each second. More needs [several threads that
accept](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/ten-thousand-clients.md).

### 2. Clients that wait for ever

When 1,000 clients or more begin to read at once, their first packets do not fit into the transmit queue of the
network card, and the server's own kernel drops them. A connection that loses all of them has nothing under way, so Linux
tries again twice a second, and gives up after 15 attempts, about 8 s. It does not tell the client, which waits without
end. apsiod only sees `Session error: asio.system:110`.

| Transmit queue | 1,000 clients, 1 MiB | 10,000 clients, 64 KiB |
| --- | --- | --- |
| `pfifo_fast`, 1,000 packets | 0 to 15 lost, 118,158 packets dropped in three rounds | 575 of 3,798 lost |
| `fq`, 10,000 packets | none lost, none dropped | 1,302 of 10,000 lost |
| `fq limit 300000` | | none lost, none dropped |

**Fix for now:** `tc qdisc replace dev <interface> root fq limit 300000`. **Better:** libapsio limits how many
connections it begins to send large answers to at the same time. The network is the limit anyway, so nobody would get theirs
later. Neither this nor its effect has been tried.

### 3. Crash: out of memory

100,000 clients that each read 64 KiB: after 2 s of it the kernel killed apsiod, at the 9 GiB it was allowed. Of these,
7.2 GiB were its own, 1.4 GiB unsent data in sockets, and 0.4 GiB other memory of the kernel.

`memory-mib` counts messages only: 16 KiB for a client, which really takes 54 KiB, mostly for TLS. So with 6144, apsiod had more
than 4 GiB left to lend for answers that did not exist. With 2048, the same load passed, at 5.6 GiB.

**Fix:** say so in the manual, with 54 KiB for each client on top. Or count what a session takes for TLS too. Unsent data
in sockets counts for neither, and reached the limit of the whole system for TCP (`tcp_mem`), which other services share.

### 4. Clients that vanish are kept

If a client's goodbye is lost, its session stays until apsiod restarts: 8,678 of 100,000 were left, with 17,343 open files, and
2,766 after 10,000 left while they were busy. Each takes a place of `max-clients`. There is no TCP keepalive, and
`idleTimeout` is off.

**Fix:** turn TCP keepalive on for accepted connections, such as after 60 s. An idle limit would end mounts that are only quiet.

### 5. Each connection costs more, the more there are

`AsyncServer::startSession` goes through all sessions of its port to remove those that ended. Near 100,000 clients that
took **half of the thread's time**, although each port had only a quarter of them. `Daemon::onSessionTerminated` searches a
list of all sessions in the same way: when 100,000 left at once, nobody else was served for about 3.5 s.

**Fix:** a container from which a session can remove itself.

### 6. Smaller things

- **`max-clients` ends at 65,535**, as it is a 16-bit number. It counts for each endpoint, so more need several ports.
  *Since 29 December 2026 it has 32 bits.*
- **Without file descriptors, users are told "Permission denied"**, and the log says "Attach denied" (1,204 of 10,000 with room
  for 8,192 files). Probably the account can not be looked up then. Other clients wait without an answer.
- **Files:** a client with one open file takes 2 descriptors, so `LimitNOFILE=524288` in the unit is enough for 100,000
  clients with up to about 4 files each.

## What held

- 60,000 clients that vanished in the middle of reads, writes and small requests, half of them with a reset: no crash.
- Full memory for messages (`memory-mib: 128`): clients beyond 8,192 were refused, all others served at normal speed.
- `SIGTERM` with clients connected: gone in about a second, every time.

## Why small requests get slower

The rate halves from 1,000 to 10,000 clients, though the work is the same. The profile shows no single cause: it is spread
over the kernel's network code and the first access to each session, which fits memory that the processor does not have in its cache
any more. This was not measured directly. At this rate, the core that receives for the network card was at 100% too with
100,000 clients, and the card dropped 778,664 packets. So the server's thread is not the only limit there.

## In which order to fix

1. The backlog: one number, and every restart with more than a few hundred clients needs it.
2. TCP keepalive: a few lines, and without it a server fills up over time.
3. How many large answers begin at once, which removes the silent losses, and most of the memory in sockets.
4. The lists of sessions.
5. What `memory-mib` counts, and the message without file descriptors.

## After the fixes

All five are built, and the runs that broke were repeated on the same day, on the same machines, with the original
transmit queue (`pfifo_fast`, 1,000 packets).

| | Before | After |
| --- | --- | --- |
| 1,000 connect at the same moment | 908 connected | all, in 1.0 s |
| 10,000 | 3,798 connected | all, in 4.3 to 4.5 s, once 13.4 s |
| 100,000 | 58,080 with the trial backlog | 58,015 |
| 1,000 read 1 MiB at once | up to 15 wait for ever | none, in 3 rounds |
| 10,000 read 64 KiB at once | 575 of 3,798 wait for ever | none, in 5 rounds |
| 100,000 read 64 KiB at once | killed, over 9 GiB | all served in 59 s at 111 MB/s, 7.0 GiB (1) |
| Clients that vanish | kept until a restart | gone after about 2 minutes |
| Thread while the last of 100,000 connect | 85% | 76% at most, no rise at the end |
| 100,000 leave at once | nobody else served for 3.5 s | about 2 s |
| Not enough file descriptors | "Attach denied" | "Accounts can not be looked up: … Too many open files" |
| 20,000 small requests/s, half within (1,000, 10,000, 100,000) | 0.73, 0.71, 0.75 ms | 0.70, 0.73, 0.76 ms |

1. With `memory-mib: 8192`. With 6144, as before, 4,881 clients were refused, and there was no crash: an early version
   counted 59 KiB for each client, a little more than the 55.6 KiB that it really takes. Now it counts about 55 KiB.

What the server does now:

- **Large answers take turns:** 64 connections send at a time. Waiting answers are in the memory of apsiod, not in sockets:
  1,000 clients that read 1 MiB take about 1 GiB there, within `memory-mib`.
- **`memory-mib` counts what a client takes**, also for TLS. Clients that do not fit are refused.
- **`memory-mib: 6144` is no longer enough for 100,000 clients.** Take 8192. If all of them can write at once,
  [the computer needs far more](load-test-monitoring.md#6-100000-clients-that-write-at-once-need-too-much-memory).

Still open:

- **100,000 at the same moment:** one thread does all handshakes, and clients give up before their turn.
- **`max-clients` ends at 65,535** for each endpoint. *Not any more, since 29 December 2026.*
- **934 clients waited for more than a minute** in the run with 6144, while the server was idle. All were on one of the
  three client computers. Such delays came back
  [with monitoring](load-test-monitoring.md#2-the-network-card-drops-packets): the server's network card drops packets.
