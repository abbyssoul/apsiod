# Roadmap

Done: configuration, TLS and Unix endpoints, shares, reload of certificates, a gateway for several users,
systemd services, manual pages, a [comparison with NFS](nfs-comparison.md).

Next, most important first:

1. **Fewer round trips.** The goal is a server that is safer and faster than NFS. It is
   [not faster](nfs-comparison.md) with the kernel's 9P client, which asks more, and one thing at a time. An
   [experimental client](../experiments/fuse/README.md) that does not wait is as fast as NFS or faster in most tests on a
   1 Gb/s network. Next are [real computers](real-machines.md), and news about changes on the server, see the
   [proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/fewer-round-trips.md).
2. **A gateway that steps aside.** It copies all data between the network and the daemon of a user. In a virtual
   machine, that made reads about 20% slower, and small requests take 1.5 times as long. With TLS in the kernel, it
   could pass on the connection itself after the handshake.
3. **Reconnecting.** Clients lose their mount when the server restarts. A client of our own could connect again.
4. **Read-only shares** as a setting. For now, systemd's `ReadOnlyPaths=` does it.
5. **More ways to authenticate:** accounts with passwords (PAM) and Plan 9's dp9ik, as in
   [libapsio's proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/remote-authentication.md).
6. **Limits for each user at the gateway.** The daemon of a user has a limit, but connections beyond it, or that fail
   to authenticate, still take a place of the gateway's for a short time.
7. **Locks between users.** Each daemon knows only the locks of its own user.
8. **Daemons that stop when idle.** One is started when its user connects, and then stays.
9. **Packages** for distributions.
