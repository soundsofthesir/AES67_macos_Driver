# Roadmap

> **Experimental.** Updated 19 December 2026.

A free, open-source AES67 driver for the Mac. The goal is to get a console's network audio onto a Mac without a licence, and to send the Mac's apps back out to the network as separate streams.

## Where it stands

The driver shows up in Core Audio as one device with 128 inputs and 128 outputs.

| Area | Status | Notes |
|---|---|---|
| Receive | Working | Fixed 8 ms latency. The device clock locks to the incoming stream and rides out short network stalls. Received a 1-channel stream from Riedel gear with no loss. |
| Transmit | First hardware test passed | Sends continuously on the device clock (or PTP time) and announces streams over SAP. A Riedel Artist intercom plays a 1-channel stream from the Mac. Each send stream carries at most 8 channels; `aes67ctl setup` writes a wider send as several 8-channel streams. Not yet tried with Dante or RAVENNA, or with more than one channel. |
| PTP | Working on a real network, off by default | With `ptp.json` turning it on, the slave drives the device clock, receive streams are placed by PTP time, and transmitted streams are stamped with it and name the grandmaster. Locked to a real grandmaster in about 10 seconds with unicast Delay_Req on 18 November 2026, before the stricter lock rule of #231. Only short runs so far. The accuracy work since then has been tested only in simulation and CI. |
| Manager app | Planned | Builds and runs on Apple Silicon and Intel, but doesn't control the driver yet. Streams are set with `aes67ctl` or in `streams.json`. |
| Install | Pre-release | A signed and notarized `.pkg` on the [releases page](https://github.com/soundsofthesir/AES67_macos_Driver/releases), first published as 0.1.0 alpha 1 on 19 November 2026. It installs the driver, `aes67ctl` and the keepalive service. |

CI builds and tests every change on macOS (universal Release, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer) and on Linux. A nightly run repeats the timing-sensitive tests on the newest macOS runner and executes the Intel slice through Rosetta.

The driver reads stream announcements, RTP and PTP packets from any device on the network inside the Mac's audio system. The SDP, RTP and PTP parsers refuse malformed fields, the number of PTP masters tracked has a fixed limit so a flood of Announce messages can't grow memory, and one malformed RTP packet can't cause the next good one to be dropped. Syncs from the master being followed have no such limit: the driver keeps each one until it is older than the servo's window (64 s by default), so a flood of them does grow memory ([#346](https://github.com/soundsofthesir/AES67_macos_Driver/issues/346)). CI replays a fuzz corpus on every change and fuzzes each parser nightly. A C++ exception in a Core Audio callback returns an error instead of terminating coreaudiod, and a start that fails partway is rolled back.

## Done

- Phase 0: green CI, close what is done.
- Phase 1: clock state cleanup.
- Phase 2: multichannel transmit, except [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309).
- Phase 3: the software work for PTP accuracy. The test on real hardware is left ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)).
- Signed installer, 19 November 2026.

## Phases

In order. Each phase builds on the ones before it, so dates aren't promised. Each issue below has the matching phase label, and each phase lists its issues in the order they will be worked. Fixes for problems testers hit come before features.

Phase 4 is next. It starts with finding streams on the network and testing with Dante, then the pre-release fixes. Phases 2 and 3 each have one issue left. #309 needs a run on a real Mac and then, if that shows the same fault, a driver change. #28 needs real AES67 devices.

### Phase 2: Multichannel transmit (done except #309)

Needed before stereo and 8-channel streams can be tested on hardware. The driver refuses a send stream over 8 channels, or whose packets don't fit in one network packet (fewer channels at 88.2 kHz and up). `aes67ctl setup` writes a wider send as 8-channel streams on consecutive addresses.

1. [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309): At 16 streams each way, time-constraint stream threads make the kernel deliver packets hundreds of ms late. On CI a smaller computation doesn't help, and only precedence for every stream thread removes most of it ([load test](LoadTest.md)). Needs a real Mac run before the driver changes.

### Phase 3: PTP accuracy (software done)

Needed for several senders to stay sample-aligned. The software work is finished, and what is left needs real hardware. Three PTP faults that now happen less often in most simulated cases, but still happen, have moved to phase 5. The results of this work come from simulation and CI. On a real network on 18 November 2026, before most of this work, the measured path delay moved between 62 and 141 µs from one lock to the next. The clocking design is in the [clocking plan](Step2-Clocking-Plan.md).

1. [#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28): A long receive test with real AES67 devices, and long runs of PTP on real networks (from #21, closed). Needs hardware.

### Phase 4: Discovery, Dante, pre-release fixes (next)

First, adding a stream without typing its address, and working with Dante, which most users have. Then the problems testers of the pre-release are likely to hit, and the stream manager split that runtime control needs. #309 from phase 2 runs alongside, because it sets how many channels the driver can carry.

1. [#125](https://github.com/soundsofthesir/AES67_macos_Driver/issues/125): SAPListener and RTSPClient can't work as written. The SAP half comes first, for #376.
2. [#376](https://github.com/soundsofthesir/AES67_macos_Driver/issues/376): `aes67ctl browse` lists the streams announced over SAP, and adds one by name.
3. [#383](https://github.com/soundsofthesir/AES67_macos_Driver/issues/383): `browse` says whether each stream will play here: PTP, format, packets arriving, free inputs.
4. [#385](https://github.com/soundsofthesir/AES67_macos_Driver/issues/385): `browse` lists Dante devices that announce no AES67 streams, and says what to turn on.
5. [#377](https://github.com/soundsofthesir/AES67_macos_Driver/issues/377): Test with a Dante device. Needs hardware.
6. [#378](https://github.com/soundsofthesir/AES67_macos_Driver/issues/378): A `--dante` option that only writes streams Dante will play, based on what #377 finds.
7. [#379](https://github.com/soundsofthesir/AES67_macos_Driver/issues/379): Find RAVENNA streams over mDNS and RTSP.
8. [#384](https://github.com/soundsofthesir/AES67_macos_Driver/issues/384): Find streams NMOS devices offer (IS-04, read only).
9. [#380](https://github.com/soundsofthesir/AES67_macos_Driver/issues/380): PTP: the Mac is the grandmaster when the network has none. Then two computers can share a clock with no other hardware, for example Mac to Mac, or Mac to Linux (PipeWire supports AES67) and Windows.
10. [#169](https://github.com/soundsofthesir/AES67_macos_Driver/issues/169): Configurable playout latency, and the real latency reported.
11. [#315](https://github.com/soundsofthesir/AES67_macos_Driver/issues/315): Test: under TSan the send to receive loopback test sometimes re-anchors on CI. The receiver now goes back to PTP's mapping afterwards, so the test no longer reads every position back wrong, and a repeat logs what made it re-anchor. What sets it off on CI is still unknown.
12. [#51](https://github.com/soundsofthesir/AES67_macos_Driver/issues/51): Receive streams never start with jackd as the Core Audio client. Needs a jackd setup.
13. [#347](https://github.com/soundsofthesir/AES67_macos_Driver/issues/347): If only root can read an existing `ptp.json`, `aes67ctl setup` leaves it that way. PTP stays off, and setup reports at most that there is no lock, not that the driver can't read the file. Found by reading the code, not tried.
14. [#127](https://github.com/soundsofthesir/AES67_macos_Driver/issues/127): Installer scripts write a fixed log path as root.
15. [#128](https://github.com/soundsofthesir/AES67_macos_Driver/issues/128): Installer: wrong licence text, mixed versions and an incomplete uninstall.
16. [#119](https://github.com/soundsofthesir/AES67_macos_Driver/issues/119): "auto" picks different network interfaces in different places.
17. [#105](https://github.com/soundsofthesir/AES67_macos_Driver/issues/105): The list of sample rates changes without telling Core Audio.
18. [#123](https://github.com/soundsofthesir/AES67_macos_Driver/issues/123): Device start order and object lifetimes.
19. [#115](https://github.com/soundsofthesir/AES67_macos_Driver/issues/115): Send and receive statistics are wrong or never shown.
20. [#320](https://github.com/soundsofthesir/AES67_macos_Driver/issues/320): Report each stream's receive margin and send lateness.
21. [#120](https://github.com/soundsofthesir/AES67_macos_Driver/issues/120): Stream checks run netstat inside coreaudiod while holding a lock.
22. [#157](https://github.com/soundsofthesir/AES67_macos_Driver/issues/157): Saving `streams.json` drops fields, and its version is never read.
23. [#159](https://github.com/soundsofthesir/AES67_macos_Driver/issues/159): Stream manager callbacks run while it holds its lock.
24. [#162](https://github.com/soundsofthesir/AES67_macos_Driver/issues/162): Small correctness fixes.
25. [#131](https://github.com/soundsofthesir/AES67_macos_Driver/issues/131): Tests that don't test the real code.
26. [#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143): A test kit and compatibility table template, so tester reports are comparable.
27.     - Measure the `kernelSendTime` setting in `ptp.json` (t3 from the looped-back kernel stamp, #122) on hardware and decide its default.
28. [#141](https://github.com/soundsofthesir/AES67_macos_Driver/issues/141): Split the stream manager before runtime control is added.
29. [#175](https://github.com/soundsofthesir/AES67_macos_Driver/issues/175): Updates, version display, crash reports and MDM.
30. [#351](https://github.com/soundsofthesir/AES67_macos_Driver/issues/351): PTP: hybrid mode never falls back to multicast when a unicast Delay_Req can't be sent.

### Phase 5: Shared networks

Before the driver is used on networks other people control. #339, #337 and #342 are the PTP faults moved from phase 3.

1. [#107](https://github.com/soundsofthesir/AES67_macos_Driver/issues/107): Audio is accepted from any host, and the first packet sets the shared clock mapping.
2. [#154](https://github.com/soundsofthesir/AES67_macos_Driver/issues/154): Socket setup and receive loop limits.
3. [#160](https://github.com/soundsofthesir/AES67_macos_Driver/issues/160): Size limits for config files, SDP and SAP packets, and no writes through symlinks.
4. [#150](https://github.com/soundsofthesir/AES67_macos_Driver/issues/150): A rogue grandmaster can take over the clock.
5. [#312](https://github.com/soundsofthesir/AES67_macos_Driver/issues/312): Delay_Resp forgeries that need authentication to stop. Until then, on a path where every queued Delay_Req is held at least Q, a lone unqueued exchange that arrives while the path delay is still high leaves it up to Q / 2 - 50 µs high until a second one comes within 63 exchanges of it, because it looks the same as a forged reply ([#331](https://github.com/soundsofthesir/AES67_macos_Driver/issues/331)).
6. [#346](https://github.com/soundsofthesir/AES67_macos_Driver/issues/346): PTP: the servo has no limit on the number of Syncs it keeps, so a flood of them grows memory and the work for each Sync. Found by reading the code, not measured.
7. [#248](https://github.com/soundsofthesir/AES67_macos_Driver/issues/248): Test the receive path without a socket.
8. [#243](https://github.com/soundsofthesir/AES67_macos_Driver/issues/243): Make the receiver's timestamp states explicit.
9. [#247](https://github.com/soundsofthesir/AES67_macos_Driver/issues/247): A fuzz target for RTP packet parsing.
10. [#364](https://github.com/soundsofthesir/AES67_macos_Driver/issues/364): Test: the continuous audio check of the clock recovery test failed once in the macOS release job, with 1,340 of 384,000 samples silent. It isn't known yet whether packets came late on a busy runner or the receiver lost audio.
11. [#353](https://github.com/soundsofthesir/AES67_macos_Driver/issues/353): Receive streams do not rejoin their multicast group after a silence, as PTP does. PTP closes its sockets and joins again without a gap when its interface changes, so with IGMPv3 the Mac may send no new report. Also the check of the PTP rejoin on a bridged interface and on a switch with IGMP snooping, which needs hardware.
12. [#354](https://github.com/soundsofthesir/AES67_macos_Driver/issues/354): `aes67ctl doctor`: check the interfaces in `ptp.json` and `streams.json` for a bridge.
13. [#358](https://github.com/soundsofthesir/AES67_macos_Driver/issues/358): PTP: the sender check and the holdover timeout still count a Sync and its repeats separately.
14. [#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339): PTP: a step up of the master's time of over 0.12 ms, up to 0.5 ms, is now followed after a few Syncs in most simulated runs, also where 1 Sync in 40 is timestamped early. Left: the servo can still be Locked on the old time for 20 s to about 2 minutes. At 1 Sync a second that happens in about 1 simulated run in 90 without early Syncs and 1 in 7 with them, and at 8 a second in 1 in 34 with them. A sudden rise of the master's rate by 10 ppm at 1 Sync a second is sometimes taken for a step, more often with early Syncs.
15. [#367](https://github.com/soundsofthesir/AES67_macos_Driver/issues/367): PTP: after a step down of the master's time of 0.2 or 0.3 ms, the servo stays Locked on the old time in nearly every simulated run, for about 30 to 75 s on average and 103 s at worst. It suspects a step down only from 0.5 ms, because a smaller one looks like Syncs queued in the network.
16. [#362](https://github.com/soundsofthesir/AES67_macos_Driver/issues/362): PTP: just after the servo follows a small step up, one low Delay_Resp can move the path delay by over 50 µs. In simulation with such a reply and 1 Sync in 40 early, that happened in 6 of 640 runs at 8 Syncs a second and 32 of 640 at 1 a second.
17. [#337](https://github.com/soundsofthesir/AES67_macos_Driver/issues/337): PTP: Sync timestamps 0.2 to 1 ms early no longer keep the servo from locking, and seldom lift its line, where enough Syncs are unqueued to show the line they lie on. Left: with 1 Sync in 40 early, about 1 simulated run in 9 at 8 Syncs a second and 1 in 5 at 1 a second still misses a limit of the test suite, and about 1 in 17 and 1 in 15 is Locked over 100 µs off for a time. Where only about 1 Sync in 20 is unqueued, or timestamp noise is ±20 µs, it is little better than before. Where the network holds most Syncs for about the same time, 1 Sync comes a second and 1 in 8 or fewer is unqueued, the servo is Locked over 100 µs off for longer than before.
18. [#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342): PTP: after a gap in the Syncs, the servo now keeps those from before it until enough new ones have come. A few queued Syncs on one side of the gap now seldom tilt its line. Left, all in simulation: at 1 Sync a second it can still be Locked over 100 µs off after a gap, in about 1 run of 6 minutes in 15 with 55 s of every 120 s without Syncs, and 1 in 7 with 50 s of every 60 s. It takes longer when the master's time or rate changes while Syncs stop and start every few seconds, or when 12 or more Syncs in a row are queued after a gap.

### Phase 6: Manager app and control channel

The Manager app controls the driver directly. Streams announced on the network appear in a list and can be added with a click, without editing files or restarting Core Audio. The list uses the discovery from phase 4 (#376, #379, #383, #384, #385).

- PTP lock and offset, packet loss, audio that arrived but was written too late to play, and the network interface in use, shown live. The driver already counts late audio per stream.
- Plain warnings for common network problems: no IGMP querier on the switch, the AES67 interface in a bridge (Internet Sharing), Energy Efficient Ethernet, Wi-Fi, and streams outside Dante's 239.69.x.x range.

1. [#164](https://github.com/soundsofthesir/AES67_macos_Driver/issues/164): Never overwrite a config file the app can't read.
2. [#126](https://github.com/soundsofthesir/AES67_macos_Driver/issues/126): Mock PTP data, a crash on a 0-channel SDP, a blocking restart and settings that do nothing.
3. [#163](https://github.com/soundsofthesir/AES67_macos_Driver/issues/163): SDP import loses payload type, TTL, PTP domain and disabled media.
4. [#165](https://github.com/soundsofthesir/AES67_macos_Driver/issues/165): Channels are allocated from a running sum instead of the existing mappings.
5. [#166](https://github.com/soundsofthesir/AES67_macos_Driver/issues/166): Menu bar actions and the restart command don't work, and the PTP panel can't be reached.
6. [#27](https://github.com/soundsofthesir/AES67_macos_Driver/issues/27): The app controls the driver.
7. [#38](https://github.com/soundsofthesir/AES67_macos_Driver/issues/38): App overhaul.
8. [#170](https://github.com/soundsofthesir/AES67_macos_Driver/issues/170): Clock source selection and live PTP status.
9. [#172](https://github.com/soundsofthesir/AES67_macos_Driver/issues/172): Channel names, a unique device name or UID, and trim. Main volume and mute are done ([#319](https://github.com/soundsofthesir/AES67_macos_Driver/pull/319)).
10. [#178](https://github.com/soundsofthesir/AES67_macos_Driver/issues/178): Localisation and accessibility.

### Phase 7: Per-app routing, later features

Send each app's audio to its own stream. Set the AES67 device as the Mac's output, then choose which stream each app goes to. Apps that pick their own channels, like a DAW, keep doing so.

The driver can see which app each piece of audio comes from before Core Audio mixes them, so it can move each app onto its own channels. Every app is already on the driver's clock, so this needs no resampling and adds no latency.

Example for a service or live show, with up to 8 channels per stream:

| App | Use | Driver channels | Network |
|---|---|---|---|
| Zoom | Remote guest or presenter | 1-2 | Stream 1 |
| Spotify | Walk-in and interval music | 3-4 | Stream 2 |
| Chrome | Video playback from the web | 5-6 | Stream 3 |
| QLab | Sound cues, picks its own channels | 7-14 | Stream 4 |
| Reaper | Virtual soundcheck playback, picks its own channels | 15-46 | Streams 5-8 |
| Everything else | Notifications and system sounds | - | Not sent |

1. [#156](https://github.com/soundsofthesir/AES67_macos_Driver/issues/156): DSD over PCM.
2. [#142](https://github.com/soundsofthesir/AES67_macos_Driver/issues/142): What the driver needs first for per-app routing.
3. [#47](https://github.com/soundsofthesir/AES67_macos_Driver/issues/47): More than one Core Audio device.
4. [#43](https://github.com/soundsofthesir/AES67_macos_Driver/issues/43): Resampling for senders on unrelated clocks that can't follow PTP.
5. [#174](https://github.com/soundsofthesir/AES67_macos_Driver/issues/174): RTCP.
6. [#177](https://github.com/soundsofthesir/AES67_macos_Driver/issues/177): SAP over IPv6.
7. [#349](https://github.com/soundsofthesir/AES67_macos_Driver/issues/349): PTP: peer-to-peer delay.

## Testing with real devices

Testers do this alongside the phases. Results go into a public compatibility table of devices, firmware versions and results ([#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143)).

- Riedel Artist plays a stream sent from the Mac, with PTP on (done, 18 November 2026).
- Dante devices play streams sent from the Mac, and send streams to it ([#377](https://github.com/soundsofthesir/AES67_macos_Driver/issues/377)). Then the same with RAVENNA devices.
- Stereo and 8-channel streams, and runs of several hours ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)).
- Several senders stay in sync with each other.

## Not planned for now

- Formal SMPTE ST 2110-30 conformance.
- NMOS connection control (IS-05), and the Mac as an NMOS node. Finding the streams NMOS devices offer is in phase 4 ([#384](https://github.com/soundsofthesir/AES67_macos_Driver/issues/384)).
- Redundant networks (ST 2022-7).

These matter for broadcast facilities, which usually buy certified products. They may come later if people need them.

Discovery only lists and checks streams. The driver won't re-announce other devices' streams in another discovery method, or connect Dante devices through Dante's closed control protocol.

## Who it's for

- **Console owners:** desks with a Dante or AES67 card, recording multitrack to a Mac without a paid virtual soundcard.
- **Live streamers:** getting console channels into OBS and sending a stream mix, a call and playback back to the desk as separate channels.
- **Venues and churches:** small teams with networked audio gear and a Mac, but no budget for licensed software.
- **Computer-to-computer setups:** moving many channels between machines with no extra hardware, for example game and voice audio sent as separate streams to a streaming machine. This needs the Mac to be the grandmaster (#380).

## How to help

Testing with real hardware helps most. Receiving from a device into the Mac is the most complete path today.

1. Install the latest [pre-release](https://github.com/soundsofthesir/AES67_macos_Driver/releases), or build current `main`. It has mostly been tested on Apple Silicon, so Intel results are useful too.
2. Open an issue with your device and firmware version, your macOS version, the stream's SDP (the `a=`, `c=` and `m=` lines are enough), and what you heard.
3. Include the driver's log from around the time of the problem:

   ```bash
   sudo log show --info --last 10m --predicate 'subsystem == "com.aes67driver"'
   ```

Pull requests are welcome. Small ones against current `main` are easiest to merge.
