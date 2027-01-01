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
- **It sends writes of the same place one after the other.** Servers may do writes at the same time, in any order, and
  the older content could win.
- **It guesses**: when looking up files was followed by opening them, it opens the next ones during the lookup.

- **It gives files back.** The kernel remembers as many files as there is memory for, but apsiod allows a connection only
  65,536 fids. Beyond 49,152, the client gives back those that were not used for longest. When such a file is used
  again, it is looked for by its name first, and has to have the same inode number. That takes a round trip for each
  directory above it that was given back too. If others have moved the file meanwhile, a program that still holds it
  without having it open, such as a shell in that directory, gets `ESTALE`. Files that are open are never given back.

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
| `--records-per-key=N` | After how many TLS records both sides change their keys, 4194304 by default. For tests |
| `--max-fids=N` | Files that the server has to know at a time, 49152 by default |
| `--window=N` | Blocks to read ahead, 0 for none |
| `--no-batch`, `--no-prefetch`, `--no-write-behind`, `--no-known-names`, `--no-open-ahead` | Do without one of the ideas, to measure it |

Tests, with an apsiod of the same machine:

```shell
make test-client
make test-client CLIENT_SANITIZE=thread CLIENT_TESTS=ConnectionTest
OPTIONS=--no-news make test-client
```

A report of a sanitizer fails the tests. CI runs all of them on each push, also with AddressSanitizer and ThreadSanitizer,
without news, without writing behind, with very few fids, and as with other servers.

## Rules between client and server

The client asks the server for `9P2000.L+ordered`, see libapsio's
[ordered requests](https://github.com/abbyssoul/libapsio/blob/master/docs/ordered-requests.md), and says with `-v` what it
got. With that promise it sends requests together, and `fsync` and changes of attributes right behind the writes.

Without it, 9P allows the server any order. Then the client sends the requests of an operation one by one, and waits for
writes first. That is correct with any 9P2000.L server, and slower: with a round trip of 10 ms, 64 ms instead of 27 to
create a file. Only libapsio was tried, in a version without the promise as well.

It also asks for `+creations`, for a [lost connection](#a-lost-connection).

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

## Locks

Locks of `fcntl` and of `flock` count for all clients of the server, but not for programs on the server itself.

- **The server never waits**, so the client asks again for a program that waits: after 5 ms, then less often, up to every
  250 ms. Who has waited longest is not always the next. Nothing notices programs that wait for each other for ever.
- **What the last owner has written is seen** by the next one: writes arrive at the server before a lock is released, and
  the kernel reads the file again after it was locked, and asks for its size each time. This also counts for programs that
  append to a file which stays open, whether others have made it longer or shorter meanwhile.
- **A second process** of the client learns when a locked file got shorter, as only an answer to a question makes the
  kernel believe that. It asks for the name `.mount.9pfuse-measured` in the root of the mount, which nobody else finds. If
  it is killed, the log has a line about it, and programs that append to a file which others shorten can write behind its
  end, until it is mounted again. The same can happen while another program of this mount writes to the file without a
  lock, or while the server takes longer than 2 seconds to make or remove a file in the root of the mount.
- **Both kinds are independent of each other**, as on a local disk: a program can take both. The kernel's 9P client makes
  one kind of them. So a `flock` there conflicts with either kind here.
- A mount can have 256 locks at a time. That is a limit of the server, and more give `ENOLCK`.

## Long connections

After 4 million TLS records of both sides together, 64 GiB at most, the client takes new keys, and has the server do the
same. TLS 1.3 wants that long before a key has encrypted 389 GB. It takes microseconds, and programs do not notice.

## A lost connection

When the server restarts or the network fails, the client connects again, first after 0.1 seconds, then less and less
often, up to every 10 seconds. Programs wait meanwhile, and then go on. The log of the system has a line for each.

- **Files are found again** by their names, and must be the same ones, by the number of their inode. If someone else has
  removed, renamed or replaced a file meanwhile, programs that have it open get `ESTALE`. A rename by this client that
  the server has done, but could not confirm any more, is no such case: the file is found by its new name.
- **What was not answered is sent again**, in the same order. Writes and changes of attributes can be done twice without
  harm. Before the client repeats a removal or a rename, it looks whether that was done already, so nothing that
  somebody has created under the name since is removed.
- **Nothing is made twice.** If `mkdir`, `symlink`, or creating a file fails with `EEXIST` when it is repeated, the client
  asks the server whether its first request has made it, see
  [libapsio](https://github.com/abbyssoul/libapsio/blob/master/docs/lost-answers.md). Only then the program is told that
  it has. So of several programs that make the same lock file, still only one succeeds.
- **Nothing happens late.** Before the client repeats anything, the server has ended the old connection, and has finished
  what it had begun for that. Otherwise an old removal or write could come after newer ones.
- **`fsync` tells of data in danger.** A server whose computer has crashed may have lost what it had confirmed, but had
  not on its disk. So after a new connection, `fsync` fails once with `EIO` for a file that was written in the last
  60 seconds before, and not synced. It does so after a mere failure of the network too, as the client can not tell
  the two apart. Programs that never call `fsync` do not learn of it.
- **After 300 seconds**, or `reconnect=S`, programs get `EIO`. The client goes on trying, and all is well again when the
  server is back. With `reconnect=0` the mount ends when the connection is lost.
- **Programs that wait can be ended**, by `Ctrl+C` too. A signal that a program handles itself has to wait. Linux makes
  one exception: while any program looks up a new name in a directory, others that create or remove something in the same
  directory can not be ended before that one. Desktops look for a trash in the top directory of a mount.
- **Locks are kept.** The server gives them to nobody else for 30 seconds after it has noticed that the connection ended,
  and then back to this client, see [libapsio](https://github.com/abbyssoul/libapsio/blob/master/docs/kept-locks.md).
  They also outlive a restart of the server, if the client was connected until less than 25 seconds before it is back and
  nobody was faster.
- **A lost lock is noticed.** If somebody else can have had it meanwhile, the file is closed for the program that had it:
  everything it does with it gives `ESTALE`, also writes that were on their way. It has to open the file again. The log
  has a line about it.

Known limits: if this client never comes back, others wait for its locks until those 30 seconds are over. After a failure
of the network, the server first needs up to about two minutes to notice. A lock can count as lost although nobody had it,
such as when the client was away for longer. Other servers, and libapsio before December 2026, do not keep locks: with
them, nobody notices if somebody else takes a lock and also releases it before this client is there again.

The server does not know what a client has made if it was restarted, or if the client is back more than 30 seconds after
the server has noticed that it had gone. Then `mkdir`, `symlink`, and creating a file that must not exist yet can still
report `EEXIST` although it was this client that made it. So can other servers, and libapsio before the end of December 2026.

With those servers, a write that had begun when the connection broke can also still reach the file after a newer one that
was sent by the new connection.

## What is missing

Extended attributes, and any review of its security.
