# What has been tested, and known limitations

Results by device are in the [compatibility table](HardwareTesting.md#compatibility-table). The [roadmap](Roadmap.md) has the work that is left.

## Tested with real equipment

These tests were made before 0.1.0-alpha.1. The changes since then haven't been tried with any AES67 equipment.

- Receiving a 1-channel L24 stream from an AES67 intercom system, with and without PTP. The stream had no packet loss over 10 minutes, and the audio played in Core Audio with no dropouts.
- Sending a 1-channel L24 stream, 48 kHz with 1 ms packets, that the same intercom plays. The packets went out on the interface named in the config, not the Mac's default route.
- PTP on a real network, on 18 November 2026. The driver locked to the grandmaster in about 10 seconds with unicast Delay_Req (`"hybrid": true`), and every Delay_Req got a reply. The measured path delay was 141 µs on one lock and 62 µs on the next. The rule for lock is stricter now, so it can take longer. In simulation with one Sync a second, the median is 28 seconds and the slowest run took 58.

These were short runs, about 15 minutes, on a dedicated USB Ethernet adapter with a static address.

## Tested on a real Mac

0.1.0-alpha.7 has been installed in virtual machines only, not on a real Mac yet.

0.1.0-alpha.6 has been installed on one Mac, with Apple Silicon and macOS 27, as an update from 0.1.0-alpha.1. Core Audio loaded build 24, the saved streams were still there, and the keepalive service ran. An app played through "AES67 Device" normally. No network stream was running, so this says nothing about sending, receiving or PTP.

## Tested in Core Audio with test streams

- Receives AES67 streams at a fixed latency, 8 ms unless [`latencyMs`](StreamConfig.md#latency) sets it from 2 to 20. Streams from senders on the same clock stay sample-aligned, and several apps can record at once.
- Locks its clock to the incoming stream, so a sender running fast or slow doesn't cause dropouts. [`clockSource`](StreamConfig.md#clock-source) can limit it to one stream, PTP or the Mac's own clock.
- Rides out short network stalls without losing sync.
- Sends AES67 streams continuously, on the device clock or PTP time, and announces them over SAP.
- Ran for [8 hours between two virtual Macs](StabilityTest.md), with a build from shortly before 0.1.0-alpha.7. The driver passed, and one of seven checks failed, the memory of the app.

In macOS 27.3.1 virtual machines, 0.1.0-alpha.5 and 0.1.0-alpha.6 fail with an enabled receive stream whose packets arrive: Core Audio restarts the device many times a second, and apps can't record or play through it. It happens with the default `clockSource` and with a stream as `clockSource`. Later builds have the fix, which has been tested only in virtual machines. For those two versions, set `"clockSource": "ptp"` in `streams.json` if you use PTP, otherwise `"mac"`, then run `sudo aes67ctl restart`. With `"mac"`, the clocks of sender and receiver drift apart, which can cause a dropout now and then.

In the same virtual machines, the driver of 0.1.0-alpha.6 goes on sending for 5 seconds after a restart of Core Audio if an app or the keepalive service was using the device. The new one sends the same streams meanwhile, so receivers can get each stream twice, from two senders. macOS keeps the old process that long, and did the same with another driver. Later builds end it at once, also tested only in virtual machines. When you update from such a version, it happens one last time.

## Built and tested, not yet tried in Core Audio

The one Mac with 0.1.0-alpha.6 has loaded this code, but nobody has checked these points there.

- Rejoining streams after a network change (new IP address, Wi-Fi roam, cable replug).
- Returning an error instead of terminating coreaudiod when a Core Audio callback hits a C++ exception, such as a failed allocation. A start that fails partway is rolled back.
- A main volume and mute for input and for output, which go back to 0 dB and not muted when Core Audio restarts, and a [level trim](StreamConfig.md#level-trim) for each stream.
- RTCP reports for send and receive streams, off unless [`rtcp`](StreamConfig.md#rtcp-reports) turns them on.

## PTP accuracy

PTP is off until `aes67ctl setup` or `ptp.json` turns it on. The device clock then runs on PTP time, received audio is placed by it, and sent streams are stamped with it and name the grandmaster in their SAP announcements.

The later work on PTP accuracy (phase 3 of the [roadmap](Roadmap.md)) has been tested only in simulation and CI, not on real hardware or with a real grandmaster. It changed these things:

- When the grandmaster changes, the driver starts again on the new one's time. When the address of the PTP interface changes, it holds its time, for up to 60 seconds by default, while it starts listening again. A cable replug is meant to work the same way, but hasn't been tested.
- It follows a small step up in the master's time sooner, and a small step down too when it measures the delay end to end. Early Sync timestamps and gaps in the Syncs throw it off less often.
- It joins the PTP group again when nothing has come from the network for 10 seconds or more.
- The log and `aes67ctl status` say when the only master is on another PTP domain, and when the master doesn't answer Delay_Req.
- `ptp.json` takes optional servo settings.
- With [`"grandmaster": true`](StreamConfig.md#when-there-is-no-grandmaster) in `ptp.json`, the Mac becomes the grandmaster when the network has none. Use it only if none of your devices can be the master. No other device has been tried with it yet.
- `ptp.json` can [name the only grandmasters to follow](StreamConfig.md#limiting-who-can-be-the-grandmaster), and the log says when the grandmaster changes.

[StreamConfig.md](StreamConfig.md#ptpjson) has the details.

The clocking design is in the [clocking plan](Step2-Clocking-Plan.md).

## Not tried yet

- Dante and RAVENNA devices, in either direction.
- Intel Macs, macOS 13 and macOS 14. The automatic tests run on macOS 15, and every night on macOS 26 and 27 and on an Intel machine with macOS 15. They don't load the driver into Core Audio.
- On hardware: stereo and 8-channel streams, runs of several hours, a change of grandmaster, and stopping and restarting a send stream while a receiver is playing it.

## Known limitations

- Don't bridge the AES67 interface, for example with Internet Sharing. While the interface is in a bridge, macOS doesn't answer the switch's IGMP queries, so a snooping switch stops forwarding PTP and audio groups about 4 minutes after the driver joins them. Receivers drop the Mac's audio and receive streams go silent. The driver joins the PTP group and each receive stream's group again when they go quiet, which should bring them back, but that hasn't been tried on a bridged interface ([#353](https://github.com/soundsofthesir/AES67_macos_Driver/issues/353)).
- Without PTP the driver follows one sender's clock, and a second sender on a different clock drifts and occasionally resyncs. With PTP the same goes for any sender that isn't on the grandmaster ([#43](https://github.com/soundsofthesir/AES67_macos_Driver/issues/43)).
- With more than 8 streams each way, packets can arrive late and play as silence ([#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309)). The nightly CI load test runs at 8 and at 16 streams each way, with nothing in between. From 12 to 16 December 2026, under 0.5% of packets were late at 8, and 8 to 29% at 16. Those are virtual machines with 3 cores. A Mac with 18 cores had [no late packet](LoadTest.md#on-a-real-mac) at 8 or 16, over loopback and in runs of a minute. A Mac with fewer cores hasn't been measured.
- PTP can say that it is locked while the Mac's time is more than 0.1 ms off, so its sound can be that much out of step with other devices on the same clock. In simulation this happens after the master's time or speed changes suddenly, after gaps in its packets, or when some of them carry a wrong time. It mostly lasts seconds, sometimes about 2 minutes, and longer on some networks or with [peer-to-peer delay](StreamConfig.md#peer-to-peer-delay). Releases after 0.1.0-alpha.7 check the time and say `unlocked` for a part of it. The time itself is no better for that. [Locked and unlocked](StreamConfig.md#locked-and-unlocked) says what the check misses, and the [roadmap](Roadmap.md#phase-5-shared-networks) has the numbers.
- PTP measures the network delay end to end, with Delay_Req. [Peer-to-peer delay](StreamConfig.md#peer-to-peer-delay) is an option in `ptp.json`, off by default and not tested with a real switch ([#349](https://github.com/soundsofthesir/AES67_macos_Driver/issues/349)).
- Received packets that arrive later than the receive latency (8 ms by default) play as silence. So do packets that arrive on time but that the receive thread writes after Core Audio has read past them, which happens when the thread is held off the CPU. The driver counts both per stream and writes the counts to its log, on the `Stream counters:` line.
- The Manager app adds, moves and removes streams, and sets the network, the clock and the receive latency. All of this, and the first start, ran with the installed driver in virtual machines with macOS 27.3.1, with the Local Network question and the change of the Mac's sound output. So did the settings from the account of a standard user, and the button that takes over a sender's new number of channels. The driver replaced a stream like that button about 1,330 times there, while a program recorded and other streams played. Nobody has tried the app on a real Mac, with real headphones or speakers, or listened to it with VoiceOver.
- Stream addresses are IPv4 only: any multicast group (224.0.0.0/4) or a unicast host address. IPv6 isn't supported. A unicast receive stream needs a port no other receive stream uses, and unicast send streams aren't announced over SAP.
- The driver has no SIP. According to public papers on AES67, the standard asks for SIP with unicast streams, so the driver doesn't cover all of AES67. Set up a unicast stream by hand at both ends: in `streams.json` on the Mac, and on the other device.
- Dante's default AES67 multicast range is 239.69.x.x. The driver logs a warning for multicast send streams outside it, including ones loaded from `streams.json`.
- If you set a stream's interface as an IP address, it breaks when the address changes. Use the interface name (e.g. `en0`). A send stream on a named interface announces its current address as the source, so receivers that filter on source keep playing it after the address changes. A send stream with no interface announces no source filter.
- The driver refuses a send stream over 8 channels, the AES67 limit ([#171](https://github.com/soundsofthesir/AES67_macos_Driver/issues/171)), and a stream whose packets are too big ([#100](https://github.com/soundsofthesir/AES67_macos_Driver/issues/100)). A send stream's packets must fit in one network packet, so a send stream (L24, 1 ms packets) carries at most 5 channels at 88.2 and 96 kHz, 2 at 176.4 and 192 kHz, and 1 at 352.8 and 384 kHz. For more, use several send streams or shorter packets. The driver receives at most 1500 bytes of audio a packet, and refuses a receive stream whose packets are bigger.
- Some apps can't open a 128-channel device. ffmpeg's AVFoundation input fails on it, because its resampler stops at 64 channels.
