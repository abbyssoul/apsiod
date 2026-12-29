# A 9P client that does not wait

`mount.9pfuse` mounts files of an apsiod with FUSE, as a normal user. It began as an experiment to find out whether 9P can
be as fast as NFS. The reasons are in libapsio's
[proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/fewer-round-trips.md), and the results in the
[comparison with NFS](../docs/nfs-comparison.md#a-client-that-does-not-wait), which calls it `fuse9p`.

[How to install it](../docs/install.md), and [its manual page](mount.9pfuse.8). See [what is missing](#what-is-missing)
before you rely on it.

It speaks 9P2000.L over TLS. It is fast only with a server that promises to keep requests in order, see below.

## What it does differently from the kernel's client

- **Requests that belong together are sent together**: walk, open, attributes and the content of a small file take one
  round trip. This works as the client chooses the numbers of its fids. If the walk fails, the others get errors.
- **It does not wait** for `Tclunk`, or for writes until the file is closed. `close` reports the errors of writes.
- **It reads ahead**, 8 blocks of 512 KiB.
- **It lists directories with attributes**, as one batch of requests for all files.
- **It remembers** names, listings, attributes, and which names do not exist, for up to a minute: the server
  [tells it](#news-about-changes) what others change. For files that the server can not watch, 3 seconds. Opening a file
  always asks the server, and drops the remembered content if the file has changed. This is the "close to open" of NFS.
- **It watches for an answer** before it sleeps, for up to 1 ms, when only one or two operations wait and the server is
  usually quicker than that. Waking a processor from its sleep takes 0.1 ms and more on a laptop. Asleep, the client
  needed another thread to be woken for each answer.
- **It guesses**: when looking up files was followed by opening them, it opens the next ones during the lookup.

## Build and run

It needs libfuse 3.17 or newer, and the sources of [9p-serial](https://github.com/abbyssoul/9p-serial) for its TLS code.
That is under the GPL-2.0-or-later. With OpenSSL, the program as a whole is under the GPL-3.0-or-later. `mount.9ps` is
built with it.

```shell
bash ci/fetch-mount-helper.sh
./configure
make client
build/Release/bin/mount.9pfuse server:/home/me ~/mnt -o cert=me.crt,key=me.key,ca=servers.crt
fusermount3 -u ~/mnt
```

All options are in the manual page. These matter for speed, and can be given with `-o` too:

| Option | Meaning |
| --- | --- |
| `--sync-on-close` | Have the server put a file on its disk when it is closed, as NFS does |
| `--no-ordered` | Do not ask the server to keep requests in order, and send one at a time |
| `--remember=S` | How long to remember what the server watches, 60 seconds by default |
| `--silence=S` | Seconds without a sign of the server after which nothing of that is used, 10 by default |
| `--kernel-time=S` | How long the kernel may use an answer without asking this program, 1 second by default |
| `--no-news` | Do not ask for news about changes. Then `--timeout` is for all files |
| `--timeout=S` | How long to remember files that are not watched, 3 seconds by default |
| `--spin=US` | Microseconds to watch for an answer before sleeping, 1000 by default, 0 for never |
| `--window=N` | Blocks to read ahead, 0 for none |
| `--no-batch`, `--no-prefetch`, `--no-write-behind`, `--no-known-names`, `--no-open-ahead` | Do without one of the ideas, to measure it |

Tests, with an apsiod of the same machine:

```shell
make test-client
```

## Rules between client and server

The client asks the server for `9P2000.L+ordered`, see libapsio's
[ordered requests](https://github.com/abbyssoul/libapsio/blob/master/docs/ordered-requests.md), and says with `-v` what it
got. With that promise it sends requests together, and `fsync` and changes of attributes right behind the writes.

Without it, 9P allows the server any order. Then the client sends the requests of an operation one by one, and waits for
writes first. That is correct with any 9P2000.L server, and slower: with a round trip of 10 ms, 64 ms instead of 27 to
create a file. Only libapsio was tried, in a version without the promise as well.

## News about changes

It asks for `9P2000.L+ordered+changes`, see libapsio's
[news about changes](https://github.com/abbyssoul/libapsio/blob/master/docs/change-news.md). A request for news always
waits at the server, which answers when others have changed a file that the client knows.

- **This program remembers, not the kernel.** The kernel may use an answer for `--kernel-time` only. So a change by
  others can be seen that much later, except by opening the file. Telling the kernel to forget would be quicker, but
  such a call can wait for an operation that itself waits for this program, and then the mount hangs.
- **An answer that crosses with a change** is used, but not remembered, as it can be older. This counts for own changes
  too, which the server does not tell.
- **A silent server is not trusted.** While something is remembered, the client asks for a sign every 5 seconds. After
  10 seconds without one, it asks for everything again, so programs wait instead of seeing something old.

The tests have two mounts and a program on the server change the same files at random, and compare after each step.
`SEED` repeats a run, and `RANDOM_SECONDS` makes it longer.

## What is missing

Connecting again after a lost connection, locks, symbolic links, extended attributes, and any review of its security.
