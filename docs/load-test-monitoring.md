# Load test with logs, metrics and profiles

**Status:** run on 26 December 2026 with apsiod 927a8b4 and the libraries that it pins (libapsio 7fb138c). Findings 1,
3, 4 and 5 are fixed since and [tested again](#after-the-fixes). Finding 2, the network card, and [a new
one](#6-100000-clients-that-write-need-more-memory-than-the-limit-says) are open.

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

### 6. 100,000 clients that write need more memory than the limit says

Found while testing the fixes. When 100,000 clients wrote 64 KiB each, all at once, the server's computer ran out of
memory after 27 s, and Linux ended apsiod. Nothing else on it was ended.

`memory-mib` was 8192, and the computer had 15 GiB, with other services on it. apsiod itself stayed below its limit, at
6.8 GiB. In those 27 s it grew by only 0.4 GiB, but the computer lost 3.7 GiB. Of that, 0.6 GiB were the queues of the
sockets. **Where the rest went is not known**, only that it is memory of the kernel, which apsiod does not count.

The longer pause of finding 1 is not the cause: nobody had waited for even the old 30 s. The run before the fixes did
not have this phase.

**Until this is understood:** set `memory-mib` far lower than the memory of the computer with this many clients, and
give the unit a `MemoryMax`, so that a lack of memory stays with apsiod.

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

That the clients leave, another 100,000 lines, was not tested, as [the server was
ended](#6-100000-clients-that-write-need-more-memory-than-the-limit-says) before.

Clients still wait long on a full network: 1% of the writes took more than 7.9 s with 1,000 clients and 37 s with
10,000, the longest 72 s. This is now visible: `apsiod.receive.duration` has 99% within 3.6 and 27 s, while
`apsiod.request.duration` still says 0.5 ms. Each result is from one run.

The lost packets of the write runs are mostly not finding 2. The card dropped 18,806 with 10,000 clients, and the
clients sent 2.35 million again, so most were probably lost in the switch.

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
