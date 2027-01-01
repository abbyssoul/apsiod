# Working on apsiod

apsiod is the server daemon around libapsio: settings, accounts, signals, and the systemd service. The protocol, TLS and
files are the work of libapsio and libkasofs: fix those there.

Read [the C++ coding conventions](docs/coding_convention.md) before writing or reviewing C++ in this repository.
They are [libsolace](https://github.com/abbyssoul/libsolace)'s conventions with this project's specifics.
Apply them to all code and tests. Keep changes local and require C++23 or newer.

- Follow the [library design principles](docs/coding_convention.md#library-design-principles). Prefer fixed-size
  storage for known counts. The application owns threads, process lifetime and logging destinations.
- Never allocate implicitly. Resource-owning types are move-only and are created by `make*` factories that take a
  `MemoryManager&` and return `Result<T, Error>`. Containers have a fixed capacity and never grow.
- Return expected failures as `Result` (`Ok`, `makeError`), and absence as `Optional` (`none`). Exceptions are
  only for contract violations, raised through the `assert*` helpers.
- Return outputs by value. Use an output parameter only for caller-owned storage, as a writable view or `T& dest`,
  and never as a pointer. New constants are `PascalCase`.
- Use east const and default to `auto const` for initialised locals. Use `mv`/`fwd` rather than
  `std::move`/`std::forward`. Use libsolace views and containers rather than STL ones. Views are trivially
  copyable: pass them by value.
- Format with `.clang-format`: tabs, 120 columns, and the return type on its own line in top-level definitions.
- A setting that is not understood, or has no effect, stops the start. Never warn and go on: an administrator would
  think that files are protected. New settings need unit tests, a line in `man/apsiod.conf.5`, and if useful one in
  `docs/example.conf`.
- Log through `Log`, never to stderr directly: whoever serves clients must not wait for whoever reads the log. Keep
  its `discard_new`: with spdlog's default, `block`, a log that nobody read stopped the server for everybody. The queue and
  the output are in liblogq, which libtribe's example uses too: fix them there, and move the pin. `LogTest` checks them.
- The main thread is that of the server, and only calls `Server::run`. Signals and the memory guard have a thread of their
  own, `Daemon::control`. Whatever it wants of the server goes through `onServer`. All that was
  measured about giving memory back was with the server on the main thread. apsiod does not use Asio itself: only libmetriq
  does, inside.
- Metrics: a new number goes into `Metrics` (fixed size, one writer: the server's thread), `writeMetrics`, the table in
  `docs/setup.md` and `TelemetryTest`. Never use the name of a client or a file as a label: each value is a series of its
  own. Clients must never wait for the collector: only the thread of `Telemetry` talks to it. How it does that is in
  libmetriq, which libtribe's example uses too: fix it there, and move the pin.
- apsiod may close clients, but never end because there are too many: `MemoryGuard` looks at the memory of the computer, as
  the kernel takes several GiB for connections that neither `memory-mib` nor `MemoryMax` counts. Nothing that it calls may
  allocate. After changes to it, repeat the burst of 100,000 writers in `docs/load-test-monitoring.md`, with a watchdog.
- One daemon serves the files of one user, the one that runs it, and refuses root. The library accesses all files as
  the user of the process, so letting anyone else in would give them that user's rights.
- Several users have a gateway, which only passes connections on, and a daemon each. Whatever needs root is left to
  systemd: do not add code that runs as root. `test/vm/units.sh` tests the units, see CONTRIBUTING.md.
- Load tests follow the stages in [Services for a million
  clients](https://github.com/abbyssoul/libsolace/blob/master/docs/million-clients.md#how-to-test): write the limits down first, and
  offer load at a fixed pace beyond what is possible, which was never done here. Put their programs into `test/`, without
  host names: they were written anew for each round in `~/.cache`, and one set was deleted.
- Claims about speed need `test/speed/compare.sh` beside NFS, not a number of our own: "319 MB/s" looked good until
  NFS was measured. Doubt a result that is far off, for either side: NFS with TLS first got 40 MB/s, only because the
  virtual machine had not loaded the processor's cipher driver.
- Skip the tests of dependencies with `lib*/*:tools.build:skip_test=True`. With `*:` GTest is missing here too.
- Move the pins in `ci/export-deps.sh` when code needs something new of a sibling: a build with `DEPS_SOURCE=..` does not
  notice that the pinned one lacks it.
- Dependencies that are not released yet must be exported to the Conan cache first: `bash ci/export-deps.sh`
  (or `DEPS_SOURCE=.. bash ci/export-deps.sh` to use sibling checkouts). Export again after changing a sibling.
- `client/` holds the clients for Linux: `mount.9pfuse` (FUSE) and `mount.9ps` (for the kernel's 9P driver, from 9p-serial at
  the commit in `ci/fetch-mount-helper.sh`). They are GPL, the daemon is not: never link code of `client/` into it.
- What goes into packages is fixed: `packaging/conan.lock`, `packaging/requirements.txt`, the commits in `ci/export-deps.sh`, and
  actions by commit. A new library of somebody else makes the build fail until the lock file is updated, see
  `docs/releasing.md`. Never use an action by its tag: whoever owns it can move that.
- The units for users must not set `UMask=0077`: new files would get mode 600 whatever the client asked for. Nor
  `MemoryMax`: `MemoryGuard` does not look at it, so systemd would end the daemon for all clients.
- Packages are built in Ubuntu 22.04, so that they need no newer glibc, see `docs/releasing.md`. After changes to
  `packaging/`, `systemd/` or install rules, run `packaging/test-install.sh`, one at a time: systemd in several containers
  runs out of the user's inotify instances. An update must never restart a service: that ends the mounts of all clients.
- Locks of `mount.9pfuse`: a program that had a lock must never write after somebody else could get it. So the server is
  told to forget the file when a lock was not taken again, and writes are answered before a lock is released. The kernel
  names no process when it releases a lock, but to the server that is a part of the owner.
- The kernel can miss a new size of a file: it ignores the answer to `stat` for itself if `notify_inval_inode` comes in
  between, and then reads nothing. So it gets the size before a lock is granted, and remembers no attributes of files that
  were locked. SQLite failed in one of 40 runs. `test_growing_while_others_lock` finds it within a second.
- When `mount.9pfuse` connects again, requests that wait can still clunk fids that count as free. So whatever is sent before
  them needs `unusedFid`, not `newFid`: a directory lost its fid that way, and programs in it got `ESTALE`.
- When a repeated `mkdir`, `symlink` or creation gives `EEXIST`, only a clear yes of the server means that this client has
  made it, see `askWhoMade`. Never conclude it from the owner, times or names: programs use such files as locks. The
  server counts these requests, so whatever is sent of that kind has to go through `prepare`.
- A fid that belongs to no node yet is not found again on a new connection. So an operation that needs one has to be a
  single batch, which is repeated as a whole. `test_making_while_connections_end` finds such faults, but only with a dozen
  runs of it side by side.
- Only an answer to the kernel's own question makes a file shorter for it. `notify_inval_inode` does not, so programs
  appended behind the end. `correctSize` has a second process ask before a lock is granted. Never use the mount in the
  client's own process: killed while it waits there, it can not end, and the mount hangs.
- The server keeps locks after a connection ends, so forget one when its release is sent, not when it is answered, and
  release all before a file is closed. Claim to have had a lock "recently" only from when a request was sent that has an
  answer: a wrong claim after a restart of the server damages files.
- `mount.9pfuse` must never send writes that overlap at the same time: the server's threads do them in any order, and older
  content won. libfuse leaves `O_TRUNC` to the client. After changes to how it connects again, run its tests with
  AddressSanitizer and ThreadSanitizer too: answers arrive for files and programs that are gone.
- Follow [CONTRIBUTING.md](CONTRIBUTING.md) for tests and checks: register new test files in `test/CMakeLists.txt`
  and run `make test`, `make test-integration` and `make codecheck`.
