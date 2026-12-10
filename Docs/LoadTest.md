# Load test

`LoadTest` runs N send streams and N receive streams of 8 channels in one process, the way the driver runs them inside coreaudiod. Receive stream i plays send stream i. A real-time thread plays Core Audio's IO cycle through `AES67IOHandler`: every buffer it reads all receive streams and writes all send streams. At 16 streams that is the device's 128 channels each way, 16,000 packets a second each way.

It is built with the tests (`build/Tests/LoadTest`) and is not part of `ctest`. `.github/workflows/load-test.yml` runs it nightly and on demand at 1, 4, 8 and 16 streams, and at 16 again with `--stream-priority precedence`, with `BenchmarkIOHandler`, and puts a table in the job summary and the numbers in the `load-test-results` artifact. It fails only when a stream does not start or a receive stream gets no packets.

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
| `--stream-priority` | `time-constraint` | `precedence` gives the stream threads the high-precedence fallback instead of the time-constraint policy, to see what the policy costs other threads. The IO thread keeps time-constraint |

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
| Time-constraint threads | Stream threads the kernel gave the time-constraint policy, out of 2N |
| TX wake late p99 / max | How far past each packet's due time its transmit thread was when it woke for it, over every wake, including those that then skipped packets |
| TX after sendto p99 / max | How far past each sent packet's due time `sendto` returned |
| RX arrival late p99 / max | How far past its due time each received packet reached the host, by the kernel's receive timestamp. Arriving a link offset (8 ms) or more after due makes a packet late on any mapping |
| Sendto to arrival p99 / max | From `sendto` returning to the kernel's receive timestamp: the loopback input queue, or the network with `--interface` |
| Arrived a link offset late | Packets whose arrival lateness was a link offset or more |
| Late in transit / by mapping | Late packets that arrived a link offset or more after due, and late packets that arrived in time but were judged by a mapping that had moved |
| Re-anchors shared / private | Re-anchors that moved the shared network time mapping, which moves every stream placed by it, and those that moved one stream only. A private re-anchor in the same packet time as another stream's shared one can be counted as shared |

The JSON also has how long the receive thread took to place each packet after it arrived (`rxHandledLate*`), received packets the send side had no record of (`rxUnmatched`), and the first 64 re-anchors of each stream (`rxReanchorEvents`): when, which stream, shared or private, and how late the packet that caused it arrived. Latencies are in 10 us steps.
