# io_uring instead of epoll

An experiment of December 2026: does apsiod get faster if libapsio does its I/O with io_uring? The code is not part of
libapsio. **On a 1 Gb/s network it makes no difference to large files, and at most about 10% to small ones. The largest
gain, two to three times the speed for encrypted large files on a faster network, is mostly not due to io_uring: it
comes from encrypting on several processors, which also works with epoll.**

## What was compared

Everything was built as C++23, Linux only, with liburing 2.15. The daemon has one thread for its event loop, and 16 for
files.

| Name | |
| --- | --- |
| epoll | libapsio as it is. The reference for all ratios below |
| epoll, threads send | The same, but the 16 threads also send large answers. A control, to tell the two effects apart |
| Asio's ring | Asio's own io_uring backend, `ASIO_HAS_IO_URING` and `ASIO_DISABLE_EPOLL`, with no other change |
| ring | Files and the data of kernel TLS go through the ring as well |
| ring, offload | Also transfers from 128 KiB on are left to threads of the kernel (`IOSQE_ASYNC`) |
| ring, tuned | Also one system call for each turn of the loop (`SINGLE_ISSUER`, `DEFER_TASKRUN`) |

Two computers took turns as the server: A with an i7-14700 and Linux 7.3, B with an i7-9700T and Linux 7.0.
C++23 instead of C++17 makes no difference: the medians are within 4% in all 44 comparisons.

## Load on the computer itself

Requests per second relative to epoll, median of 5 rounds, over TCP with kernel TLS. This shows the limits of the
server, without the network. Single rounds differ by about 10%, so medians between 0.95 and 1.05 mean nothing.

| Clients and work | | epoll | threads send | Asio's ring | ring | ring, offload | ring, tuned |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1, attributes | A | 63100 /s | 1.01 | 1.00 | 1.00 | 1.00 | 0.99 |
| | B | 32500 /s | 0.99 | 0.99 | 0.99 | 0.96 | 0.98 |
| 256, attributes | A | 249000 /s | 0.97 | 1.02 | 1.11 | 1.12 | 1.11 |
| | B | 86800 /s | 1.01 | 1.01 | 1.28 | 1.27 | 1.26 |
| 64, read 4 KiB | A | 200000 /s | 1.00 | 1.02 | 1.08 | 1.09 | 1.10 |
| | B | 72000 /s | 1.01 | 0.99 | 1.19 | 1.23 | 1.25 |
| 32, write 4 KiB | A | 160000 /s | 0.99 | 0.98 | 1.23 | 1.25 | 1.27 |
| | B | 64300 /s | 0.99 | 0.96 | 1.19 | 1.21 | 1.26 |
| 16, create files | A | 188000 /s | 1.01 | 1.01 | 1.15 | 1.14 | 1.18 |
| | B | 55500 /s | 0.99 | 1.00 | 1.23 | 1.32 | 1.19 |
| 1, read 1 MiB | A | 1.5 GB/s | 1.01 | 1.01 | 1.11 | 1.11 | 1.11 |
| | B | 1.2 GB/s | 0.99 | 1.01 | 0.98 | 0.97 | 0.98 |
| 16, read 1 MiB | A | 5.1 GB/s | **2.26** | 1.01 | **2.29** | **2.30** | **2.31** |
| | B | 1.9 GB/s | **2.83** | 1.01 | **2.81** | **2.71** | **2.83** |
| 128, read 1 MiB | A | 4.1 GB/s | 1.77 | 0.99 | 1.37 | **2.78** | **2.78** |
| | B | 1.5 GB/s | 2.10 | 0.99 | 1.48 | **3.31** | **3.35** |
| 16, write 1 MiB | A | 4.3 GB/s | 1.01 | 1.01 | 1.12 | **1.92** | **1.91** |
| | B | 1.5 GB/s | 1.02 | 1.01 | 1.16 | **2.65** | **2.60** |
| 16, connect | A | 2290 /s | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 |
| | B | 1140 /s | 1.02 | 1.00 | 1.01 | 1.02 | 1.02 |

- Asio's ring does what epoll did: it waits until a socket is ready, then calls `recv` or `send`. It needs as many
  system calls, about 3 for each small request.
- The ring needs 1.1. This saves about 10% of the time on A and 15 to 25% on B, not more: about 80% of the time is spent
  in the kernel, on TCP, TLS and the firewall, and that work stays.
- With epoll one thread encrypts everything, and it is busy all the time. For 16 readers, it makes no difference who the
  other threads belong to. The processor time for each request is the same on B, and up to 17% more on A. With 128
  readers the threads of the kernel do better, as the control has only 16. There was no control for receiving, so the
  gain of large writes is probably of the same kind, but that is not shown.
- Over a Unix socket, one client that waits for each answer is slower on B: 0.83 to 0.87 of epoll.

## Behaviour under load

A small request, 200 times a second, beside other clients:

| Beside | | epoll, median / p99 | threads send | ring, offload |
| --- | --- | --- | --- | --- |
| 16 readers of 1 MiB, 4 requests each | A | 2.8 / 4.4 ms | 0.05 / 0.32 ms | 0.04 / 0.09 ms |
| | B | 131 / 258 ms | 0.10 / 0.57 ms | 0.10 / 0.68 ms |
| 8 writers of 1 MiB, 4 requests each | A | 0.20 / 0.32 ms | 0.20 / 0.31 ms | 0.03 / 0.06 ms |
| | B | 0.52 / 0.76 ms | 0.52 / 0.75 ms | 0.27 / 2.5 ms |
| 8 clients that connect all the time | A | 0.55 / 0.68 ms | 0.55 / 0.70 ms | 0.37 / 0.66 ms |
| | B | 1.3 / 1.8 ms | 1.3 / 1.8 ms | 0.71 / 0.93 ms |

This is the clearest difference: the loop is no longer held up by large answers. Again threads with epoll do the same
for readers. The ring without offload makes the delay beside writers 4 to 5 times as long, as it receives whole messages
at once in the loop. All versions served 900 clients, with 54 to 56 MiB of memory.

## Over the network of 1 Gb/s

Many clients in one program on the other computer, 5 rounds:

| | A serves: epoll | ring, offload | B serves: epoll | ring, offload |
| --- | --- | --- | --- | --- |
| 1, attributes | 266 µs | 266 µs | 266 µs | 283 µs |
| 64, attributes | 309000 /s | 0.97 | 147000 /s | 1.18 |
| 512, attributes | 270000 /s | 1.18 | 145000 /s | 1.18 |
| 16, read or write 1 MiB | 117 MB/s | 1.00 | 117 MB/s | 1.00 |
| 16, create files | 68100 /s | 0.92 | 49500 /s | 0.92 |

The network is full with 10% of a processor on A, and 25% on B. With epoll the delay of a small request beside
readers was no different either: then it waits for the network. Creating files needed 14 to 22% less processor time with
the ring, but was a little slower.

Mounted with the client that does not wait (see [the comparison with
NFS](nfs-comparison.md#a-client-that-does-not-wait)), and NFS with mutual TLS beside it. Medians of 5 rounds:

| | A serves: NFS | epoll | ring, offload | B serves: NFS | epoll | ring, offload |
| --- | --- | --- | --- | --- | --- | --- |
| Write / read a large file, MB/s | 112 / 115 | 115 / 116 | 115 / 116 | 110 / 115 | 115 / 116 | 115 / 116 |
| Read 4 KiB somewhere | 0.42 ms | 0.32 ms | 0.33 ms | 0.40 ms | 0.26 ms | 0.25 ms |
| Create a file | 3.2 ms | 2.1 ms | 1.9 ms | 3.4 ms | 1.6 ms | 1.6 ms |
| Open and read one | 1.4 ms | 0.42 ms | 0.40 ms | 0.78 ms | 0.44 ms | 0.53 ms |
| Unpack an archive, per file | 5.0 ms | 2.4 ms | 2.2 ms | 5.2 ms | 2.0 ms | 2.1 ms |

The tests of small files were repeated for 10 rounds with the two versions changing places:

- With A as the server, creating and unpacking are about 10% faster with the ring, in all 15 rounds.
- With B as the server, opening and reading was slower in 12 of 15 rounds. The results vary much, so the size of this is
  uncertain: 0.7 to 0.8 of the speed.
- Listing files seemed to take twice as long on B at first. That was not so when repeated.

## What it would take to use it

- Asio has no public way to its ring, so the experiment uses internal parts of Asio 1.38, and replaces functions of
  liburing with the linker. This can break with each version of Asio.
- Rings count as locked memory, 8 MiB for each user by default, which is given back late. The ring that Asio asks for
  is too large to start daemons in a row, so it was made smaller.
- The systemd units need no change: `@system-service` allows io_uring. Some systems turn it off
  (`kernel.io_uring_disabled`), so epoll would have to stay as well.
- "Tuned" does not work if other threads wake the loop, and was not worth it.
- The kernel closes sockets of kernel TLS later than before, so `SIGPIPE` has to be ignored in the whole process.

All unit tests pass with the ring, but one that expects `accept` to be called only when the loop runs. For "tuned",
three fail and those of slow disks were left out; the cause was not proven to be the tests.

## What came of it

libapsio can now send large answers on threads that apsiod gives it: the setting `send-threads`, off by default. Measured
like the table at the top, with 4 threads, relative to none:

| | A | B |
| --- | --- | --- |
| 16, read 1 MiB | 2.28 | 3.04 |
| 128, read 1 MiB | 2.88 | 3.45 |
| 64, attributes or 4 KiB | 1.00 to 1.02 | 0.98 to 1.01 |
| 16, write 1 MiB | 0.99 | 1.00 |
| A small request beside 64 readers of 1 MiB, median | 5.0 to 0.10 ms | 19 to 0.17 ms |

That is as much as the ring with offload got. Compared with the control, the gain with 128 readers is larger, as answers
that do not fit into the 32 pipes are sent by the threads as well. Over a Unix socket, where nothing is encrypted, the
threads only cost: 0.93 of the speed, and 40 to 60% more processor time. On the 1 Gb/s network the speed is the same,
and the server takes up to 11% of one processor more.

What to do next, and what not, is in
[a proposal of libapsio](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/ten-thousand-clients.md).

## Conclusion

Not worth it now. For networks above 1 Gb/s, or slow processors with TLS, sending large answers from the threads that
libapsio has already gives most of the gain, with a small change. It needs care when a client leaves: the control was
stopped by `SIGPIPE` then. This was built since. The ring would be worth another look if Asio supports it better, or
for hundreds of clients.

Not measured: networks faster than 1 Gb/s, files that are not in memory, and running for a long time.
