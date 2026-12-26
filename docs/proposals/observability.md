# Proposal: logs, metrics, traces and profiles

**Status:** proposed on 26 December 2026. Logs and metrics, steps 1 to 4 of the [plan](#plan), are built: see
[Setup](../setup.md#metrics) for the metrics. Traces are not.

## In short

- **Logs:** spdlog in apsiod, in async mode, and it must be told to *drop* lines when nobody reads them. With its
  default it stops the server just as the code before did. The libraries do not use spdlog: they pass lines to the
  application.
- **Metrics and traces:** off by default, one setting turns them on. apsiod sends both to a collector on its own
  computer (OTLP), so it opens no port.
- **Profiles:** nothing to build. Pyroscope's eBPF profiler reads any process from outside, and apsiod's binary has what
  it needs.

## What was wrong with the log

This is how it was before step 2. Everything is written to stderr by the thread that serves all clients. If nobody reads the other end, that thread
waits, and everybody with it. In a test, stderr was a socket that nobody read, as when journald hangs:

> After 9 connections nobody was answered any more, not even a client that had been connected before. When the log was
> read again, the answer came at once.

systemd gives the log a larger buffer than this test did, so a real server lasts longer, but it ends the same way. The
[load test on a Raspberry Pi](../load-test-arm.md) saw it with a log file on a slow disk.

Also, each `<<` is a `write` of its own: one line about a client who attaches takes 13. All lines have the same priority in the
journal, so errors can not be told from the rest.

## Logs

One line like that of a client who attaches. "Stalled" means that nobody read the log for 4 s:

| | Typical | Longest, stalled | Lines lost, stalled |
| --- | --- | --- | --- |
| `std::clog`, as before | 15 µs | **4 s** | none |
| spdlog, not async | 2.4 µs | **4 s** | none |
| spdlog async, `block` (its default) | 1.3 µs | **4 s** | none |
| spdlog async, `overrun_oldest` | 1.7 µs | 6 µs | the oldest |
| spdlog async, `discard_new` | 1.7 µs | 8 µs | the newest |

20,000 lines were logged at once in the stalled test, with room for 8,192.

**Proposed:**

- `discard_new`, as the first lines of a flood say what began it. A line afterwards says how many are missing.
- **Who is let in or refused can be lost too** then. Someone who can make the log stall could hide in that. The
  alternative is that they stop the server for everybody. The number of lost lines is also a metric.
- Room for 1,024 lines, which takes 0.4 MiB.
- Only stderr. journald collects it and passes it on. apsiod does not send logs to Loki itself.
- Priorities for journald (`<3>` for errors, `<4>`, `<6>`) when stderr is the journal. Time and level as text otherwise.
- A setting `log-level: error|warning|info|debug`, by default `info`. `debug` includes every message, which before only
  a setting of the library can do.
- Stopping must not wait forever for a stalled log: spdlog waited until somebody read it. apsiod gives up after 2 s.
- spdlog reports its own errors on stderr, which can stall as well. Its error handler is replaced by one that does nothing.

**The libraries** write to `std::clog` and `std::cerr` themselves in about 30 places of libapsio, against our [design
principles](../coding_convention.md#library-design-principles). They get an interface that the application implements,
and are silent without one:

```cpp
namespace apsio {
enum class LogLevel : Solace::byte { Failure, Warning, Info, Debug };

struct LogSink {
	virtual ~LogSink();
	/// @param text One line, valid during the call. It can be called by any thread, and must not wait.
	virtual void write(LogLevel level, Solace::StringView text) noexcept = 0;
};
}
```

Lines are formatted into a buffer of fixed size on the stack, so that logging can not fail when memory runs out. So
other users of the libraries need neither spdlog nor fmt. The other applications of ours can use the same setup as
apsiod.

## Metrics

| | Kind |
| --- | --- |
| Requests by type and result | counter |
| Time of a request by type: in total, waiting for a file thread, on the disk | histogram |
| Bytes read and written | counter |
| Sessions, handshakes, refused clients by reason | gauge, counters |
| Memory in use and its limit; sessions that wait for a large buffer | gauges |
| Work that waits for file and send threads | gauges |
| Lost log lines | counter |

Never a label with a user's or file's name: each value would be a series of its own.

**As built**, there is more than in this table: how long a new event waits until the server's thread gets to it, asked once
a second, and the longest that each queue was since the last time.

**Cost**, measured in the server on the workstation with `getattr` over a Unix socket, 9 rounds of 1.5 s each, medians:

| | Processor time of a request | 1 client, typical | 16 clients with 8 requests each |
| --- | --- | --- | --- |
| Before | 1.78 µs | 7.8 µs | 563,000/s |
| Off | 1.77 µs | 7.6 µs | 567,000/s |
| On | 1.90 µs | 7.7 µs | 527,000/s |

So it costs nothing when it is off, and 0.1 µs for each request when it is on, twice what was estimated: there are
more looks at the clock than two. That is 7% in this worst case, as nothing is cheaper than these requests, and less
of anything that uses TLS, the network or a disk. With TLS and 1,000 clients on a real network it was
[4% of the highest rate](../load-test-monitoring.md#what-metrics-cost). Not measured on the Pi yet.

## Traces

9P requests carry no trace of their client, so each trace begins at the server: one span for the request, and spans in
it for the wait for a thread, the disk and sending.

All requests can not be recorded, there are too many. **Those that take longer than a limit are**, by default 100 ms,
as well as one in 10,000. The times are taken anyway for the metrics, so whether to keep a request is decided when it
ends. At most 100 a second, and what is over is counted. Type, size and result are recorded. Names of files and users
are not, as this traffic is not encrypted.

This would have shown the slow disk of the Pi at once: slow `create`, all of the time on the disk.

## How they leave the server

| | For | Against |
| --- | --- | --- |
| **Send metrics and traces by OTLP, own code** | One setting. No port. Works for a daemon for each user, which come and go. No new dependency | About 400 lines of ours. The collector has to accept metrics |
| The same with opentelemetry-cpp | Complete, maintained | Brings protobuf, abseil, curl and more into a daemon that faces the network. Traces it samples when a request begins, not when it was slow |
| Prometheus fetches metrics (prometheus-cpp) | What Prometheus does normally. `up` shows a dead server | A port for each daemon, that anybody on the network or computer can read. A web server in the process. Traces need OTLP all the same |

**Proposed: OTLP over HTTP with JSON, own code.** The format is a stable standard, and collectors such as Grafana Alloy
accept it. It is plain HTTP, so only addresses of the computer itself are allowed.

```
telemetry: http://127.0.0.1:4318
trace-slower-than-ms: 100
```

Without `telemetry` nothing is measured or sent. If the collector is gone, what it missed is dropped: a server never
waits for its monitoring.

The interval is `telemetry-interval`, by default 15 s. If the collector is slow, at most 5 s are spent on it each time, and
1 s when apsiod stops.

**A thread of its own** in apsiod does that, and nothing on the request path allocates: numbers are in a table of fixed
size, spans in a ring of fixed size.

**The sandbox:** `apsiod-user@.service` allows no network at all today. It would need `AF_INET`, limited by
`IPAddressDeny=any` and `IPAddressAllow=localhost`. That goes into a drop-in file for those who want telemetry, and not
into the unit.

**libapsio** gets an interface for this as well, which is told of each request when it has ended, with its times. It
knows nothing of OTLP.

## Profiles

Nothing to build, and nothing to turn on in apsiod. Pyroscope has no library for C++, but its eBPF profiler samples all
processes of a computer, user code and kernel. The release build has its symbols (18,000 functions) and the tables to
walk its stack, and `make install` keeps them. This works [with apsiod](../load-test-monitoring.md): names are readable and
stacks are complete, without `-fno-omit-frame-pointer`.

Packages of distributions are stripped, and then need their symbols apart. That is for when there are packages.

## Plan

Each step has tests, and a measurement of what it costs.

1. **Done: log interface** in libapsio, and nothing in it writes to stderr any more. It is the only one of our libraries that
   logs.
2. **Done: spdlog in apsiod**, with the test above as an integration test: nobody reads the log, and clients are still served.
3. **Done: request times** in libapsio, given to the application.
4. **Done: metrics** in apsiod, sent by OTLP. Tested with Alloy and Prometheus [under load](../load-test-monitoring.md).
   Both have to be told to accept them.
5. **Traces** of slow requests, by the same way.
6. **Done: a profile** [under load](../load-test-monitoring.md). Still to do: a guide for administrators and an example dashboard.
