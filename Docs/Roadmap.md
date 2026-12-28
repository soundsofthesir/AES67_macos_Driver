# Roadmap

> **Experimental.** Updated 28 December 2026.

A free, open-source AES67 driver for the Mac. The goal is to get a console's network audio onto a Mac without a licence, and to send the Mac's apps back out to the network as separate streams.

## Where it stands

The driver shows up in Core Audio as one device with 128 inputs and 128 outputs.

| Area | Status | Notes |
|---|---|---|
| Receive | Working | Fixed latency, 8 ms by default. The device clock locks to the incoming stream and rides out short network stalls. Received a 1-channel stream from an AES67 intercom system with no loss. |
| Transmit | First hardware test passed | Sends continuously on the device clock (or PTP time) and announces streams over SAP. An AES67 intercom system plays a 1-channel stream from the Mac. Each send stream carries at most 8 channels; `aes67ctl setup` writes a wider send as several 8-channel streams. Not yet tried with Dante or RAVENNA, or with more than one channel. RTCP reports for send and receive streams are off by default and not tried with real devices. |
| PTP | Working on a real network, off by default | With `ptp.json` turning it on, the slave drives the device clock, receive streams are placed by PTP time, and transmitted streams are stamped with it and name the grandmaster. Locked to a real grandmaster in about 10 seconds with unicast Delay_Req on 18 November 2026, before the stricter lock rule of #231. Only short runs so far. The accuracy work since then has been tested only in simulation and CI. With `"grandmaster": true`, the Mac becomes the grandmaster when the network has none. That is off by default and not tested on a real network. Peer-to-peer delay is an option, off by default and not tried with a real switch. |
| Manager app | First version | Shows what the driver does, adds, moves and removes streams, and sets the network, the clock and the receive latency. It has been tried in virtual machines with macOS 27. Nobody has tried it on a real Mac or with AES67 equipment. |
| Install | Pre-release | A signed and notarized `.pkg` on the [releases page](https://github.com/soundsofthesir/AES67_macos_Driver/releases), first published as 0.1.0 alpha 1 on 19 November 2026. It installs the driver, `aes67ctl` and the keepalive service, and after 0.1.0-alpha.6 also the Manager app. |

CI builds and tests code changes on macOS (universal Release, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer) and on Linux. A pull request starts only the macOS jobs that can test what it changes, and a draft starts none. After a merge that changes code, all of them run. A nightly run does the whole suite on macOS 26 and 27, repeats the timing-sensitive tests there, and does the whole suite on an Intel machine with macOS 15.

The driver reads stream announcements, RTP and PTP packets, and RTCP reports if they are turned on, from any device on the network inside the Mac's audio system. The SDP, RTP, RTCP and PTP parsers refuse malformed fields, the number of PTP masters tracked and the number of Syncs kept from the one being followed have fixed limits so a flood of packets can't grow memory, and one malformed RTP packet can't cause the next good one to be dropped. CI replays a fuzz corpus on every code change. Every night it fuzzes each parser, and what a receive stream and the PTP receiver do with a series of packets. A C++ exception in a Core Audio callback returns an error instead of terminating coreaudiod, and a start that fails partway is rolled back.

## Done

- Phase 0: green CI, close what is done.
- Phase 1: clock state cleanup.
- Phase 2: multichannel transmit, except [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309).
- Phase 3: the software work for PTP accuracy. The test on real hardware is left ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)).
- Signed installer, 19 November 2026.

## Phases

In order. Each phase builds on the ones before it, so dates aren't promised. Each phase lists its main issues, in the order they will be worked on. The others are in the [list of open issues](https://github.com/soundsofthesir/AES67_macos_Driver/issues) on GitHub, most of them with the label of their phase. Fixes for problems testers hit come before features.

Phase 4 is under way. Finding streams on the network, the Mac as grandmaster, the [hardware test guide](HardwareTesting.md), the stream manager split and many of the pre-release fixes are done. Testing with Dante and the rest of the fixes are left. Phases 2 and 3 each have one issue left. #309 needs a run on a Mac with fewer than 18 cores and then, if that shows the fault, a driver change. #28 needs real AES67 devices.

### Phase 2: Multichannel transmit (done except #309)

Needed before stereo and 8-channel streams can be tested on hardware. The driver refuses a send stream over 8 channels, or whose packets don't fit in one network packet (fewer channels at 88.2 kHz and up). `aes67ctl setup` writes a wider send as 8-channel streams on consecutive addresses.

1. [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309): At 16 streams each way, time-constraint stream threads make the kernel deliver packets hundreds of ms late on GitHub's virtual machines with 3 cores. There a smaller computation doesn't help, and only precedence for every stream thread removes most of it ([load test](LoadTest.md)). Some runs also lose packets in multiples of 1640. A [CI run](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/51259000651) on 23 December 2026 confirmed the cause: macOS drops them from the loopback interface's queue, before they reach the socket. A Mac with 18 cores had [no late and no lost packet](LoadTest.md#on-a-real-mac) on 28 December 2026, over loopback and in runs of a minute, so the driver keeps time-constraint. Left: the same runs on a Mac with fewer cores.

### Phase 3: PTP accuracy (software done)

Needed for several senders to stay sample-aligned. The software work is finished, and what is left needs real hardware. Three PTP faults that now happen less often in most simulated cases, but still happen, have moved to phase 5. The results of this work come from simulation and CI. On a real network on 18 November 2026, before most of this work, the measured path delay moved between 62 and 141 µs from one lock to the next. The clocking design is in the [clocking plan](Step2-Clocking-Plan.md).

1. [#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28): A long receive test with real AES67 devices, and long runs of PTP on real networks (from #21, closed). Needs hardware.

### Phase 4: Discovery, Dante, pre-release fixes (in progress)

`aes67ctl browse` now finds streams on the network, but its RAVENNA, NMOS and Dante parts haven't been tried with real devices. Next is working with Dante, which most users have. Then the problems testers of the pre-release are likely to hit. #309 from phase 2 runs alongside, because it sets how many channels the driver can carry.

1. [#377](https://github.com/soundsofthesir/AES67_macos_Driver/issues/377): Test with a Dante device. Needs hardware.
2. [#378](https://github.com/soundsofthesir/AES67_macos_Driver/issues/378): A `--dante` option that only writes streams Dante will play, based on what #377 finds.
3. [#51](https://github.com/soundsofthesir/AES67_macos_Driver/issues/51): jackd works with all 128 channels in a virtual machine when it gets the device's UID. What is left is the reporter's failure at 128 channels on their Mac, which nobody else has seen.
4. [#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143): Measure the `kernelSendTime` setting in `ptp.json` on hardware and decide its default. The steps are in the [hardware test guide](HardwareTesting.md#measuring-kernelsendtime). It takes the time a Delay_Req was sent from the kernel's stamp on the looped-back packet.

### Phase 5: Shared networks

Before the driver is used on networks other people control. #339, #337 and #342 are the PTP faults moved from phase 3.

1. [#312](https://github.com/soundsofthesir/AES67_macos_Driver/issues/312): Delay_Resp forgeries that need authentication to stop. Until then, on a path where every queued Delay_Req is held at least Q, a lone unqueued exchange that arrives while the path delay is still high leaves it up to Q / 2 - 50 µs high until a second one comes within 63 exchanges of it, because it looks the same as a forged reply ([#331](https://github.com/soundsofthesir/AES67_macos_Driver/issues/331)).
2. [#353](https://github.com/soundsofthesir/AES67_macos_Driver/issues/353): PTP and receive streams join their multicast group again after a silence. Left: check on real equipment that their packets come back, on a Mac whose AES67 interface is in a bridge and on a switch with IGMP snooping. Needs hardware.
3. [#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339): PTP: a step up of the master's time of over 0.12 ms, up to 0.5 ms, is followed after a few Syncs in most simulated runs. In some of the others the servo can be Locked over 100 µs off for 20 s to about 2 minutes, and longer on some networks. Left, all in simulation: after a step of 0.15 to 0.5 ms at 1 Sync a second, 7 of 2,560 runs are Locked over 100 µs off for 20 s or more. Where 1 Sync in 40 is timestamped early, it is 180 of 2,560, down from 238. At 8 Syncs a second it is 0 and 9. After a step of 0.2 to 0.4 ms at 1 Sync a second, it is about 1 run in 8 where every 20th Sync is unqueued, 1 in 4 where a random 5% are, and more than 1 in 2 where 1 in 40 is also early. It is about 1 in 5 where no Syncs come for 10 s of every 20 s. A second step within about 40 s of the first is often missed. A sudden rise of the master's rate, by 2 to 30 ppm, is taken for a step in about 1 run in 6 at 1 Sync a second. The servo then has to lock again.
4. [#367](https://github.com/soundsofthesir/AES67_macos_Driver/issues/367): PTP: a step down of the master's time of over 0.12 ms, up to 0.5 ms, is now followed in most simulated runs. After a step of 0.2 to 0.45 ms the servo is Locked over 100 µs off for about 4 s on average at 8 Syncs a second, and 15 s at 1. It takes longer when some Syncs are timestamped early, when the network delays nearly all PTP packets, or when the master answers few Delay_Reqs. Left, all in simulation, after such a step: at 1 Sync a second, about 1 run in 6 is still Locked over 100 µs off for 20 s or more, and 1 in 4 where 1 Sync in 40 is timestamped early. At 8 a second it is 1 in 50, and 1 in 14 with early Syncs. Where only 1 packet in 20 is unqueued, at 1 Sync a second, it is 4 in 5 after a step of 0.2 to 0.4 ms. A sudden fall of the master's rate can be taken for a step. With [peer-to-peer delay](StreamConfig.md#peer-to-peer-delay) the driver doesn't recognise a step down of up to 10 ms, so it lasts longer.
5. [#362](https://github.com/soundsofthesir/AES67_macos_Driver/issues/362): PTP: with 1 Sync in 40 timestamped early, one low Delay_Resp around a step up of 0.15 to 0.45 ms can still move the path delay by over 55 µs. In simulation that happened in 16 of 30,720 runs at 8 Syncs a second, by up to 98 µs, and in 292 of 30,720 at 1 a second, by up to 294 µs. It also happens after a gap in the Syncs when the master's rate changes, mostly at 1 Sync every 2 seconds. After the network path gets 200 µs shorter, the servo does a little worse than before in 15 of 3,840 simulated runs.
6. [#337](https://github.com/soundsofthesir/AES67_macos_Driver/issues/337): PTP: Sync timestamps 0.2 to 1 ms early no longer keep the servo from locking, and seldom lift its line, where enough Syncs are unqueued to show the line they lie on. Left: with 1 Sync in 40 early, about 1 simulated run in 9 at 8 Syncs a second and 1 in 5 at 1 a second still misses a limit of the test suite, and about 1 in 17 and 1 in 15 is Locked over 100 µs off for a time. Where only about 1 Sync in 20 is unqueued, or timestamp noise is ±20 µs, it is little better than before. Where the network holds most Syncs for about the same time, 1 Sync comes a second and 1 in 8 or fewer is unqueued, the servo is Locked over 100 µs off for longer than before.
7. [#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342): PTP: after a gap in the Syncs, the servo keeps those from before it until enough new ones have come. At 2 Syncs a second or fewer it now also keeps the rate of its line for a time after that. A few queued Syncs on one side of the gap now seldom tilt the line. Left, all in simulation at 1 Sync a second, in runs of 8 minutes: the servo is still Locked over 100 µs off for a time in about 1 run in 17 with 55 s of every 120 s without Syncs, 1 in 6 with 30 s of every 60 s, and 1 in 5 with 50 s of every 60 s. It also happens when the master's time or rate changes while Syncs stop and start every few seconds, or when 13 or more Syncs in a row are queued after a gap of 55 s.
8. [#403](https://github.com/soundsofthesir/AES67_macos_Driver/issues/403): Installer: try a signed build on a real Mac: install, uninstall, and the Core Audio restart with SIP on.
9. [#621](https://github.com/soundsofthesir/AES67_macos_Driver/issues/621): Tests on the macOS versions and Macs that the README names. The nightly run covers macOS 26 and 27, and an Intel machine with macOS 15. Left: macOS 13 and 14, and the driver inside Core Audio. Both need a real Mac.

### Phase 6: Manager app and control channel

The Manager app controls the driver directly, as set out in the [plan](ControlChannel-Plan.md), since 0.1.0-alpha.7. It lists the streams announced on the network, which `aes67ctl browse` finds, and adds one with a click. An administrator can add, move and remove streams without a restart of Core Audio. The app shows PTP lock and offset, packet loss, audio that was written too late to play, and the network in use, live. Left:

- Plain warnings for common network problems: no IGMP querier on the switch, the AES67 interface in a bridge (Internet Sharing), Energy Efficient Ethernet, Wi-Fi, and streams outside Dante's 239.69.x.x range.

1. [#692](https://github.com/soundsofthesir/AES67_macos_Driver/issues/692): Try the app on a real Mac: the first start, the changes to streams and the settings, also with the keyboard alone and with larger text. So far it has run only in virtual machines with macOS 27. The automatic tests of the app and its control channel run on macOS 26 every night, but nobody has tried them there with the installed driver in Core Audio. In an 8-hour test the app's memory grew from 40 to 176 MB on one of two virtual Macs. 0.1.0-alpha.7 limits that growth, but the cause isn't proven ([stability test](StabilityTest.md#the-apps-memory-after-the-run)). The issue also lists small faults in the app.
2. [#170](https://github.com/soundsofthesir/AES67_macos_Driver/issues/170): Changing PTP and the clock source without a restart of Core Audio. The app now sets the network, the clock and the receive latency through `aes67ctl`, which needs an administrator's password and restarts Core Audio. For the clock it offers the network's PTP clock, this Mac or none. Following one chosen stream is set with `clockSource` in `streams.json`, which the driver reads when Core Audio starts.
3. [#178](https://github.com/soundsofthesir/AES67_macos_Driver/issues/178): Manager: translation. The app can be translated, but has only English so far ([how to translate it](Translation.md)). The views have VoiceOver labels, but nobody has tried them with VoiceOver yet.
4. [#693](https://github.com/soundsofthesir/AES67_macos_Driver/issues/693): Level meters for each stream, to see whether sound arrives or leaves. The driver has to measure the levels without delaying its audio threads. The app reads the status only once a second, so meters need a faster way, such as [shared memory](ControlChannel-Plan.md#shared-memory).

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

1. [#142](https://github.com/soundsofthesir/AES67_macos_Driver/issues/142): The driver can move each app to its own channels, but nothing sets a route yet, so every app plays as before. Left: setting routes through the [control channel](ControlChannel-Plan.md) and saving them in `streams.json`, a decision on apps without a route, which now pass through unchanged, and a check on a Mac that Core Audio runs the added step. So far only tests that stand in for Core Audio have run it.
2. [#47](https://github.com/soundsofthesir/AES67_macos_Driver/issues/47): More than one Core Audio device.
3. [#43](https://github.com/soundsofthesir/AES67_macos_Driver/issues/43): Resampling for senders on unrelated clocks that can't follow PTP.
4. [#177](https://github.com/soundsofthesir/AES67_macos_Driver/issues/177): SAP over IPv6.
5. [#349](https://github.com/soundsofthesir/AES67_macos_Driver/issues/349): PTP: peer-to-peer delay is an option in `ptp.json`, `peerDelay`, off by default. It has been tested only in simulation and on the Mac's loopback interface. Left: a test with a real peer-to-peer switch, which needs hardware, keeping the servo's line when the same grandmaster arrives through another sender, and showing the `PTP: peer delay:` lines in `aes67ctl status`. It is also open whether the Mac should go on answering Delay_Req when it is the grandmaster with this option on, as it does now.

## Testing with real devices

Testers do this alongside the phases. The [hardware test guide](HardwareTesting.md) has the steps. Results go into its [compatibility table](HardwareTesting.md#compatibility-table) of devices, firmware versions and results.

- An AES67 intercom system plays a stream sent from the Mac, with PTP on (done, 18 November 2026).
- Dante devices play streams sent from the Mac, and send streams to it ([#377](https://github.com/soundsofthesir/AES67_macos_Driver/issues/377)). Then the same with RAVENNA devices.
- Stereo and 8-channel streams, and runs of several hours ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)).
- Several senders stay in sync with each other.
- RTCP reports go to and come from a real device ([steps](HardwareTesting.md#rtcp-reports)).

## Not planned for now

- Formal SMPTE ST 2110-30 conformance.
- NMOS connection control (IS-05), and the Mac as an NMOS node. `aes67ctl browse` only lists the streams NMOS devices offer.
- Redundant networks (ST 2022-7).
- SIP, which other devices may use to set up unicast streams.

These matter for broadcast facilities, which usually buy certified products. They may come later if people need them.

Discovery only lists and checks streams. The driver won't re-announce other devices' streams in another discovery method, or connect Dante devices through Dante's closed control protocol.

## Who it's for

- **Console owners:** desks with a Dante or AES67 card, recording multitrack to a Mac without a paid virtual soundcard.
- **Live streamers:** getting console channels into OBS and sending a stream mix, a call and playback back to the desk as separate channels.
- **Venues and churches:** small teams with networked audio gear and a Mac, but no budget for licensed software.
- **Computer-to-computer setups:** moving many channels between machines with no extra hardware, for example game and voice audio sent as separate streams to a streaming machine. Without another grandmaster on the network, this needs the Mac to be the grandmaster, which is off by default and not tested on a real network.

## How to help

Testing with real hardware helps most. Receiving from a device into the Mac is the most complete path today.

1. Install the latest [pre-release](https://github.com/soundsofthesir/AES67_macos_Driver/releases), or build current `main`. It has mostly been tested on Apple Silicon, so Intel results are useful too.
2. Follow the [hardware test guide](HardwareTesting.md). One test with one device is a useful report. Its report script collects the driver's log and settings.
3. Fill in the [hardware test report](https://github.com/soundsofthesir/AES67_macos_Driver/issues/new?template=hardware-report.yml) form, one for each device.

Pull requests are welcome. Small ones against current `main` are easiest to merge.
