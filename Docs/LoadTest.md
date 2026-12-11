# Load test

`LoadTest` runs N send streams and N receive streams of 8 channels in one process, the way the driver runs them inside coreaudiod. Receive stream i plays send stream i. A real-time thread plays Core Audio's IO cycle through `AES67IOHandler`: every buffer it reads all receive streams and writes all send streams. At 16 streams that is the device's 128 channels each way, 16,000 packets a second each way.

It is built with the tests (`build/Tests/LoadTest`) and is not part of `ctest`. `.github/workflows/load-test.yml` runs it nightly and on demand at 1, 4, 8 and 16 streams, at 16 again with `--stream-priority precedence`, and at 16 with the experiments of #309 (`--computation-us 100`, `--stream-priority send-precedence` and `receive-precedence`), with `BenchmarkIOHandler`, and puts a table in the job summary and the numbers in the `load-test-results` artifact. It fails only when a stream does not start or a receive stream gets no packets.

## Running it on a Mac

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4 --target LoadTest
sudo build/Tests/LoadTest --streams 16 --seconds 60 --buffer 256 --json load-16.json
```

| Option | Default | What |
|---|---|---|
| `--streams` | 16 | Send and receive streams each way, 1 to 16 |
| `--seconds` | 30 | Measured time, after the warm-up |
| `--buffer` | 256 | IO buffer size in frames, 16 to 4096 |
| `--warmup` | 5 | Seconds before measuring starts |
| `--json` | none | Also write the results to this file |
| `--interface` | system default | Interface the streams send and listen on, such as `en0` |
| `--ttl` | 0 | Multicast TTL |
| `--stream-priority` | `time-constraint` | `precedence` gives the stream threads the high-precedence fallback instead of the time-constraint policy. `send-precedence` and `receive-precedence` give it to the send threads only or the receive threads only. The IO thread keeps time-constraint |
| `--computation-us` | half the period | Time-constraint computation of the stream threads, 50 to 1000 us |

Run it as root, or from a terminal app that has Local Network permission (System Settings > Privacy & Security > Local Network). Close other apps and check `uptime` first: the numbers are only as good as how idle the Mac is. If the 224.0.0.0/4 route goes through a VPN interface the streams get no packets (`netstat -rn -f inet | grep 224`).

The streams use 239.69.95.1 to 239.69.95.16, ports 16000 to 16030. With the default TTL of 0 nothing leaves the Mac. To include a network interface's send path, pass `--interface` and a TTL of 1, on an isolated test network only: 16 streams send about 157 Mbit/s onto it.

## What it reports

All counts cover the measured time only.

| Field | Meaning |
|---|---|
| CPU | The process's user plus system time over wall time, as a percentage of one core |
| Sent, TX skipped, TX restarts | Packets the transmitters sent; packets they skipped after falling more than 4 packets behind or passed over when the media clock restarted; and media clock timeline restarts they followed |
| Received, lost, late, malformed | From the receivers: packets read with a valid header (late ones included), sequence gaps, packets that arrived after their playout time, and packets refused. The JSON also has missed playout (written after the IO thread had read past them) |
| Early, foreign | Packets dropped for arriving too far ahead of playout, and packets from another sender (SSRC) on the stream's group |
| Re-anchors, timestamp resyncs | Times a receiver moved its timeline (a restart or drift), and timestamp jumps it followed: marked ones after one correct step, any after 8 in a row |
| IO underruns | IO cycles in which at least one receive stream had no audio for part of the buffer |
| Kernel drops | The change in `netstat -s -p udp` "dropped due to full socket buffers", for the whole machine |
| Stream threads | The policy the stream threads asked for, from `--stream-priority`, and the computation from `--computation-us` when set |
| Time-constraint threads | Stream threads the kernel gave the time-constraint policy, out of 2N |
| TX wake late p99 / max | How far past each packet's due time its transmit thread was when it woke for it, over every wake, including those that then skipped packets |
| TX after sendto p99 / max | How far past each sent packet's due time `sendto` returned |
| RX arrival late p99 / max | How far past its due time each received packet reached the host, by the kernel's receive timestamp. A packet that arrives a link offset (8 ms) or more after due is late on a mapping that still matches its sender's timeline. A stream that has re-anchored onto a run of late packets places later ones by its moved mapping, so they can be accepted or dropped as early instead |
| Sendto to arrival p99 / max | From `sendto` returning to the kernel's receive timestamp: time in the kernel's packet path, and on the network with `--interface` |
| Arrived a link offset late | Packets whose arrival lateness was a link offset or more |
| Late in transit / by mapping | Late packets that arrived a link offset or more after due, and late packets that arrived in time but were judged by a mapping that had moved |
| Re-anchors shared / private | Re-anchors that moved the shared network time mapping, which moves every stream placed by it, and those that moved one stream only. A private re-anchor in the same packet time as another stream's shared one can be counted as shared |
| Unmatched / before sendto returned | Received packets the send side has no record of, and packets the receiver judged before their `sendto` returned, which have no sendto-to-arrival time |

The JSON also has how long the receive thread took to place each packet after it arrived (`rxHandledLate*`), packets judged (`rxJudged`), early drops of packets that arrived a link offset or more late (`rxEarlyInTransit`), and the first 64 re-anchors of each stream (`rxReanchorEvents`): when, which stream, shared or private, and how late the packet that caused it arrived. Latencies are in 1 us steps up to 100 ms and 1 ms steps up to 2 s. A p99 of 2,000,000 us means at least 2 s.

## What the 16-stream runs found (#300)

At 16 streams each way, packets reach the receiving socket late. When the 32 stream threads use the time-constraint policy, the kernel delivers packets up to hundreds of milliseconds after `sendto` returned. With the same threads at high precedence, it doesn't. Run [48637850398](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48637850398), on a 3-core CI runner:

| | 8 streams, time-constraint | 16 streams, time-constraint | 16 streams, precedence |
|---|---|---|---|
| Arrived 8 ms or more after due | 279 of 239,289 | 421,553 of 956,039 | 785 of 947,473 |
| Late, early | 256, 0 | 231,668, 144,194 | 736, 0 |
| `sendto` returned after due, p99 | 1.0 ms | 1.3 ms | 1.6 ms |
| `sendto` to kernel arrival, p99 / max | 2.3 / 17 ms | at least 200 / 472 ms | 1.2 / 15 ms |
| Receive thread after arrival, p99 | 90 us | 90 us | 1.4 ms |

What this rules out:

- **The send side.** `sendto` returns on time.
- **Receive placement.** The receive threads place packets within 90 us of arrival.
- **The shared time mapping.** 226,532 of the 231,668 late packets arrived a link offset late by their sender's own timing. Only 33 re-anchors moved the shared mapping. 439 private re-anchors followed runs of late packets, and the swings back caused the early drops.

What the runs don't settle: why time-constraint has this effect. At 4 and 8 streams the threads already asked for more than the runner's 3 cores and delivery was fine, and the process used about one core. Receive threads preempting the kernel's delivery of looped-back packets would fit, and so would the CI virtual machine's scheduling. The runs also don't show which side of the kernel the packets wait on. [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309) has the open questions, the experiments that would separate them and the fix options. A real Mac should confirm the finding first.
