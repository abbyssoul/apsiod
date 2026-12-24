# Trial: a 9P client that does not wait

`fuse9p` mounts files of an apsiod with FUSE, as a normal user. It is an experiment to find out whether 9P can be as
fast as NFS. **Do not use it for files that matter**, see what is missing below. The reasons are in libapsio's
[proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/fewer-round-trips.md), and the results in the
[comparison with NFS](../../docs/nfs-comparison.md#a-client-that-does-not-wait).

It speaks 9P2000.L over TLS. It is fast only with a server that promises to keep requests in order, see below.

## What it does differently from the kernel's client

- **Requests that belong together are sent together**: walk, open, attributes and the content of a small file take one
  round trip. This works as the client chooses the numbers of its fids. If the walk fails, the others get errors.
- **It does not wait** for `Tclunk`, or for writes until the file is closed. `close` reports the errors of writes.
- **It reads ahead**, 8 blocks of 512 KiB.
- **It lists directories with attributes**, as one batch of requests for all files.
- **It remembers** names and attributes for 3 seconds. Opening a file asks the server again, and drops the remembered
  content if the file has changed. This is the "close to open" of NFS.
- **It watches for an answer** before it sleeps, for up to 1 ms, when only one or two operations wait and the server is
  usually quicker than that. Waking a processor from its sleep takes 0.1 ms and more on a laptop. Asleep, the client
  needed another thread to be woken for each answer.
- **It guesses**: when looking up files was followed by opening them, it opens the next ones during the lookup.

## Build and run

It needs libfuse 3, OpenSSL, and `9p-serial` beside this repository, for its TLS code.

```shell
make BUILD=/tmp
/tmp/fuse9p --cert=me.crt --key=me.key --ca=servers.crt server:/home/me ~/mnt
fusermount3 -u ~/mnt
```

| Option | Meaning |
| --- | --- |
| `--sync-on-close` | Have the server put a file on its disk when it is closed, as NFS does |
| `--no-ordered` | Do not ask the server to keep requests in order, and send one at a time |
| `--timeout=S` | How long to remember names and attributes |
| `--spin=US` | Microseconds to watch for an answer before sleeping, 1000 by default, 0 for never |
| `--window=N` | Blocks to read ahead, 0 for none |
| `--no-batch`, `--no-prefetch`, `--no-write-behind`, `--no-known-names`, `--no-open-ahead` | Do without one of the ideas, to measure it |

Tests, with an apsiod of the same machine:

```shell
APSIOD=../../build/Release/bin/apsiod FUSE9P=/tmp/fuse9p python3 test_fuse9p.py
```

## Rules between client and server

The client asks the server for `9P2000.L+ordered`, see libapsio's
[ordered requests](https://github.com/abbyssoul/libapsio/blob/master/docs/ordered-requests.md), and says on start what it
got. With that promise it sends requests together, and `fsync` and changes of attributes right behind the writes.

Without it, 9P allows the server any order. Then the client sends the requests of an operation one by one, and waits for
writes first. That is correct with any 9P2000.L server, and slower: with a round trip of 10 ms, 64 ms instead of 27 to
create a file. Only libapsio was tried, in a version without the promise as well.

## What is missing

Connecting again after a lost connection, locks, symbolic links, extended attributes, and any review of its security.
