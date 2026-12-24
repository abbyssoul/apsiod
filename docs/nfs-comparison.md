# Comparison with NFS

Measured in December 2026, with apsiod 0.1.0 and the NFS server of Linux 6.17. **With the 9P client of the Linux kernel,
apsiod is not faster than NFS. With an [experimental client](#a-client-that-does-not-wait), it is as fast or faster in
most tests on a 1 Gb/s network**, also [between real computers](#two-real-computers). When work is
[repeated](#work-that-is-repeated), `git status` and `make` take about a twentieth of the time. The next sections are
about the kernel's client, in a virtual machine.

Several programs that use large files get about the same speed on a 1 Gb/s network. One program gets 70 to 75% of
it, and work with many small files takes 4 to 40 times as long.

The reason is mostly the 9P client in the Linux kernel, which `mount.9ps` uses: it sends more requests, one at a time.
A faster server would change little.

## Results

Medians of three rounds. Both NFS and apsiod are encrypted, with certificates on both sides: NFS with `xprtsec=mtls`,
and apsiod mounted by `mount.9ps` with its defaults. Bold is the better one, where they differ by more than 10%.

### 1 Gb/s, round trip 0.7 ms

| | NFS | apsiod |
| --- | --- | --- |
| Write a large file | **109 MB/s** | 74 MB/s |
| Read a large file | **114 MB/s** | 87 MB/s |
| Write 4 at once | 112 MB/s | 108 MB/s |
| Read 4 at once | 117 MB/s | 113 MB/s |
| Read 4 KiB somewhere in a file | 1.0 ms | 1.0 ms |
| The same, by 16 programs | **15400 /s** | 11900 /s |
| Attributes of a file, again | **0.01 ms** | 6.7 ms |
| Create a file of 4 KiB | **2.3 ms** | 16 ms |
| Open and read one | **2.2 ms** | 16 ms |
| List a tree with attributes, per file | **0.26 ms** | 11 ms |
| Remove a file | **2.1 ms** | 10 ms |

### 1 Gb/s, round trip 10 ms

| | NFS | apsiod |
| --- | --- | --- |
| Write / read a large file | **80 / 56 MB/s** | 23 / 31 MB/s |
| Write / read 4 at once | **82 / 86 MB/s** | 57 / 72 MB/s |
| Create / open and read a small file | **27 / 26 ms** | 189 / 160 ms |
| List a tree with attributes, per file | **7 ms** | 159 ms |

### No limit, round trip 0.05 ms

This shows the cost of the programs themselves, as on a network of 10 Gb/s or more.

| | NFS | apsiod | NFS without encryption |
| --- | --- | --- | --- |
| Write / read a large file | **534 / 481 MB/s** | 295 / 411 MB/s | 1140 / 1608 MB/s |
| Write / read 4 at once | **532** / 556 MB/s | 474 / 570 MB/s | 1260 / 1988 MB/s |
| Read 4 KiB somewhere in a file | 131 µs | **112 µs** | 94 µs |
| The same, by 16 programs | 22800 /s | **27900 /s** | 35900 /s |
| Attributes of a file, again | **5 µs** | 833 µs | 4 µs |
| Create a file of 4 KiB | **0.5 ms** | 2.0 ms | 0.4 ms |

apsiod answers small reads faster than NFS here, so the server itself is not what holds it back.

### Options of the mount

- `ktls` is 30 to 45% slower for large files without a network limit, but small requests take up to 45% less time. On the
  slower networks it changes little.
- `cache=loose` takes about half the time for small files on the slower networks, and answers repeated questions about attributes at once. It
  is still behind NFS, and it does not notice what others change on the server.

## Why

Requests for each operation in a directory of the mount, counted in the kernel:

| | NFS | 9P, `cache=none` |
| --- | --- | --- |
| Attributes of a file, first time | 4 | 7 |
| Attributes of a file, again | 0 | 7 |
| Create a file, write 4 KiB, close | 4 | 12 |
| Open, read, close | 4 | 10 |
| List 10 files with their attributes | 6 | about 4 for each file |

- **It forgets.** The 9P client either asks again for each part of a path, every time, or, with `cache=loose`, never
  again. NFS keeps attributes for some seconds, and asks again when a file is opened.
- **It waits.** Even for the answer to `Tclunk`, which only says that a file is no longer used.
- **One file at a time.** NFS gets a directory with all attributes in one reply. 9P asks about each file.
- **It does not read ahead.** One reader has one request of 1 MiB on its way. NFS has several.

## A client that does not wait

[`experiments/fuse`](../experiments/fuse/README.md) is a trial of a client that sends requests together instead of
waiting for each, and remembers attributes for 3 seconds. It speaks the same 9P2000.L to the same server. Medians of three
rounds, all encrypted. These were measured together on another day than the tables above, so compare within a table only.

"Synced" is with `--sync-on-close`: like NFS, it has the server put a file on the disk when it is closed. The others
do not, which is a weaker promise.

| 1 Gb/s, round trip 0.7 ms | NFS | Trial | Trial, synced | Kernel's 9P |
| --- | --- | --- | --- | --- |
| Write / read a large file, MB/s | 110 / 114 | 110 / 118 | 110 / 118 | 84 / 96 |
| Read 4 KiB somewhere in a file | 1.31 ms | 1.45 ms | 1.25 ms | 1.20 ms |
| Attributes of a file, again | 0.007 ms | 0.003 ms | 0.003 ms | 8.0 ms |
| Create a file of 4 KiB | 2.6 ms | 2.8 ms | **4.0 ms** | 21.5 ms |
| Open and read one | 2.5 ms | 1.3 ms | 1.5 ms | 19.0 ms |
| List a tree with attributes, per file | 0.28 ms | 0.15 ms | 0.17 ms | 15.6 ms |
| Remove a file | 2.4 ms | 2.6 ms | 2.0 ms | 12.0 ms |
| Unpack with `tar`, per file | 4.3 ms | 3.8 ms | **5.8 ms** | 30.4 ms |
| Search with `grep`, per file | 2.9 ms | 1.4 ms | 2.0 ms | 12.9 ms |

| 1 Gb/s, round trip 10 ms | NFS | Trial | Trial, synced | Kernel's 9P |
| --- | --- | --- | --- | --- |
| Write / read a large file, MB/s | 78 / 56 | 75 / 94 | 74 / 95 | 23 / 31 |
| Create a file of 4 KiB | 27 ms | 27 ms | **39 ms** | 196 ms |
| Open and read one | 27 ms | 16 ms | 16 ms | 167 ms |
| List a tree with attributes, per file | 7.1 ms | 5.2 ms | 5.3 ms | 165 ms |
| Unpack with `tar`, per file | 39 ms | 35 ms | **48 ms** | 243 ms |
| Search with `grep`, per file | 28 ms | 14 ms | 15 ms | 133 ms |

| No limit, round trip 0.05 ms | NFS | Trial | Trial, synced | Kernel's 9P |
| --- | --- | --- | --- | --- |
| Write / read a large file, MB/s | **1158** / 1204 | 901 / 1486 | 884 / 1734 | 773 / 1185 |
| Read 4 KiB, by 16 programs | **80000 /s** | 73000 /s | 70000 /s | 80000 /s |
| Create a file of 4 KiB | 0.16 ms | 0.13 ms | **0.25 ms** | 0.65 ms |
| Open and read one | **0.10 ms** | 0.13 ms | 0.14 ms | 0.56 ms |
| Search with `grep`, per file | **0.15 ms** | 0.31 ms | 0.20 ms | 0.51 ms |

- **Synced, it lost one round trip for each new file**, as it waited for the writes before it sent `fsync`, or set the
  time as `tar` does. The next section is about how to avoid that.
- **Without a limit on the network, FUSE has a price**: each operation wakes another process.
- NFS without encryption is still far faster for large files without a limit: 2526 / 3919 MB/s.

### With a server that keeps the order

libapsio now makes `fsync`, and requests that change attributes, wait for the writes before them. So a client can send
all of them together. Medians of five rounds, in a run of its own:

| Per file | NFS | Trial | Trial, ordered | Trial, synced | Trial, synced and ordered |
| --- | --- | --- | --- | --- | --- |
| Create, 0.7 ms | 3.3 ms | 2.5 ms | 2.3 ms | 4.2 ms | 2.8 ms |
| Unpack with `tar`, 0.7 ms | 4.8 ms | 4.5 ms | **2.7 ms** | 6.3 ms | 5.0 ms |
| Create, 10 ms | 27 ms | 27 ms | 27 ms | 39 ms | 28 ms |
| Unpack with `tar`, 10 ms | 39 ms | 37 ms | **25 ms** | 48 ms | 38 ms |

"Synced and ordered" is the fair comparison, as NFS also puts each file on the disk: it is about as fast as NFS. With
0.7 ms, rounds differ by up to 40%, so small differences there mean nothing.

The client asks the server for [this order](https://github.com/abbyssoul/libapsio/blob/master/docs/ordered-requests.md)
when it connects, and uses it by default. A server that does not promise it gets one request at a time. Medians of three
rounds with a round trip of 10 ms:

| Per file | NFS | Trial | Trial, synced | Trial, without the promise |
| --- | --- | --- | --- | --- |
| Create | 27 ms | 27 ms | 28 ms | 64 ms |
| Open and read | 27 ms | 16 ms | 17 ms | 63 ms |
| List a tree with attributes | 7.3 ms | 5.3 ms | 5.3 ms | 34 ms |
| Unpack with `tar` | 39 ms | 26 ms | 38 ms | 88 ms |
| Search with `grep` | 28 ms | 15 ms | 15 ms | 72 ms |

For those who use the kernel's client, changes in the relay of `mount.9ps` would not be enough: even without a network delay, the kernel's client
needs 0.5 to 0.8 ms for a `stat`, and NFS 0.005 ms when it has asked before. libapsio's
[proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/fewer-round-trips.md) compares the options.

## Two real computers

A laptop and a server with an NVMe disk, both wired with 1 Gb/s through the normal network, with a round trip of 0.55 ms.
Medians of five rounds of `test/speed/real.sh`, with the range in brackets. Before each test, the memory of client **and
server** was emptied. "Synced" is again the fair comparison with NFS. Bold is the faster one of "NFS, mTLS" and "Trial,
synced", where their ranges do not overlap and the medians differ by more than 2%.

| | NFS | NFS, mTLS | Trial, synced | Trial | Kernel's 9P |
| --- | --- | --- | --- | --- | --- |
| Write a large file, MB/s | 108 | **108** (107-108) | 104 (102-105) | 104 | 84 |
| Read a large file, MB/s | 116 | 115 (115-116) | 116 (116-116) | 116 | 92 |
| Write 4 at once, MB/s | 110 | 110 (109-110) | 111 (111-112) | 111 | 106 |
| Read 4 at once, MB/s | 116 | 116 (115-116) | 116 (109-116) | 116 | 109 |
| Read 4 KiB somewhere in a file | 0.51 ms | 0.57 ms (0.53-0.80) | 0.79 ms (0.74-0.80) | 0.69 ms | 0.63 ms |
| The same, by 16 programs | 16600 /s | 16600 /s (15300-16900) | 15200 /s (14700-15600) | 15700 /s | 15600 /s |
| Attributes of a file, again | 0.004 ms | 0.004 ms (0.004-0.006) | **0.002 ms** (0.001-0.003) | 0.003 ms | 3.0 ms |
| Create a file of 4 KiB | 2.8 ms | 2.9 ms (2.8-3.5) | **2.5 ms** (2.5-2.6) | 1.3 ms | 6.8 ms |
| Open and read one | 0.86 ms | 0.97 ms (0.94-1.46) | 0.95 ms (0.79-1.07) | 0.81 ms | 6.6 ms |
| List a tree with attributes, per file | 0.24 ms | 0.29 ms (0.26-0.31) | **0.07 ms** (0.06-0.07) | 0.07 ms | 4.4 ms |
| Remove a file | 1.7 ms | 1.8 ms (1.7-2.1) | **0.95 ms** (0.84-1.14) | 0.95 ms | 4.1 ms |
| Unpack with `tar`, per file | 4.5 ms | 4.6 ms (4.5-5.3) | **3.3 ms** (3.0-3.5) | 1.5 ms | 9.9 ms |
| Search with `grep`, per file | 1.1 ms | 1.2 ms (1.1-1.5) | 0.96 ms (0.85-1.16) | 0.96 ms | 5.0 ms |

What the network and the disk do without a file server:

| | Large file, write / read |
| --- | --- |
| Network alone | 113 / 117 MB/s |
| SFTP, one run | 108 / 111 MB/s |
| Disk alone, on the server | 3571 / 2567 MB/s |

- **Work with many small files is faster than NFS with mTLS**, with the same promise about the disk: `tar` takes about
  30% less time, removing about 45%, listing about 75%. Creating takes about 15% less.
- **One reader of small blocks is slower**, by about 0.2 ms for each. The ranges overlap, but NFS was faster in all ten
  rounds of this run and the next. The reason was found later, see [below](#where-the-time-of-a-small-read-went).
- **One writer of a large file is 3 to 4% slower.** Otherwise large files are as fast as the network, with each of them.
  SFTP is close to that too.
- **Opening and searching** are not clearly different: the ranges overlap.
- **With the server's memory not emptied**, in a second run of only these two, the picture is the same, the trial first:
  `tar` 4.0 and 5.3 ms, removing 1.3 and 2.0 ms, listing 0.07 and 0.33 ms, reading 4 KiB 0.81 and 0.63 ms. Here
  searching is faster too, 1.1 and 1.4 ms, but for creating the ranges overlap.
- **The server is not busy** with any of them. All its programs together used 0.39 processors while the trial wrote
  a large file and 0.47 for NFS with mTLS, and 0.20 and 0.14 while they read one. About 0.1 of that is not theirs.
- **Processor time of the client is not known** from this run, see [below](#the-changed-client-beside-nfs). Other
  programs on the laptop seem to have used about 1.5 processors for a large part of the run, which hides it. They may
  also be a reason for the wide ranges.

These are figures of three computers on one network. Wi-Fi and faster networks were not measured.

### Where the time of a small read went

Not into FUSE or 9P, but into waking up processors. An idle processor of this laptop takes 0.13 ms to wake from one
sleep state and 1 ms from a deeper one. A read needed three wake-ups: of the thread that asks, of the thread that takes
the answer, and of the program. Medians of 1500 reads of 4 KiB from the same server:

| | Idle laptop | Processors kept awake |
| --- | --- | --- |
| Through the mount | 0.73 ms | 0.27 ms |
| The same requests without FUSE, by one thread | 0.48 ms | 0.27 ms |
| Without FUSE, with the threads of the mount | 0.70 ms | 0.33 ms |

Now the thread that asks also takes the answer, and watches for it for up to 1 ms instead of sleeping. Medians of three
rounds, synced, with the range in brackets, on the same two computers. The server's memory was not emptied:

| | Before | Now |
| --- | --- | --- |
| Read 4 KiB somewhere in a file | 0.77 ms (0.75-0.80) | **0.41 ms** (0.39-0.42) |
| Create a file of 4 KiB | 3.1 ms (3.0-3.1) | **2.4 ms** (2.3-2.4) |
| Open and read one | 0.91 ms (0.89-0.94) | **0.52 ms** (0.42-0.52) |
| Remove a file | 1.2 ms (1.1-1.4) | **0.62 ms** (0.57-0.71) |
| Unpack with `tar`, per file | 4.0 ms (3.9-4.1) | **3.0 ms** (2.9-3.2) |
| Search with `grep`, per file | 1.1 ms (1.0-1.2) | **0.71 ms** (0.63-0.74) |

Large files are as fast as before. The laptop's processors were not busy for longer in total, as each operation ends
sooner. With a round trip of 10 ms nothing changes, as the client does not watch then.

### The changed client beside NFS

The same two computers a day later, with the change above and the server's memory emptied before each test. Medians of
five rounds, with smaller large files (256 MiB). Bold as before.

| | NFS | NFS, mTLS | Trial, synced |
| --- | --- | --- | --- |
| Write a large file, MB/s | 109 | **106** (106-107) | 102 (101-104) |
| Read a large file, MB/s | 116 | 114 (114-114) | 116 (116-116) |
| Write 4 at once, MB/s | 110 | 108 (107-108) | **111** (110-111) |
| Read 4 at once, MB/s | 116 | 114 (114-114) | 116 (116-116) |
| Read 4 KiB somewhere in a file | 0.63 ms | 0.74 ms (0.68-0.81) | **0.52 ms** (0.43-0.53) |
| The same, by 16 programs | 16500 /s | **15900 /s** (15600-16100) | 14500 /s (14400-15000) |
| Create a file of 4 KiB | 3.4 ms | 3.5 ms (3.4-3.6) | **2.5 ms** (2.4-2.6) |
| Open and read one | 1.3 ms | 1.4 ms (1.3-1.4) | **0.62 ms** (0.56-0.65) |
| List a tree with attributes, per file | 0.39 ms | 0.39 ms (0.27-0.42) | **0.07 ms** (0.06-0.08) |
| Remove a file | 2.1 ms | 2.1 ms (1.8-2.1) | **0.57 ms** (0.56-0.61) |
| Unpack with `tar`, per file | 5.2 ms | 5.3 ms (5.3-5.4) | **2.8 ms** (2.8-3.0) |
| Search with `grep`, per file | 1.4 ms | 1.6 ms (1.4-1.7) | **0.77 ms** (0.64-0.82) |

- **All work with small files takes less time than with NFS**, also without encryption: from 25% less for creating to
  80% less for listing. A single small read takes 30% less than with NFS and mTLS.
- **NFS is still faster in two tests**: one writer of a large file by 5%, and 16 programs that read small blocks by 9%.
- **NFS was slower for small files than on the day before**, probably as nothing else ran on the laptop this time, and NFS
  has to wake up processors too. Then the lead is smaller on a busy computer. This was not tested.
- **Processor time of the client**, for the same work, with whatever else runs in the background: 33% more than NFS with
  mTLS for single small reads, 24% more for creating, 57% more for writing 4 large files at once, and 8% more for `tar`.
  15 to 20% less for opening, searching and removing. While it watches, the client keeps one processor busy, which a
  battery may notice. That was not measured.

### Between two servers

Two other computers, wired with 1 Gb/s, with the server of [Without copies](#without-copies). Server A has a new and fast
processor (28 threads, Linux 7.3), B an older one (8 threads, Linux 7.0). Medians of five rounds with large files of
512 MiB. The apsiod before that change was measured in the same rounds. Bold as before.

| | A serves: NFS | NFS, mTLS | Trial, synced | B serves: NFS | NFS, mTLS | Trial, synced |
| --- | --- | --- | --- | --- | --- | --- |
| Write a large file, MB/s | 113 | **112** | 109 | 111 | **110** | 106 |
| Read a large file, MB/s | 116 | 115 | 116 | 117 | 115 | 116 |
| Write 4 at once, MB/s | 114 | 112 | **115** | 112 | 111 | **114** |
| Read 4 at once, MB/s | 116 | 115 | 116 | 117 | 116 | 116 |
| Read 4 KiB somewhere in a file | 0.63 ms | 0.77 ms | 0.49 ms | 0.37 ms | 0.42 ms | **0.26 ms** |
| The same, by 16 programs | 18600 /s | 17900 /s | 17300 /s | 17400 /s | 16200 /s | 16500 /s |
| Create a file of 4 KiB | 3.1 ms | 3.2 ms | **2.0 ms** | 3.2 ms | 3.3 ms | 1.7 ms |
| Open and read one | 1.3 ms | 1.5 ms | **0.55 ms** | 0.88 ms | 0.90 ms | **0.46 ms** |
| List a tree with attributes, per file | 0.08 ms | 0.08 ms | 0.06 ms | 0.05 ms | 0.06 ms | 0.05 ms |
| Remove a file | 2.0 ms | 2.0 ms | **0.65 ms** | 1.9 ms | 2.1 ms | **0.56 ms** |
| Unpack with `tar`, per file | 4.8 ms | 5.0 ms | **2.5 ms** | 4.9 ms | 5.0 ms | **1.9 ms** |
| Search with `grep`, per file | 1.5 ms | 1.8 ms | **0.66 ms** | 1.1 ms | 1.4 ms | **0.73 ms** |

- **Small files are faster than with NFS here too**, in all rounds: `tar` takes 50 to 60% less time than with NFS and
  mTLS, creating 40 to 50%, and a small read about 35%. Listing is not clearly different, unlike from the laptop.
- **One writer of a large file is slower**: 3 to 4% here, and 7% with files of 2 GiB.
- **Without copies, and with encryption by the kernel, nothing got faster or slower**, as the network is the limit. Nor
  could the server's processor time be told apart from what else ran there: reading took about a tenth of a
  processor. That gain needs a faster network, or many clients.
- **The client pays for it with processor time.** With A as the client, creating takes 1.4 ms of processor time for each
  file, against 0.26 ms with NFS and mTLS, and `tar` 4 times as much. With B or the laptop as the client, small files
  cost about the same as with NFS, or up to 40% more. Writing large files takes 1.4 to 3 times as much on A and B.
- **An error was found**: on Linux 7.3, the client read large files at half the speed, as it asked for everything twice.
  That kernel asks for up to 1 MiB at once, more than the client reads ahead in one request. The figures of "B serves"
  are from after the correction. Linux 6.17 and 7.0 are not affected, except for programs that read directly.

## Work that is repeated

The server can tell the [experimental client](../experiments/fuse/README.md#news-about-changes) what others change, so it
remembers for a minute instead of 3 seconds. This is work done again after 35 seconds, in the virtual machine, in
microseconds for each file or name. NFS uses mTLS.

| Round trip 0.7 ms | NFS | Without news | With news |
| --- | --- | --- | --- |
| Attributes | 932 | 154 | 10 |
| Read small files | 1711 | 924 | 821 |
| `git status` | 1017 | 1115 | 78 |
| Names that do not exist | 15 | 766 | 18 |
| `make` with nothing to do | 1702 | 1506 | 62 |

| Round trip 10 ms | NFS | Without news | With news |
| --- | --- | --- | --- |
| Attributes | 14410 | 5728 | 20 |
| Read small files | 23498 | 12837 | 10681 |
| `git status` | 16219 | 27513 | 1982 |
| Names that do not exist | 327 | 10618 | 40 |
| `make` with nothing to do | 23822 | 22286 | 399 |

libapsio's [proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/change-notifications.md#results)
explains the figures, and what it costs.

### Between two servers, again

The computers of [Between two servers](#between-two-servers), on 24 December 2026, with libkasofs 0fa9339 and libapsio
d2f779d. 500 small files, medians of four rounds, again 35 seconds after the first time and in microseconds. NFS uses
mTLS, and the trial puts files on the disk when they are closed.

| | A serves: NFS | Without news | With news | B serves: NFS | Without news | With news |
| --- | --- | --- | --- | --- | --- | --- |
| Attributes | 637 | 74 | **7** | 459 | 53 | **11** |
| Read small files | 994 | 411 | **377** | 795 | 440 | **413** |
| `git status` | 665 | 381 | **22** | 482 | 442 | **26** |
| Names that do not exist | 17 | 339 | **12** | **12** | 280 | 22 |
| `make` with nothing to do | 1058 | 605 | **53** | 951 | 608 | **52** |

- **`git status` and `make` take 4 to 6% of the time of NFS**, and with news 6 to 9% of the time without, in all rounds.
- **Names that do not exist** were the weak point: 20 times as slow as NFS. Now it depends on the direction which of
  the two is faster.
- **Reading small files gains 9%** from the news, as each `open` asks the server. It takes 40 to 50% less time than with
  NFS.

Work for the first time, medians of five rounds:

| | A serves: NFS | Before | Without news | With news | B serves: NFS | Before | Without news | With news |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Write a large file, MB/s | 112 | 115 | 115 | 115 | 110 | 115 | 115 | 115 |
| Read a large file, MB/s | 115 | 116 | 116 | 116 | 115 | 116 | 116 | 116 |
| Write 4 at once, MB/s | 113 | 115 | 115 | 115 | 112 | 115 | 115 | 115 |
| Read 4 KiB somewhere, ms | 0.53 | 0.34 | 0.33 | 0.33 | 0.46 | 0.25 | 0.26 | 0.26 |
| The same, by 16 programs, /s | 18800 | 18000 | 19000 | 18100 | 17100 | 16500 | 16500 | 16400 |
| Create a file of 4 KiB, ms | 3.2 | 2.0 | 2.0 | 2.1 | 3.3 | 2.0 | 1.8 | 1.9 |
| Open and read one, ms | 1.16 | 0.41 | 0.42 | 0.41 | 1.11 | 0.53 | 0.45 | 0.45 |
| List a tree, per file, ms | 0.05 | 0.05 | 0.05 | 0.05 | 0.06 | 0.10 | 0.08 | 0.08 |
| Remove a file, ms | 2.0 | 0.62 | 0.64 | 0.64 | 2.1 | 0.55 | 0.52 | 0.56 |
| Unpack with `tar`, per file, ms | 4.9 | 2.5 | 2.5 | 2.5 | 5.0 | 2.1 | 2.0 | 2.2 |
| Search with `grep`, per file, ms | 1.51 | 0.54 | 0.60 | 0.57 | 1.40 | 0.57 | 0.56 | 0.62 |

*Before* is the server with libkasofs a90ef89 and libapsio 11ff3c0. The other two columns use the new server.

- **One writer of a large file is now faster than with NFS**, by 3 to 5% in all ten rounds. It was 3 to 4% slower in the
  earlier run. *Before* has that already: it is from the improvements of large writes. Files of 2 GiB were not measured.
- **The news costs little here:** in most tests, the difference is within what two equal runs differ by. The exception is
  creating files with A as the server: 6% slower, in all five rounds. With B it was 9% faster in the median. On one
  computer, it costs 13 µs for each file, with the same messages, so the reason for the 6% is not known.
- **The faster code of the server makes no clear difference** to the time in most tests, as expected. Opening and
  reading small files was faster in all rounds with B as the server, by 22%, and by 10% when repeated with A. But `grep`
  was 7% slower with A. The processor time of the server is too small to tell apart from what else runs there.

## Without copies

A later server sends large reads from the memory of the kernel to the network without copying them, has the kernel
encrypt, and its gateway hands each connection over to the daemon of the user. This compares it with the one before,
both with the trial client. Everything is on one computer, without a real network, so that the processors are the limit.
Better quartile of 10 to 20 rounds.

| | Speed, before | after | Server's processor time, before | after |
| --- | --- | --- | --- | --- |
| Read a large file | 1380 MB/s | **1900 MB/s** | 0.72 s/GB | **0.52 s/GB** |
| Read 4 at once | 1080 MB/s | **1410 MB/s** | 0.93 s/GB | **0.71 s/GB** |
| Write a large file | 680 MB/s | 700 MB/s | 1.11 s/GB | 1.00 s/GB |
| Read 4 KiB somewhere in a file | 37 us | 37 us | 17 us | 17 us |
| Open and read a file of 4 KiB | 123 us | 120 us | 73 us | 70 us |
| Read a large file, gateway | 1750 MB/s | **2600 MB/s** | 0.75 s/GB | **0.39 s/GB** |
| Write a large file, gateway | 880 MB/s | **1000 MB/s** | 1.06 s/GB | **0.67 s/GB** |
| Read 4 KiB somewhere, gateway | 31 us | **23 us** | 19 us | **10 us** |
| Open and read 4 KiB, gateway | 71 us | 70 us | 70 us | **41 us** |

- **A gateway costs nothing any more** once a client is connected.
- **On a 1 Gb/s network, large files are not faster**, as the network was the limit already. The server has less to do.
- **Do not compare the rows with and without a gateway:** they were measured one after the other, and the laptop slowed
  its processors down in between. Before and after took turns, so those can be compared.
- **The client got no faster with encryption by the kernel**, so it still uses OpenSSL. With ChaCha20, which `mount.9ps`
  uses in the kernel, reading was half as fast on this processor.

## One writer of a large file

NFS was a few percent faster at this on a 1 Gb/s network, while four writers at once were as fast as with NFS. So the
server was not the limit. There were two reasons, and both are gone. The tables above were measured before that.

- **The client let the network run dry.** It let a program go on until 8 writes were on their way, and then waited for
  the answer to the last one. By then all were done. Now a program goes on with every answer.
- **The server began to use the disk late.** The end of the file was still in memory when it was synced. Now `HostFS`
  has the kernel begin at once with large writes.

This is with a program that behaves like a cable of 1 Gb/s with a round trip of 0.55 ms, and files of 512 MiB. The most
it can carry is 117.5 MB/s. Better quartile of 4 rounds for one writer, and of 2 for four, on a laptop with a slower
disk than the server above:

| | Before | Client changed | Client and server changed |
| --- | --- | --- | --- |
| Write a large file | 99 MB/s | 106 MB/s | **117 MB/s** |
| Write 4 at once | 110 MB/s | | **117 MB/s** |

- **It was not repeated with two real computers yet**, nor beside NFS. With a faster disk, the server's part matters
  less.
- **The client needs more processor time** for it on such a network, 2.6 instead of 1.8 s/GB. Without a limit on the
  network it does not. The reason is not known.
- **Copying less did not help.** With encryption, every way to do that for writes took as much processor time or more.

## How it was measured

This is about the virtual machine. The [plan](real-machines.md) describes the setup of the two real computers.

[`test/speed`](../test/speed) has the scripts, see [CONTRIBUTING](../CONTRIBUTING.md#speed). `speed.py` also works with
real computers: it needs only the commands that mount and unmount.

- Client and server are in one virtual machine with 4 processors, in separate network namespaces. `netem` adds the
  delay and the limit. Waking a process costs more in a virtual machine, which is worse for the relay than for NFS in
  the kernel.
- The files are on ext4 in memory, so disks play no role. NFS puts a file on the disk when it is closed, 9P only on
  `fsync`. With a real disk, that would slow NFS down when it creates files, but it also keeps them safer.
- The client's memory is empty before each test, except for "again". The server's is not.
- NFS 4.2 with default options and 16 threads. Its user space programs were not installed, so small scripts replace
  `exportfs`, `mountd` and `tlshd`. They only take part in the mount, not in what is measured. The cipher of NFS was the
  default of OpenSSL, AES-256-GCM.
- apsiod was used directly. Through the gateway for several users, it was about 20% slower for reading in an earlier
  measurement, and small requests took 1.5 times as long. [Since then](#without-copies) the gateway steps aside.
