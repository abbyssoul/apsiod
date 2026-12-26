# Load test with logs, metrics and profiles

**Status:** run on 26 December 2026 with apsiod 927a8b4 and the libraries that it pins (libapsio 7fb138c). Findings 1,
3, 4 and 5 are fixed since and [tested again](#after-the-fixes). For [a sixth
one](#6-100000-clients-that-write-at-once-need-too-much-memory), apsiod now closes some clients rather than end for all.
Finding 2, the network card, is open.

The [first load test](load-test.md) was repeated with the new log, with metrics sent every 5 s, and with a profiler that
reads the server from outside. apsiod did not crash, kept all 100,000 clients, and lost no line of its log. It did
**close clients that were writing**, as their data came too slowly. The results here are those before the fixes.

## Setup

The same four computers as in the first test: a server with 8 fast and 12 slow cores, and as clients a computer with 8
cores and two Raspberry Pi 5, all on one switch with 1 Gb/s. TLS 1.3, certificates on both sides, encrypted by the
kernel, `memory-mib: 8192`, `send-threads: 4`.

apsiod sent its metrics to Grafana Alloy on its own computer, which passed them to Prometheus. Its log went to journald,
Alloy and Loki, and an eBPF profiler sent to Pyroscope.

Delays are from the moment a request was due. "Thread" is the one that serves all connections.

## Results

| | 1,000 | 10,000 | 100,000 |
| --- | --- | --- | --- |
| Connecting | all, in 2.4 s | all, in 10.4 s | all, in 67 s |
| Thread while connecting | 50% | 61% | 68% |
| Memory of apsiod then, and at most | 59, 162 MiB | 523, 1,766 MiB | 5.1, 6.7 GiB |
| **20,000 small requests/s:** half, 99% within | 0.76, 1.46 ms | 0.75, 1.36 ms | 0.75, 1.46 ms |
| Thread | 16% | 19% | 20% |
| **Small requests, as many as possible** | 258,000/s | 158,000/s | 141,000/s |
| Half, 99% within | 3.9, 4.9 ms | 63, 67 ms | 306, 482 ms (1) |
| **Mixed work** (2) | 12,900/s | 13,400/s | 4,000/s, not at full speed |
| To and from the clients | 113 and 66 MB/s | 109 and 72 MB/s | 35 and 21 MB/s |
| Half, 99% within | 18, 646 ms | 12 ms, 9.5 s | 1.2, 10 ms |
| Thread | 37% | 33% | 21% |
| **Reading 64 KiB, all at once** | 115 MB/s | 116 MB/s | 116 MB/s |
| Half within | 0.56 s | 5.7 s | 55 s |
| **Writing 64 KiB, all at once** | 117 MB/s | 112 MB/s | not measured |
| **Clients closed while writing** | **67** | **1,281** | |

1. One in 1,000 took 30 to 57 s, see [below](#2-the-network-card-drops-packets).
2. 40% `getattr`, 15% open, 27% reads and 13% writes of 4 or 64 KiB, 3% new files, the rest 256 KiB. The 100,000 clients
   had a pace, so their delays are not those of a full network.

When transfers fill the network, clients wait for the network, and the thread is mostly idle.

## What breaks

### 1. Clients that write are closed

With all clients writing as fast as they can, one computer took nearly all of the network: it did 77,024 writes, the two
small ones 1,330 and 1,100. apsiod closed clients there: `Session error: PosixSystemError:110:Connection timed out`. A
mount gets an I/O error from that, although nothing is broken.

`requestTimeout` in libapsio was 30 s for the **whole** message, no matter whether data still arrived. The first test
wrote for a few seconds only, and could not see it.

These clients did not just send slowly, as we first thought. On a full network the packets of some are lost again and
again, and TCP doubles its wait each time, so **nothing at all arrives for more than 30 s** from a healthy client.
Starting the 30 s again whenever data arrives was tried first, and hardly helped: 68 of 1,000 and 839 of 10,000 were
closed.

**Fixed:** a request of an attached client may pause for 120 s (`stallTimeout`). If it takes longer than that in total,
it needs 1 KiB/s on average, so that nobody can hold memory for ever with one byte at a time. Before the login, all of
it still has 30 s. The price: a client that is allowed in can now hold the memory for a request of 1 MiB for up to 19
minutes, if it sends slowly on purpose. Before, it was 30 s.

### 2. The network card drops packets

With 100,000 clients that ask as fast as they can, the server's card dropped 710,347 packets in the 200 s around it,
before Linux saw them. A client whose packets are lost again and again waits longer each time. 384 clients were at 52 s
between two tries, with their requests still in their own queues, while the server had nothing to do. This is probably
what the first test left open as "934 clients waited for more than a minute".

apsiod can not see these requests. The card had room for 256 packets, and supports 4,096: `ethtool -G <interface> rx
4096`. **Not tried.**

### 3. Metrics do not see slow receiving

While clients waited up to 28 s for their writes (99%), apsiod reported 0.25 ms. A request is measured from when it has
arrived, so the way there is missing. Only `apsiod.clients` with `timed_out` showed that something was wrong.

Also, times above 10 s were all in the last bucket. Reads that took 55 s were shown as 10 s.

**Fixed:** `apsiod.receive.duration` is the time from the beginning of a request to its last byte, for requests that did
not arrive at once. All histograms go up to 60 s.

### 4. The log is cut by journald

100,000 clients that connect and leave are 400,000 lines. journald accepts 10,000 lines in 30 s of each service by
default, more if the disk has much room, and dropped 187,502 to 250,003 of them in the two runs. apsiod itself lost none
(`apsiod.log.lost` was 0), so the metrics do not show it.

**Fixed:** the units allow 250,000 lines in 30 s. There still is a limit, so that nobody outside can fill the journal by
connecting again and again.

### 5. Loki drops equal lines

Loki keeps one of several lines with the same text and time. Of 41,281 lines with 10,000 clients, 40,770 were left.
Lines such as "Attach allowed" and "Session error" do not say which connection they are about, so many are equal.

**Fixed:** each line about a client begins with its address and port. That is also what an administrator needs to follow
one client.

### 6. 100,000 clients that write at once need too much memory

Found while testing the fixes. When 100,000 clients wrote 64 KiB each, all at the same moment, the server's computer ran
out of memory after 27 s, and Linux ended apsiod. It happened again when it was repeated, and was no other program: at
that moment all other processes had 0.4 GiB together. In the later runs, a watchdog ended apsiod in time.

**Under a load that the network can carry, 100,000 clients are no problem:** see [below](#100000-clients-for-longer).

#### Where the memory goes

The computer has 15 GiB. apsiod itself was at 6.6 GiB, below its `memory-mib` of 8192, and the rest was **memory of the
kernel that no counter shows**: it went from 0.4 to 4.5 GiB in 20 s. Tracing each page with 20,000 clients found 2.1 GiB
of it in the receive buffers of the network card:

- The driver (`e1000e`) cuts its buffers out of blocks of 32 KiB, for about 14 packets. A block is free only when all of
  its packets are. So one packet that waits can keep 32 KiB, while Linux counts about 2 KiB for it.
- Packets wait, as 100,000 clients share 1 Gb/s and nobody's request gets complete. With TLS in the kernel, nothing can
  be read before a whole record of 16 KiB is there: 96% of the clients had half of one waiting, 8 KiB on average.
- When all of `memory-mib` is lent, the other clients wait for a buffer, and what they have sent waits in the kernel.

The pause of 120 s from finding 1 is not the cause: nobody had waited for even the old 30 s.

#### What was tried

All with 100,000 clients. "TCP limit" is the last number of `net.ipv4.tcp_mem`, by default 1.4 GiB here.

| TLS | TCP limit | Uncounted memory of the kernel | Result |
| --- | --- | --- | --- |
| Kernel | 1.4 GiB | over 4.5 GiB, still growing | Out of memory |
| Kernel | 0.5 GiB | over 4.9 GiB, still growing | Stopped by the watchdog |
| OpenSSL (`tls-kernel: no`) | 1.4 GiB | over 3.4 GiB, still growing | Stopped by the watchdog |
| OpenSSL | 0.5 GiB | 3.3 GiB, stays there | 1.2 GiB left, then stopped by the watchdog |
| OpenSSL | 0.25 GiB | 2.4 GiB, stays there | Survives with 2.1 GiB left, but useless: 103 writes/s, 824 clients lost |

With 20,000 clients, `tls-kernel: no` helps a lot: 0.3 GiB more instead of 2.3, at the same speed. OpenSSL takes half a
record out of the socket. It costs time of the thread, 31% instead of 12%, and `send-threads` can not be used.

#### What apsiod does now

**Fixed: apsiod does not run out of memory any more, but it can not keep all of these clients.**

- It looks at the memory that the computer has left. When there is too little, it refuses new clients, and then closes
  the newest ones: see [Too many clients](setup.md#too-many-clients) and `reserve-mib`.
- From 4,096 clients on, OpenSSL decrypts what new ones send. The kernel still encrypts what is sent to them. This
  doubles how many can stay, as the next table shows.

100,000 clients that write 64 KiB at once, for 80 s, with the default settings unless noted. No run ended apsiod, and
the watchdog had nothing to do. Afterwards, the clients that were left were served as fast as before.

| Who decrypts | Receive window | Clients left | Written | Least memory left |
| --- | --- | --- | --- | --- |
| Kernel (1) | 4 KiB from 4,096 clients on | 30,439 | 81 MB/s | about 1.5 GiB |
| OpenSSL from 16,384 clients on | normal | 22,943 | 77 MB/s | 1.1 GiB |
| OpenSSL from 4,096 on | 1 packet | 57,849 | 74 MB/s | 1.1 GiB |
| OpenSSL from 4,096 on | 64 KiB | 58,052 | 72 MB/s | 1.1 GiB |
| **OpenSSL from 4,096 on: what apsiod does** | normal | **58,216** | 73 MB/s | 1.0 GiB |

(1) With `reserve-mib: 1500`, about as much as the default.

- **Small receive windows do not help,** though the client then can not send ahead. One packet for each client is enough:
  100,000 blocks of 32 KiB are 3.1 GiB, and 3.3 to 3.7 GiB is what was missing in all runs. So the code for it was
  removed again.
- **The clients that came first cost most.** With the kernel decrypting for 16,384 instead of 4,096, most of the others
  had to go.
- Each of these is one run, but the three with nearly the same settings differ by less than 1%.

The price: with 10,000 writers, the thread takes 22% instead of 11%, at the same speed and with no client lost. The
clients after the first 4,096 can not use `send-threads`, which may matter on a network much faster than 1 Gb/s. That was
not measured.

| Normal load, with the fix | Before | Now |
| --- | --- | --- |
| Small requests, 1,000 clients | 260,000/s | 264,000/s |
| 64 KiB written, 1,000 and 10,000 clients | 117 and 112 MB/s | 117 and 112 MB/s |
| 100,000 clients, mixed work for 60 s | 3,970/s | 3,957/s, nobody closed |
| 100,000 clients, 85 MB/s written for 40 s | 1,290/s | 1,286/s, nobody closed |

**100,000 clients that connect at the same moment** are no danger either: 9.9 GiB of memory were left. But 39,602 were
turned away, by the kernel and not by apsiod: more connections waited than its queue has room for. Those who were let in
were served normally. Clients have to try again, best after a random time.

#### What to do

- To keep all clients in such a burst, the computer needs more memory. How much was not measured.
- With less memory, set `max-clients` and `memory-mib` lower, so that further clients are refused before they begin.
- **`MemoryMax` in the unit does not protect the computer from this.** An earlier version of this page advised it. But
  Linux does not count these pages for the service: it stayed at 8.2 GiB while the computer lost another 3 GiB.
- Do not lower `tcp_mem` for this.
- Another network card may behave differently, as this depends on its driver.

## After the fixes

The same computers and settings, with the journal limit of the new units.

| | Before | After |
| --- | --- | --- |
| 1,000 clients writing for 45 s: closed | 67 | **0** |
| 10,000 clients: closed | 1,281 | **0** |
| Written | 117 and 112 MB/s | 117 and 112 MB/s |
| 100,000 clients connect: lines that journald dropped | 187,502 to 250,003 | **0** of 300,007 |
| Equal lines that Loki dropped, 10,000 clients | 511 of 41,281 | none found |
| Small requests, 1,000 clients | 258,000/s | 260,000/s |
| Small requests, 100,000 clients | 141,000/s | 138,000/s |

In a later run all of them left too, and all 400,007 lines were there.

Clients still wait long on a full network: 1% of the writes took more than 7.9 s with 1,000 clients and 37 s with
10,000, the longest 72 s. This is now visible: `apsiod.receive.duration` has 99% within 3.6 and 27 s, while
`apsiod.request.duration` still says 0.5 ms. Each result is from one run.

The lost packets of the write runs are mostly not finding 2. The card dropped 18,806 with 10,000 clients, and the
clients sent 2.35 million again, so most were probably lost in the switch.

### 100,000 clients for longer

With the default settings (TLS in the kernel) and a load below what the network can carry:

| | Mixed work, 150 s | Writing 64 KiB, 60 s |
| --- | --- | --- |
| Requests | 3,970/s | 1,290/s |
| To and from the clients | 35 and 20 MB/s | 0 and 85 MB/s |
| Half, 99% within | 1.2, 10 ms | 6.4, 18 ms |
| Longest | 25 s | 0.24 s |
| Clients lost, requests without an answer | 0, 0 | 0, 0 |

apsiod stayed at 6.4 GiB, and at least 5.9 GiB of the computer's memory were left all the time. The
longest delay is probably from lost packets: TCP doubles its wait each time, and 25.4 s is what seven losses in a row
take. apsiod answered those requests at once when they came. About 750 of them failed, in both parts of the test, because
of a mistake of the test program: it used a fid twice when its first request was late.

## Why small requests get slower with more clients

The first test could only guess. The profile answers it: a request takes 3.7 µs of processor time with 1,000 clients,
5.8 µs with 10,000 and 7.0 µs with 100,000. No single function is to blame. Those that grow most are the first to touch
something of a connection:

| | 1,000 | 100,000 |
| --- | --- | --- |
| `requiresNode` | 54 ns | 407 ns |
| `asio::detail::scheduler::run` | 44 ns | 354 ns |
| `fdget` (kernel: the socket) | 75 ns | 317 ns |
| `onResponseSent` | 29 ns | 214 ns |
| `isPending` | 53 ns | 213 ns |

That is what one expects when the data of 100,000 sessions does not fit into the caches of the processor. Cache misses
themselves were not counted.

Creating 100,000 files in one directory at once is slow for another reason: 13.3 s of processor time went into waiting
for the lock of that directory in the kernel (`osq_lock`), as only one thread can add a file at a time.

## What metrics cost

1,000 clients, 6 rounds of each in changing order, medians, and the range in brackets. The profiler ran all the time.

| | Without the code | Off | On |
| --- | --- | --- | --- |
| Small requests, as many as possible | 272,700/s (266,300–277,000) | 276,900/s (270,900–279,800) | 265,100/s (261,400–268,400) |
| 20,000/s: 99% within | 1.49 ms | 1.50 ms | 1.49 ms |
| Thread | 15.5% | 15.6% | 15.2% |
| Mixed work, 4,000/s: 99% within | 5.8 ms | 5.6 ms | 5.6 ms |
| Thread | 20.0% | 20.5% | 20.7% |

**Off, they cost nothing that can be measured. On, 4% of the highest rate, about 0.16 µs for each request, and nothing
measurable below that.** They were sent every 5 s here, three times as often as by default.

What apsiod reports is right: with 1,000 clients it counted 258,807 requests/s, and the clients 257,706. It takes 468
series in Prometheus.
