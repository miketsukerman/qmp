# Benchmarks

What the benchmarks in `bench/` measure, how to run them on the Raspberry Pi 5, and how to
read the output. Measured results are **not** in this repository: the QNX non-commercial
licence does not allow benchmark or performance results to be published without BlackBerry's
prior written approval. Every run writes
its numbers to `bench/results/<build id>/`, which git ignores, and the two plot scripts turn
them into tables and charts, so anyone with the board can produce the figures in a few
minutes.

## What is measured

| Question | Program | Runner | Output |
|----------|---------|--------|--------|
| Round-trip time against payload size, throughput, CPU time per call | `bench/latency.c` | `bench/run-latency.sh` | `latency.csv` |
| The same call through the C stubs and through the C++ wrappers | `bench/latency_cpp.cpp` | `bench/run-latency.sh` | `latency.csv` |
| Jitter of a 1 kHz caller under CPU load and under flood clients | `bench/latency.c` | `bench/run-latency.sh` | `latency.csv` |
| Priority inversion: one caller, one hog, with and without inheritance | `bench/prio_inversion.c` | `bench/run.sh` | `summary.txt`, `<run>.ns` |
| The flood scenario with raw kernel calls, without libqmp | `bench/raw_flood_inversion.c` | by hand | one line |

Both transports carry the same generated code from the same IDL
(`idl/examples/bench/echo/v1/echo.proto`, `idl/examples/demo/joint/v1/joint.proto`): `qnx`
is native message passing, `uds` is `AF_UNIX`/`SOCK_SEQPACKET` through io-sock on the same
board. UDS is the comparison a team would otherwise build first; it has no priority
inheritance (ADR-004).

## Setup common to every run

- All threads of a benchmark live in one process, and the process is pinned to **one CPU**
  (`on -C 3`). A call is then a synchronous hand-off client → server → client with nothing
  running in parallel, and load threads compete with the server for that CPU. Without the
  pinning a hog would simply run on another core and nothing would be measured.
- Scheduling is `SCHED_RR` with fixed priorities: measured client 30, CPU hog 15, server
  worker 10, flood clients 8. The hog spins for 20 ms and sleeps for 5 ms.
- On QNX the time base is `ClockCycles()` scaled with `SYSPAGE_ENTRY(qtime)->cycles_per_sec`
  (checked against `CLOCK_MONOTONIC` on every core, V-QNX-016). On a host it is
  `clock_gettime`, and host numbers are a functional check only.
- The echo handler copies the request into the reply, and the client compares every reply
  with what it sent, outside the timed section. The timed section is exactly one generated
  client stub call.
- The latency array is allocated and touched before the first call. Warm-up calls
  (1000 by default) are made and discarded.
- Percentiles are nearest-rank over all measured calls; nothing is trimmed.

## Round trip, throughput and CPU per call

`run-latency.sh` makes 100 000 back-to-back calls for each transport at four payload sizes.
The payload is the whole message struct: 16 B, 1 KiB, 16 KiB and 64 KiB, in both directions,
plus the 24-byte qmp header.

Columns of interest in `latency.csv`:

| Column | Meaning |
|--------|---------|
| `min_ns` … `max_ns` | round-trip time: `min`, `p50`, `p90`, `p99`, `p999`, `max` |
| `mean_ns`, `stddev_ns` | mean and standard deviation over all calls |
| `calls_per_s` | measured calls divided by wall time: the throughput of one synchronous caller |
| `cpu_ns_per_call` | process CPU time divided by calls: client stub, kernel and server handler together, since all of them are threads of the process. 0 in runs with load threads |
| `over_1ms` | calls that took longer than 1 ms |

A single synchronous caller on one CPU is the worst case for throughput and the cleanest
case for latency. It says what one call costs, not how many calls a multi-core server can
absorb.

## What the C++ layer costs

`bench/latency_cpp.cpp` makes the 16-byte call twice in one process: through the generated
C stub against a C ops table (`<transport>-rtt-16-c`), and through `EchoProxy` against an
`EchoSkeleton` (`<transport>-rtt-16-cpp`). The wrappers are inline functions around the C
calls and add one virtual call on the server side, so the two rows should agree to within
the noise of the measurement. `plot_latency.py` prints them as their own table.

## Jitter under load

The same 16-byte call at a nominal 1 kHz (the period is jittered by ±50 % from a fixed
seed, so that calls sample every phase of the hog's cycle; with the 1 ms system tick this
comes to about 650 calls per second), 20 000 times, in
four situations per transport:

| Label | Load on the same CPU |
|-------|----------------------|
| `jit-quiet` | none |
| `jit-hog` | the priority-15 hog |
| `jit-flood` | K = 4 priority-8 clients calling the same server back to back |
| `jit-flood-hog` | both: one high-priority 1 kHz caller, K low-priority flood clients, one medium-priority hog |

`qnx-fixed-jit-flood-hog` repeats the last one on a native channel created with
`_NTO_CHF_FIXED_PRIORITY`, the negative control: same kernel path, no inheritance.

What to expect, and what we saw on the board:

- **Hog alone.** Over native message passing the worker inherits priority 30 for the call,
  so the hog cannot delay it and the distribution looks like the quiet one. Over UDS, and
  on the fixed-priority channel, the worker stays at 10 and every call that arrives during
  a burst waits for the rest of that burst.
- **Flood alone.** A flood client's request that is already being handled finishes first,
  so the caller waits for at most one short handler. Waiting requests are served highest
  priority first on the native transport.
- **Flood and hog together.** Over native message passing nearly all calls are as fast as
  in the quiet run, but a small share of them waits for a whole hog burst. This is V-QNX-010 at work: the kernel raises a worker when it *receives*
  a message, not when a more important caller queues behind it. If the burst starts while
  the single worker is in the middle of a priority-8 request, the worker is preempted at 8
  and the priority-30 caller waits behind it. `bench/raw_flood_inversion.c` shows the same
  with plain `MsgSend`/`MsgReceive`/`MsgReply`, so it is the kernel's behaviour and not
  something libqmp adds. More workers make it rarer (`--server-threads 2` and `3` cut the
  count in our runs) but do not remove it. A design that cannot accept it keeps low-priority
  bulk callers on a separate server from the control path.

## Running it

```sh
# build (see the README for the SDK environment)
cmake --preset qnx-aarch64le -DQMP_BUILD_BENCH=ON && cmake --build --preset qnx-aarch64le

export QMP_TARGET=qnxuser@<pi5-address>
bench/run-latency.sh                 # about ten minutes; "quick" as the argument for a 30 s check
bench/plot_latency.py bench/results/<build id>/latency.csv

bench/run.sh --calls 5000            # the priority-inversion runs
bench/plot.py bench/results/<build id>
```

`plot_latency.py` prints the run conditions and two Markdown tables and writes
`latency-size.svg` (median and p99.9 against payload size, both axes logarithmic).

A single run by hand, for example the inversion scenario with two workers:

```sh
on -C 3 /tmp/qmp/qmp_bench_latency --transport qnx --period-us 1000 --calls 20000 \
    --flood 4 --hog-burst-ms 20 --server-threads 2
on -C 3 /tmp/qmp/qmp_bench_raw_flood_inversion 4       # raw kernel calls, 4 flood clients
```

## Run conditions recorded with the results

The lines starting with `#` at the top of `latency.csv` record what a reader needs to judge
or repeat the run:

- target (`uname -a`) and the image build date (`/proc/boot/build.date`)
- SDP location, compiler and version, build type and the exact compiler flags of the
  benchmark (read from the build tree)
- the ARM clock, SoC temperature and throttling flags before and after the run. The
  quick-start image has no CPU frequency governor; a run is valid when the clock is
  unchanged and `throttled` stays `0x0`
- the runmask (CPU), the priorities and the number of flood clients
- qmp version and build id in every row; a build id ending in `-dirty` means uncommitted
  changes, and such results should not be quoted

## Limits of these benchmarks

- One board, one image, one CPU. Cross-core calls add cache and wake-up effects that are
  not measured here.
- Client and server share a process. The kernel path of a call is the same as between
  processes, but the address-space switch is missing, so between two processes each call
  costs somewhat more.
- The UDS numbers describe io-sock's `AF_UNIX` on this image with the socket buffers
  libqmp asks for (V-QNX-049). They are not a statement about sockets in general.
