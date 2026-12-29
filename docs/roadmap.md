# Roadmap

Done: configuration, TLS and Unix endpoints, shares, reload of certificates, a gateway for several users that hands
connections over, reads without copies, TLS in the kernel, systemd services, manual pages, a
[comparison with NFS](nfs-comparison.md).

Next, most important first:

1. **Fewer round trips.** The goal is a server that is safer and faster than NFS. It is
   [not faster](nfs-comparison.md) with the kernel's 9P client, which asks more, and one thing at a time. An
   [client of its own](../client/README.md) that does not wait is as fast as NFS or faster in most tests on
   a 1 Gb/s network, also between [two real computers](nfs-comparison.md#two-real-computers). Next is news about
   changes on the server, see the
   [proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/change-notifications.md).
2. **Locks that wait for their owner.** The server releases the locks of a client when its connection ends. The client of
   our own takes them again, but others can be faster. The server could keep them for a moment, and give them to the same
   client only: 9P has a flag for that, "reclaim".
3. **Read-only shares** as a setting. For now, systemd's `ReadOnlyPaths=` does it.
4. **More ways to authenticate:** accounts with passwords (PAM) and Plan 9's dp9ik, as in
   [libapsio's proposal](https://github.com/abbyssoul/libapsio/blob/master/docs/proposals/remote-authentication.md).
5. **Limits for each user at the gateway.** The daemon of a user has a limit, but connections beyond it, or that fail
   to authenticate, still take a place of the gateway's for a short time.
6. **Locks between users.** Each daemon knows only the locks of its own user.
7. **Daemons that stop when idle.** One is started when its user connects, and then stays.
8. **Packages** for distributions.
