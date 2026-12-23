# Plan: measuring on real machines

**Status:** a plan, December 2026. Nothing here has been run. The [comparison with NFS](nfs-comparison.md) is from one
virtual machine with files in memory. This is about what that leaves open: two computers, a real network, a real disk.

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
| NFS with mTLS | `ktls-utils` | `ktls-utils` |

- **The same directory** is served by both, one after the other, never while the other is measured.
- **The same certificates**, made for this and valid for a few days. Their private authority stays on the client.
- **NFS keeps its defaults**, `sync` above all. With `async` it would answer before data is on the disk.
- **The server's network is not slowed down** to simulate distance, as other services use it. Wi-Fi is the slow network.

### Safety

- NFS without Kerberos believes the client about who the user is. So the export is only this one directory, for the
  address of the client, with `root_squash`. Restrict port 2049 in the firewall as well.
- NFS 3 is off, and with it `rpcbind` and its ports.
- No reboot, no kernel update, and no upgrade of other packages. Stop if installing something would need one.
- Dropping the server's caches slows its other services for a moment. Do it only on a server where that is fine.
- All runs together write about 100 GB to the server's disk. That is little for an SSD, unless it is nearly worn: step 2
  checks that.

## Steps

### 1. Before: no access needed

1. Push libapsio and move the pin of `ci/export-deps.sh`. Otherwise the server does not know `9P2000.L+ordered`, and the
   client falls back to one request at a time.
2. Write `test/speed/real.sh` with three commands. `server-up` and `server-down` run on the server, and the second
   undoes all that the first did. `measure` runs on the client, and leaves out what is not installed. It also has to
   read the processor time of the server, which `speed.py` does not do yet.
3. Try all three in the virtual machine, with the two network namespaces as the two computers. Check that nothing is
   left after `server-down`.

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

## What could make it useless

- **The network is the limit.** Large files probably reach 110 MB/s with everything. Then only processor time differs.
- **The disk is the limit.** Creating files with a sync may take the same time everywhere, as all wait for the disk. The
  bind mount of step 3 shows it.
- **The server has little memory left.** Then "warm" is not warm. Smaller files help.
- **The client is the limit**, a laptop on battery for example. Connect it to power.
