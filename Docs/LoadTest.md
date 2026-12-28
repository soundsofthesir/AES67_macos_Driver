# Load test

`LoadTest` runs N send streams and N receive streams of 8 channels in one process, the way the driver runs them inside coreaudiod. Receive stream i plays send stream i. A real-time thread plays Core Audio's IO cycle through `AES67IOHandler`: every buffer it reads all receive streams and writes all send streams. At 16 streams that is the device's 128 channels each way, 16,000 packets a second each way.

It is built with the tests (`build/Tests/LoadTest`) and is not part of `ctest`. `.github/workflows/load-test.yml` runs it nightly and on demand at 1, 4, 8 and 16 streams, at 16 again with `--stream-priority precedence`, and at 16 with the experiments of #309 (`--computation-us 100`, `--stream-priority send-precedence` and `receive-precedence`), at 4 with 125 us packets (`--packet-us 125`), with `BenchmarkIOHandler`, and puts a table in the job summary and the numbers in the `load-test-results` artifact. It fails only when a stream does not start, a receive stream gets no packets, or a group of stream threads does not set its priority within 5 s. In the case with 125 us packets those are only a warning.

In that case, read TX skipped and TX wake late: they show whether short packets are skipped because their thread was late (#540). Late, early and lost packets there can come from the delivery problem of #309, because the case handles 64,000 packets a second.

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
| `--packet-us` | 1000 | Packet time of every stream: 125, 250 or 1000 us. At 125 us each stream has 8,000 packets a second each way |
| `--computation-us` | half the period | Time-constraint computation of the stream threads, 50 to 999 us, below their period, the packet time. Not with `--stream-priority precedence`, where no stream thread is time-constraint |

Run it as root, or from Terminal, which macOS allows without asking. Another terminal app needs Local Network permission on macOS 15 or later: turn it on in System Settings > Privacy & Security > Local Network if it is listed there, or allow it when macOS asks. Close other apps and check `uptime` first: the numbers are only as good as how idle the Mac is. If the 224.0.0.0/4 route goes through a VPN interface the streams get no packets (`netstat -rn -f inet | grep 224`).

The streams use 239.69.95.1 to 239.69.95.16, ports 16000 to 16030. With the default TTL of 0 the audio packets stay in the Mac. macOS still sends IGMP membership reports for the test's groups on the interface that multicast is routed to. To include a network interface's send path, pass `--interface` and a TTL of 1, on an isolated test network only: 16 streams send about 157 Mbit/s onto it.

## What it reports

All counts cover the measured time only.

| Field | Meaning |
|---|---|
| CPU | The process's user plus system time over wall time, as a percentage of one core |
| Sent, TX skipped, TX restarts | Packets the transmitters sent; packets they skipped after falling more than 4 packets behind (16 with 250 and 125 us packets) or passed over when the media clock restarted; and media clock timeline restarts they followed |
| Received, lost, late, malformed | From the receivers: packets read with a valid header (late ones included), sequence gaps, packets that arrived after their playout time, and packets refused. The JSON also has missed playout (written after the IO thread had read some or all of them) |
| Early, foreign | Packets dropped for arriving too far ahead of playout, and packets from another sender (SSRC) on the stream's group |
| Re-anchors, timestamp resyncs | Times a receiver moved its timeline (a restart or drift), and timestamp jumps it followed: marked ones after one correct step, any after 8 in a row |
| IO underruns | IO cycles in which at least one receive stream had no audio for part of the buffer, from its first packet on |
| Kernel drops | The change in `netstat -s -p udp` "dropped due to full socket buffers", for the whole machine |
| Loopback queue drops | Packets the kernel dropped from the loopback interface's input queue, before UDP and so not in Kernel drops: the change in `lo0`'s input drop counter (`ifi_iqdrops`), for the whole machine. See below |
| Queue drops in the kernel log | The same drops as the kernel logged them during the measured time, on any interface. In the workflow's summary only |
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

### Loopback queue drops

When an interface's input queue passes `net.link.generic.system.rcvq_burst_limit` packets (8192 by default), macOS drops the oldest ones until `rcvq_trim_pct` percent of the limit is left (80 by default). At the defaults that is 1640 packets each time the queue passes the limit by one packet. The receivers count them as lost, and Kernel drops stays at 0. This rule causes the losses in multiples of 1640 seen in CI. A [CI run](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/51259000651) on 23 December 2026 confirmed it: at 16 streams with `--computation-us 100` it lost 44,280 packets, 27 times 1640, Loopback queue drops was also 44,280, and the kernel log had `dlil_input_async lo0 burst limit 8192 (sysctl: 8192) exceeded. 1640 packets dropped`. On the [one real Mac measured](#on-a-real-mac) the queue dropped none. The load test does not subtract them from the lost count, and they don't make it fail. The two numbers can differ by packets still in the queue when measuring starts or ends. In the 125 us case of that run they differ by far more, 537,920 dropped and 337,840 lost, and nobody has looked into why.

The printout and the JSON (`rcvqBurstLimit`, `rcvqTrimPct`) have both limits as `sysctl` reports them. In Apple's published source for macOS 15 (xnu-11417.140.69), reading `rcvq_trim_pct` returns the burst limit by mistake, so expect 8192 there, not 80. A value that can't be read is `unknown`, or `null` in the JSON. The JSON's `startedUnix` and `endedUnix` are when measuring started and ended. To see the kernel's own messages for a run on a Mac:

```bash
sudo log show --last 5m --predicate 'processID == 0 AND eventMessage CONTAINS "burst limit"'
```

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

What the runs don't settle: why time-constraint has this effect. At 4 and 8 streams the threads already asked for more than the runner's 3 cores and delivery was fine, and the process used about one core. Receive threads preempting the kernel's delivery of looped-back packets would fit, and so would the CI virtual machine's scheduling. The runs also don't show which side of the kernel the packets wait on. [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309) has the open questions and the fix options. A real Mac with 18 cores [didn't have the delay](#on-a-real-mac).

The size varies from run to run, the direction doesn't. In the seven 16-stream time-constraint runs on record, runs [48626232850](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48626232850), [48637850398](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48637850398), [48651387923](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48651387923), [48660116885](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48660116885) and runs 1 to 3 below, 2.5% to 61% of packets were late (24,333 to 576,035), and `sendto` to arrival p99 ranged from 32 ms to 564 ms. The first four alone gave 12% to 36% (116,173 to 331,966) and 47 ms to 540 ms.

## The #309 experiments

Two of the experiments #309 lists, run three times at 16 streams each way on the 3-core CI runner, next to the time-constraint and precedence pair. Each run measures 60 s of 1 ms packets, and judged 894,500 to 960,724 packets. The load test now starts every receive stream before any send stream, so each group's threads can get their own policy. The four earlier runs started each receive stream and then its send stream, one pair at a time, so comparisons with them are approximate.

| Stream threads | Run | Late | Early | Re-anchors shared / private | `sendto` to arrival p99 / max | Receive thread after arrival p99 | Send packets skipped | CPU, % of one core |
|---|---|---|---|---|---|---|---|---|
| Time-constraint | [1](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779043848) | 24,333 | 2,748 | 2 / 21 | 31.9 / 65.2 ms | 56 us | 474 | 73 |
| Time-constraint | [2](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779061728) | 383,577 | 121,212 | 13 / 204 | 564.0 / 624.2 ms | 109 us | 18,343 | 111 |
| Time-constraint | [3](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48782484548) | 576,035 | 43,680 | 4 / 101 | 471.0 / 656.5 ms | 101 us | 18,630 | 113 |
| Precedence | [1](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779043848) | 2 | 0 | 0 / 0 | 0.44 / 5.1 ms | 500 us | 7,096 | 58 |
| Precedence | [2](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779061728) | 957 | 0 | 0 / 0 | 2.8 / 14.0 ms | 1.5 ms | 16,283 | 99 |
| Precedence | [3](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48782484548) | 8,026 | 0 | 0 / 0 | 7.2 / 23.6 ms | 1.95 ms | 16,190 | 115 |
| Time-constraint, 100 us computation | [1](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779043848) | 289,617 | 957 | 0 / 10 | 576.0 / 736.6 ms | 88 us | 15,691 | 96 |
| Time-constraint, 100 us computation | [2](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779061728) | 319,516 | 199,918 | 48 / 618 | 554.0 / 584.2 ms | 106 us | 17,882 | 114 |
| Time-constraint, 100 us computation | [3](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48782484548) | 395,266 | 292,875 | 17 / 232 | 624.0 / 686.4 ms | 105 us | 5,511 | 115 |
| Precedence for send threads only | [1](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779043848) | 42,620 | 1,513 | 2 / 35 | 19.1 / 37.3 ms | 94 us | 22,606 | 104 |
| Precedence for send threads only | [2](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779061728) | 74,179 | 4,597 | 2 / 76 | 27.5 / 65.4 ms | 103 us | 33,034 | 118 |
| Precedence for send threads only | [3](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48782484548) | 76,226 | 12,426 | 6 / 84 | 101.0 / 161.5 ms | 80 us | 22,137 | 96 |
| Precedence for receive threads only | [1](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779043848) | 6,180 | 0 | 0 / 0 | 6.2 / 21.4 ms | 11.4 ms | 5,255 | 106 |
| Precedence for receive threads only | [2](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48779061728) | 5,323 | 0 | 0 / 0 | 6.2 / 38.3 ms | 745 us | 9,709 | 106 |
| Precedence for receive threads only | [3](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/48782484548) | 32,715 | 67 | 0 / 2 | 18.1 / 56.3 ms | 91.5 ms | 6,781 | 105 |

What they show:

- **The computation size doesn't matter.** In runs 1 to 3, with a 100 us computation in place of 500 us, the time-constraint threads still had 289,617 to 395,266 late packets and `sendto` to arrival p99 of 554 to 624 ms, as bad as the worst time-constraint runs.
- **Both sides add to it, the receive side more.** In runs 1 to 3, with only the receive threads at precedence, 5,323 to 32,715 packets were late at 6 to 18 ms p99. With only the send threads at precedence, 42,620 to 76,226 were late at 19 to 101 ms p99. Neither came near precedence for all stream threads.
- **Only precedence for every stream thread removes most of the late delivery.** In runs 1 to 3 it had 2, 957 and 8,026 late, against 24,333 to 576,035 with time-constraint, and in the three earlier paired runs (48637850398, 48651387923, 48660116885) 36 to 1,899. In runs 1 to 3 the receive threads then placed packets 0.5 to 1.95 ms after arrival at p99, against 56 to 109 us. The send threads skipped 7,096, 16,283 and 16,190 packets, against 474, 18,343 and 18,630 with time-constraint.

Receive-side time-constraint threads doing more harm than send-side ones fits the first explanation in #309: a receive thread that wakes for each packet preempts the kernel thread that delivers the rest. It doesn't rule out the virtual machine's scheduling.

The driver keeps time-constraint for now. Precedence for every stream thread would give up the few-microsecond wake times of #85 at every stream count, to fix a delay seen only at 16 streams on a 3-core virtual machine. In the six pairs on record, it skipped more send packets in four: 12,979 against 3,416 (48637850398), 27,586 against 24,336 (48651387923), 10,829 against 4,150 (48660116885) and 7,096 against 474 (run 1). It skipped fewer in runs 2 and 3. Before the driver changes, a real Mac has to show the same: at 16 streams each way, thousands of late packets or more with time-constraint and `sendto` to arrival p99 above 8 ms, against near zero with precedence. It also has to show that at 1 to 8 streams precedence skips no more send packets than time-constraint and loses no more packets to lateness. The first real Mac measured didn't show the delay.

## On a real Mac

On 28 December 2026 a Mac with an M5 Pro (18 cores) and macOS 27.3.1 had no late and no lost packet. It ran on mains power in the High Power mode. Other apps were open, and with the load test the processor was 5 to 11% busy. `LoadTest` was built from 18df8325 and ran eight times for 60 s, each case twice, with the second half in reverse order. The counts are both runs together, and the times are from the slower one.

| Streams each way | Stream threads | Late or lost | `sendto` to arrival p99 / max | Send packets skipped |
|---|---|---|---|---|
| 16 | time-constraint | 0 of 1,920,326 | 0.37 / 0.57 ms | 0 |
| 16 | precedence | 0 of 1,920,315 | 0.27 / 0.61 ms | 0 |
| 8 | time-constraint | 0 of 960,160 | 0.19 / 0.33 ms | 0 |
| 8 | precedence | 0 of 960,064 | 0.14 / 0.29 ms | 0 |

The kernel dropped no packet from a socket buffer or from the loopback queue.

So this Mac didn't show the fault of #309, and the driver keeps time-constraint. That is one Mac and a minute for each run. A Mac with fewer cores can still have it, and that is left to measure. The packets went through loopback, so this says nothing about packets that come in through a network card.
