# Comparison with NFS

Measured in December 2026, with apsiod 0.1.0 and the NFS server of Linux 6.17. **With the 9P client of the Linux kernel,
apsiod is not faster than NFS. With an [experimental client](#a-client-that-does-not-wait), it is as fast or faster in
most tests on a 1 Gb/s network.** The next sections are about the kernel's client.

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

## How it was measured

[`test/speed`](../test/speed) has the scripts, see [CONTRIBUTING](../CONTRIBUTING.md#speed). `speed.py` also works with
real computers: it needs only the commands that mount and unmount.

- Client and server are in one virtual machine with 4 processors, in separate network namespaces. `netem` adds the
  delay and the limit. **Two real computers were not tried**, and waking a process costs more in a virtual machine,
  which is worse for the relay than for NFS in the kernel.
- The files are on ext4 in memory, so disks play no role. NFS puts a file on the disk when it is closed, 9P only on
  `fsync`. With a real disk, that would slow NFS down when it creates files, but it also keeps them safer.
- The client's memory is empty before each test, except for "again". The server's is not.
- NFS 4.2 with default options and 16 threads. Its user space programs were not installed, so small scripts replace
  `exportfs`, `mountd` and `tlshd`. They only take part in the mount, not in what is measured. The cipher of NFS was the
  default of OpenSSL, AES-256-GCM.
- apsiod was used directly. Through the gateway for several users, it was about 20% slower for reading in an earlier
  measurement, and small requests took 1.5 times as long.
