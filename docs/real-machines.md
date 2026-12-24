# Plan: measuring on real machines

**Status:** both wired runs were done on 23 December 2026, one more with a changed client on 24 December, and the server
was put back as it was. The run over Wi-Fi was not done. The figures are in the [comparison with
NFS](nfs-comparison.md#two-real-computers). The rest of that page is from one virtual machine with files in memory. This
plan is about what that left open: two computers, a real network, a real disk.

| Question | Answer |
| --- | --- |
| 1. As fast as NFS with mTLS, on a real disk? | Faster for creating (25 to 30% less time) and unpacking (45% less) many small files. One large file is written 5% slower |
| 2. Does the lead with small files remain? | Yes: listing takes 80% less time, opening and searching about half |
| 3. Processor time? | Server: little with all of them. Client: from 40% less to 60% more than NFS with mTLS, depending on the work |
| 4. And SFTP? | For one large file, about as fast as all others, as the network is the limit |

The answers are from the [last run](nfs-comparison.md#the-changed-client-beside-nfs). In the first, NFS was faster for
one program that reads small blocks, for a [reason](nfs-comparison.md#where-the-time-of-a-small-read-went) that is
fixed.

## Questions

1. Is a mount with `fuse9p --sync-on-close` as fast as NFS with mTLS when both have to put files on a real disk?
2. Does the lead in opening, listing and searching small files remain, with nothing in the server's memory either?
3. What does each cost in processor time, on both sides? The virtual machine could not tell the two apart.
4. How do both compare with SFTP, which needs no setup at all?

Any answer is a result. "Faster than NFS" may be claimed for what question 1 and 2 confirm, and for nothing else.

## Setup

| | Server | Client |
| --- | --- | --- |
| Network | wired, 1 Gb/s | wired, 1 Gb/s. Wi-Fi as a second run |
| Files | one directory on the normal disk, for both servers | nothing |
| 9P | apsiod on port 5640, as an account for this purpose | `fuse9p`, `mount.9ps` |
| NFS | kernel, 4.2 only, port 2049 | kernel |
| NFS with mTLS | `test/speed/handshakes.py` | `test/speed/handshakes.py` |

- **The same directory** is served by both, one after the other, never while the other is measured.
- **Nothing is installed on the server.** NFS is the one of its kernel, with `exports.py` and `handshakes.py` in place of
  `nfs-utils` and `ktls-utils`. They only answer the kernel at the start of a connection: the data does not pass them.
- **The same certificates**, made for this and valid for a few days. Their private authority stays on the client.
- **NFS keeps its defaults**, `sync` above all. With `async` it would answer before data is on the disk.
- **The server's network is not slowed down** to simulate distance, as other services use it. Wi-Fi is the slow network.

### Safety

- NFS without Kerberos believes the client about who the user is. So the export is only this one directory, for the
  address of the client, with `root_squash`.
- `server-up` refuses if NFS is served there already. It adds its own table to the firewall, which lets only the client
  in, so nothing else has to be changed for that.
- NFS 3 is off, and with it `rpcbind` and its ports.
- No reboot, no kernel update, and no upgrade of other packages. Stop if installing something would need one.
- Dropping the server's caches slows its other services for a moment. Do it only on a server where that is fine.
- All runs together write about 100 GB to the server's disk. That is little for an SSD, unless it is nearly worn: step 2
  checks that.

## Steps

### 1. Before: no access needed

1. Push libapsio and move the pin of `ci/export-deps.sh`. Otherwise the server does not know `9P2000.L+ordered`, and the
   client falls back to one request at a time.
2. Done: `test/speed/real.sh`. `server-up` and `server-down` run on the server, and the second undoes all that the first
   did, and compares the ports, mounts, firewall and modules with before. `measure` runs on the client.
3. Done: `test/speed/rehearse.sh` tries all of it in the virtual machine, with two network namespaces as the two
   computers. Not covered there: `ssh` as `ON_SERVER`, `iperf3`, and a real SFTP server.

### 2. Look, change nothing

| Question | Why |
| --- | --- |
| Versions of the system, the kernel and glibc | NFS with TLS needs Linux 6.4 on the server and 6.5 on the client. Can the binary of the client's system run there, or does it have to be built there? |
| File system and disk, free space, wear | `lsblk`, `findmnt`, SMART |
| Free memory, load, and what else runs | Large files have to be larger than what the server can keep |
| Speed and errors of the network card | `ethtool`: a card at 100 Mb/s would make everything look the same |
| Is port 2049 or 5640 in use? NFS there already? | Do not replace something that is used |

Stop here and agree on the rest with the owner of the machine.

### 3. Baselines, without any file server

- The network alone with `iperf3`, and the round trip with `ping`.
- The disk alone, on the server: `speed.py` with a bind mount, so the same tests without a network.
- SFTP for one large file, each way.

With nothing in memory, no file server can beat the lower one of network and disk. If one does, the measurement is wrong.

### 4. Measure

| Run | Systems | Rounds |
| --- | --- | --- |
| Wired, server's memory empty | `nfs`, `nfs-mtls`, `fuse-sync`, `fuse`, `9p` | 5 |
| Wired, server's memory warm | `nfs-mtls`, `fuse-sync` | 5 |
| Wi-Fi, warm | `nfs-mtls`, `fuse-sync` | 5 |

- The order of the systems rotates with each round, so that a backup in the background does not hit always the same one.
- `--size 1024 --files 500`: large files of 1 GiB, and 500 small ones. Ubuntu has only about 800 headers for `unpack`.
- For each test: time, and busy processor time of client and server.
- Medians and the range. A difference smaller than the range is reported as none.
- With 1 Gb/s, the large files take at least 40 s for each system in a round. The first run has 25 of these, so it
  takes from half an hour to an hour.

### 5. After

1. `server-down`, unmount, and delete the certificates and the test files. Check that ports, services and mounts are as
   they were found in step 2.
2. Add the results to [nfs-comparison.md](nfs-comparison.md), beside those of the virtual machine, also where they are
   worse.
3. If NFS is to stay, install it anew as a normal service, in the way that the machine is managed. What was set up for a
   measurement is not a permanent service: certificates that end in days, and an export for one address.

Two servers were measured as well, on 24 December, each once as the server and once as the client. See
[Between two servers](nfs-comparison.md#between-two-servers).

## The run about news of changes

**Status:** done on 24 December 2026, between two servers, each once as the server and once as the client. The questions
and expectations were written before. The figures are in the [comparison](nfs-comparison.md#between-two-servers-again).

| System | Server | Client |
| --- | --- | --- |
| `nfs-mtls` | Linux | Linux |
| `fuse-other` | libkasofs a90ef89, libapsio 11ff3c0: before both changes | `fuse9p`, gets no news from this server |
| `fuse-no-news` | libkasofs 0fa9339, libapsio d2f779d: faster code | `fuse9p --no-news` |
| `fuse-sync` | the same | `fuse9p`, with news |

All three put files on the disk when they are closed. The server's memory is warm.

1. **Is repeated work faster than with NFS here too?** The `again` tests, 35 seconds after the first time, 4 rounds. In
   the virtual machine, `git status` took 8% of the time of NFS with a round trip of 0.7 ms.
   *Yes: 4 to 5% for `git status`. Only names that do not exist were faster with NFS, in one direction.*
2. **Does work for the first time stay as fast with news?** All other tests, 5 rounds, `fuse-sync` against `fuse-no-news`.
   The limit is 5%. Expected are 1 to 3% for small files.
   *Mostly. Creating files was 6% slower in all rounds of one direction. In the other, results vary too much to tell.*
3. **Does the faster code of the server show?** `fuse-no-news` against `fuse-other`. Expected is no difference in time, as
   the network takes most of it. If there is one, it is in the processor time of the server.
   *No difference in most tests. Reading small files was 10 to 22% faster in some.*

## For the next time

- Measure with more than one version of the kernel on the client. An error of the client showed only with Linux 7.3.
- `ON_SERVER` does not need a login from one server to the other. It sends three kinds of commands: a relay that lets
  only those pass is enough.
- To see what apsiod costs the server, 1 Gb/s is too little. It is lost in what else runs there.
- Close other programs on the client, and look at its load before and between the runs. Only that of the server is
  checked now, which made the client's processor time useless in the first run.
- A desktop looks at each new mount, and keeps it busy for a moment. In the first try, the kernel's 9P client failed,
  most likely for that reason. `speed.py` now tries to unmount for 5 seconds, which was needed twice in the full run.

## What could make it useless

- **The network is the limit.** Large files probably reach 110 MB/s with everything. Then only processor time differs.
- **The disk is the limit.** Creating files with a sync may take the same time everywhere, as all wait for the disk. The
  bind mount of step 3 shows it.
- **The server has little memory left.** Then "warm" is not warm. Smaller files help.
- **The client is the limit**, a laptop on battery for example. Connect it to power.
