# Security

apsiod is experimental. Nobody but its author has reviewed its security yet. Do not rely on it alone for files that matter
to others.

## Report a vulnerability

Please do not open a public issue. Use
[Report a vulnerability](https://github.com/abbyssoul/apsiod/security/advisories/new) on GitHub, which only the maintainer
can read. This is also the place for faults of [libapsio](https://github.com/abbyssoul/libapsio),
[libkasofs](https://github.com/abbyssoul/libkasofs) and [9p-serial](https://github.com/abbyssoul/9p-serial), as far as they
matter to apsiod or its clients.

Helpful are the version (`apsiod --version`, `mount.9pfuse --version`), the settings without keys, and how to repeat it.

## Supported versions

Only the newest release gets fixes. The programs contain OpenSSL and other libraries, listed in `THIRD-PARTY-LICENSES` of
each package, so a fix for one of those needs a new release too. The package manager of your system can not replace them.

## Is a file what was built here?

Each release has `SHA256SUMS`, and GitHub signs where and from which commit a file was built:

```shell
gh attestation verify apsiod_1.2.3-1_amd64.deb --repo abbyssoul/apsiod
```

## What counts

- Whoever has no certificate that is accepted must not read, change or list files, take the places of others for long, or
  end the server.
- A user must not get at files that their account on the server can not read or write, or leave the directory shared.
- A server must not run code on the computer of a client, or reach files there.

Known and by design: whoever runs as the account `apsiod` of a gateway can act as any of its users. See
[the setup guide](docs/setup.md).
