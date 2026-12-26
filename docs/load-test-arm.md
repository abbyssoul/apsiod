# Load test: Raspberry Pi 5 as the server, and mixed work

**Status:** run on 26 December 2026 with apsiod 661378e and the libraries that it pins (libapsio 065de06). What was
found is fixed since, and the runs were repeated the same day: see [after the fixes](#after-the-fixes). The [first
load test](load-test.md) explains the method, and has more about many clients.

A Raspberry Pi 5 **fills its 1 Gb/s network** with large reads and writes, as the x86 server does, and serves **50,000
clients** that read and write, as fast as 1,000. It is about 5 times slower where only the processor counts. Mixed work
showed three problems that reads alone did not: writes that wait 40 ms, a slow disk that holds up everybody, and small
requests that wait behind large ones. The first two are fixed, the third needs a setting of the system. The fixes make
`getattr` 8% slower when the Pi's processor is the limit.

## Setup

| | Pi | x86 |
| --- | --- | --- |
| Processor | 4 Cortex-A76 cores, 2.4 GHz | 8 fast cores of up to 5.3 GHz, 12 slow ones |
| Memory | 8 GiB | 15 GiB |
| System | Linux 7.0, 1 Gb/s with one receive queue | Linux 7.3, the same |
| apsiod | built on the Pi with GCC 15.2, in 10 minutes. All 22 unit and 47 integration tests pass (5 skipped) | GCC 15.2 |

- **Clients:** the same two computers for both, on the same switch. TLS 1.3 with certificates, encrypted by the kernel.
- **Files** are in memory (tmpfs), unless it says otherwise, so that disks do not hide the difference.
- **Mixed work**, by number of requests: 40% `getattr`, 15% open, read 4 KiB and close, 20% read 4 KiB, 10% write 4 KiB,
  3% create, write 4 KiB and remove, 7% read 64 KiB, 3% write 64 KiB, 1% read and 1% write 256 KiB. **Small work** has only
  the small ones of these. Open and create count as one, but are four requests one after another.
- Each run is 4 to 20 s. Most were made once, so small differences mean nothing. Delays are from when a request was due.
- "Thread" is the one thread that serves all connections.

## Results

| | Pi | x86 |
| --- | --- | --- |
| Handshakes, 10,000 at once | all, in 16.3 s | all, in 4.5 s |
| 1,000 at once | all, in 1.8 s | all, in 1.0 s |
| `getattr`, 1,000 clients | 57,000/s | 280,000/s |
| 10,000 clients | 51,000/s | 161,000/s |
| Small work, 1,000 clients | 21,600/s, thread 100% | 65,000/s, network full |
| Mixed work, 1,000 clients | 9,500/s, 83 MB/s out and 53 in | 12,800/s, 113 out and 68 in, network full |
| server kept off core 0 (see below) | 13,400/s, 114 out and 73 in, network full | |
| **Mixed work, 4,000/s in total**, half within | 1.06 ms, thread 33% | 1.20 ms, thread 22% |
| 10,000 clients | 1.10 ms, thread 35% | 1.20 ms, thread 22% |
| 50,000 clients | 1.06 ms, thread 37% | not measured |
| Read 1 MiB, 20 clients | 117 MB/s | 117 MB/s |
| Write 256 KiB, 20 clients | 118 MB/s | 117 MB/s |
| Read 64 KiB, 1,000 and 10,000 at once | 116 and 115 MB/s | 116 and 116 MB/s |
| Write 64 KiB, 1,000 and 10,000 at once | 116 and 95 MB/s | 117 and 96 MB/s |

No client was lost or left without an answer in any of these, and the Pi stayed below 51 °C.

**How many clients the Pi holds**

- **50,000** with files open, mixed work, and all of them reading 64 KiB at once (115 MB/s): 4.7 GiB, nobody lost.
- **100,000** connected in 186 s. 20,000 `getattr`/s: half within 0.68 ms. When they began to read files, the kernel killed
  apsiod at the 6,500 MiB that the service was allowed. That was partly the setting of the test, `memory-mib: 6400`, but
  see [memory](#4-active-clients-take-more-memory-than-is-counted).

**Where the Pi's time goes:** 75% of the thread is in the kernel with `getattr`, and 85% with mixed work, mostly in its
network code. apsiod's own code is 22% and 12%. While clients connect, it is the elliptic curves of the certificates.

## What was found

### 1. Writes of 64 KiB and more wait 40 ms after a pause

With 1,000 clients at an easy pace, half of the 64 KiB writes took more than 41 to 45 ms, on both servers. A read of
256 KiB took 4 ms.

TCP sends only about 14 KiB to begin with after a pause, and then waits for an acknowledgement. The server delays that by
40 ms, as it hopes to send it with an answer. The likely reason why it does not come sooner: a TLS record has up to 16 KiB,
and the kernel gives none of it to apsiod until all has arrived, so nothing is taken out of the queue.

| Writes of 64 KiB, half and 99% within | Now | Acknowledged at once |
| --- | --- | --- |
| Pi | 41 ms, 85 ms | 2.5 ms, 7.7 ms |
| x86, one client computer | 45.6 ms, 129 ms (the other one, same run) | 3.5 ms, 8.8 ms |

**Fixed** in libapsio: the server limits the delay to 2 ms (`TCP_DELACK_MAX_US`). That needs Linux 6.15 on the server. On
older ones it asks for quick acknowledgements after each response (`TCP_QUICKACK`). This was the first attempt, and helps
only in part: the kernel does it for a few packets, and small requests use those up. If only large writes are sent, 99%
were done within 4 ms, but with mixed work half of the 256 KiB writes still took 48 ms. There, `quickack 1` in the
server's route to the clients helps, as in the table above.

### 2. A slow disk holds up everybody

With the files on the Pi's SD card, mixed work once fell from 9,500 to 1,230 requests/s. Half of the `getattr` then took more
than 323 ms, although they need no disk, and the thread was 10% busy. At the easy pace, 99% took up to 149 ms instead of
1.8 ms. A second run got 9,100/s, so it depends on what the card is doing.

The thread was seen waiting in `ext4_create`, for the journal of the file system. Reads and writes are left to other
threads, but `open`, `create`, `rename` and removing are not: libapsio's design says that they are short
"unless the disk is very slow". The disk of the x86 server showed nothing of this.

**Fixed** in libkasofs, libapsio and apsiod: these are left to the file threads too, and requests keep the order that is
promised to clients. That alone was not enough. With another program that writes to the card all the time, the thread was
still found waiting in 726 of 12,040 samples, and 700 of them were in `close`: the disk frees a removed file when its last
descriptor is closed. Now the threads do that as well.

### 3. Small requests wait behind large ones in the network card's queue

While 20 clients read and write without a pause, half of the `getattr` of others take 12 ms, on both servers. That is
the transmit queue: 1,000 packets (`pfifo_fast`) at 1 Gb/s are 12 ms.

| On the Pi, 20 clients stream | `pfifo_fast` | `fq limit 300000` |
| --- | --- | --- |
| `getattr`, half within | 12 ms | 2.8 ms |
| 99% within | 39 ms | 216 ms |
| Written in total | 50 MB/s | 107 MB/s |

Writes gain because their acknowledgements wait in the same queue. The slowest 1% got worse, probably as lost packets are
repeated after 200 ms. That was not looked into. **Described** in the [setup guide](setup.md#with-many-clients), with
this price. `fq_codel` was not tried.

### 4. Active clients take more memory than is counted

With a file open and data read and written, a TLS client took 70 KiB on x86, and 69 to 80 KiB on the Pi, while the manual
of `memory-mib` said 55.

The manual was more wrong than the count. A client that has used a file thread keeps room for a second request, which is
16 KiB more, and was counted. Up to 32 MiB of buffers for large messages are kept for all clients together, and were
counted too. Not counted were 5 KiB of OpenSSL for each client, and 0.6 KiB for each request.

**Fixed** in libapsio: a client counts as 60 KiB when it has connected, and 76 KiB when it has used a file thread. A
test compares that with what is really allocated: they are within 3%. The check found something worse. With 6,000
clients and `memory-mib: 256`, requests took the part of the memory that is meant for large messages, and **439 of the
4,257 clients that had been let in were disconnected**. Now requests leave that part alone:

| `memory-mib: 256`, 6,000 clients come | Before | Now |
| --- | --- | --- |
| Let in | 4,257 | 3,889 |
| Disconnected later, with mixed work | 439 | 0 |
| Real memory | 277 MiB, before the mixed work | 261 MiB at most |

### 5. The server and the network card can share a core

The Pi handles all interrupts of the network card on core 0. In some runs the scheduler put the server's thread there
too, with the other three cores nearly idle. With `CPUAffinity=1-3` for the service, mixed work went from 9,500 to 13,400
requests/s, which fills the network.

**Described** in the [setup guide](setup.md#with-many-clients). It does nothing for small requests, where the thread is
the limit on any core.

## After the fixes

The old and the new version took turns on the Pi, both built there. Files in memory, the server kept off core 0, two
runs of each, 1,000 clients:

| On the Pi | Before | After |
| --- | --- | --- |
| **Write 64 KiB**, 4,000 requests/s in total, half within | 41 to 42 ms | **3.9 ms** |
| 99% within | 85 to 87 ms | 11 ms |
| **Write 256 KiB**, half within | 45 ms | **6.5 ms** |
| 99% within | 93 to 95 ms | 26 to 31 ms |
| Mixed work without a pause | 13,500/s, network full | 13,800/s, network full |
| Write 64 KiB meanwhile, 99% within | 415 to 440 ms | 191 to 229 ms |
| Small work | 21,200/s | 21,000/s |
| `getattr` | 57,500/s | **52,600/s, 8% fewer** |

`getattr` lost as the server acknowledges more often when answers take longer than 2 ms, which they do when the thread is
at 100%.

**A slow disk:** files on the SD card, while another program writes 16 MiB and calls `fsync`, again and again. Four runs
of the old version and five of the new one. One of the five was cut short by the time limit of the test, as deleting
old files before it took 41 s, and is left out.

| On the Pi's SD card | Before | After |
| --- | --- | --- |
| Mixed work | 6,400 to 7,500/s | **9,000 to 10,400/s** |
| `getattr` in it, 99% within | 646 to 763 ms | **233 to 237 ms** |
| `getattr` at 2,000 requests/s in total, 99% within | 104 to 646 ms | **3 to 508 ms** |
| The same without a log, one run | not measured | 1.9 ms, 99.9% within 11 ms |

What still waited in the new version was the **log of the server**, a file on the same card: without it, the thread
never waited for the disk again. So a log on a slow disk could hold up everybody. **Solved since:** a thread of its own writes the
log, and lines are dropped if it can not keep up. This was tested with a log that nobody reads, and not on the Pi again.

**On x86**, 1,000 clients, one run each, before closing was left to the threads: at 4,000 requests/s in total, half of
the 64 KiB writes are done within 4.0 ms instead of 42, and those of 256 KiB within 7.5 instead of 14. Everything else
is as before: 270,000 `getattr`/s (280,000), 65,000/s small work and 13,000/s mixed work. 10,000 clients at once
connect in 4.4 s (4.5), and in 16.5 s (16.3) on the Pi. Large reads and writes fill the network as before, also with
10,000 clients. No client was lost.

Without a network, over loopback on a third computer, handing work over costs more: 9% fewer `open` and 10% fewer
`create` in a second, and 0.02 to 0.04 ms more for a client that waits for each. `getattr` and mixed work are as fast as
before. This is the final version, in four runs of each. The very first run, of the old version, is left out: it was far
faster than all others of either version.

## What is left

- Lookups, listings and changes of attributes still run on the server's thread.
- The runs on x86 were not repeated after closing was left to the threads. Those on the Pi were.
- 50,000 and 100,000 clients on the Pi were not repeated. By the new count, 50,000 active ones need `memory-mib: 4300`.

More requests or handshakes for each second on the Pi need [several threads that serve
connections](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/ten-thousand-clients.md): three cores are
nearly idle when its thread is at 100%.
