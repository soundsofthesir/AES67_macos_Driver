# AES67 macOS Audio Driver

[![CI](https://github.com/soundsofthesir/AES67_macos_Driver/actions/workflows/ci.yml/badge.svg)](https://github.com/soundsofthesir/AES67_macos_Driver/actions/workflows/ci.yml)

> **Experimental.** Not ready for production use.

An open-source AES67 network audio driver for macOS. It runs as a user-space Core Audio plug-in (AudioServerPlugIn, built on libASPL), so no kernel extension or security changes are needed.

## Status

**Tested with real hardware:**

- Receiving a 1-channel L24 stream from Riedel gear, with and without PTP. The stream had no packet loss over 10 minutes, and the audio played in Core Audio with no dropouts.
- Sending a 1-channel L24 stream, 48 kHz with 1 ms packets, that Artist plays. The packets went out on the interface named in the config, not the Mac's default route.
- PTP on a real network, on 18 November 2026. The driver locked to the grandmaster in about 10 seconds with unicast Delay_Req (`"hybrid": true`), and every Delay_Req got a reply. The measured path delay was 141 µs on one lock and 62 µs on the next. The rule for lock is stricter now, so it can take longer. In simulation with one Sync a second, the median is 28 seconds and the slowest run took 58.

These were short runs, about 15 minutes, on a dedicated USB Ethernet adapter with a static address.

**Works today (tested in Core Audio with test streams):**

- Receives AES67 streams at a fixed latency, 8 ms unless [`latencyMs`](Docs/StreamConfig.md#latency) sets it from 2 to 20. Streams from senders on the same clock stay sample-aligned, and several apps can record at once.
- Locks its clock to the incoming stream, so a sender running fast or slow doesn't cause dropouts. [`clockSource`](Docs/StreamConfig.md#clock-source) can limit it to one stream, PTP or the Mac's own clock.
- Rides out short network stalls without losing sync.
- Sends AES67 streams continuously, on the device clock or PTP time, and announces them over SAP.

**Built and tested, not yet tried in Core Audio:**

- Rejoining streams after a network change (new IP address, Wi-Fi roam, cable replug).
- Returning an error instead of terminating coreaudiod when a Core Audio callback hits a C++ exception, such as a failed allocation. A start that fails partway is rolled back.
- A main volume and mute for input and for output, which go back to 0 dB and not muted when Core Audio restarts, and a [level trim](Docs/StreamConfig.md#level-trim) for each stream.
- RTCP reports for send and receive streams, off unless [`rtcp`](Docs/StreamConfig.md#rtcp-reports) turns them on.

PTP is off by default. With `ptp.json` turning it on (see [Setting up a stream](#setting-up-a-stream)), the device clock runs on PTP time, received audio is placed by it, and sent streams are stamped with it and name the grandmaster in their SAP announcements.

The PTP accuracy work (phase 3 of the [roadmap](#roadmap)) has been tested only in simulation and CI, not on real hardware or with a real grandmaster. It changed these things:

- When the grandmaster changes, the driver starts again on the new one's time. When the address of the PTP interface changes, it holds its time, for up to 60 seconds by default, while it starts listening again. A cable replug is meant to work the same way, but hasn't been tested.
- It follows a small step up in the master's time sooner, and a small step down too when it measures the delay end to end. Early Sync timestamps and gaps in the Syncs throw it off less often.
- It joins the PTP group again when nothing has come from the network for 10 seconds or more.
- The log and `aes67ctl status` say when the only master is on another PTP domain, and when the master doesn't answer Delay_Req.
- `ptp.json` takes optional servo settings.
- With [`"grandmaster": true`](Docs/StreamConfig.md#when-there-is-no-grandmaster) in `ptp.json`, the Mac becomes the grandmaster when the network has none. Use it only if none of your devices can be the master. No other device has been tried with it yet.
- `ptp.json` can [name the only grandmasters to follow](Docs/StreamConfig.md#limiting-who-can-be-the-grandmaster), and the log says when the grandmaster changes.

[Docs/StreamConfig.md](Docs/StreamConfig.md#ptpjson) has the details.

**Not done yet:**

- Receiving from or sending to Dante or RAVENNA devices.
- Intel Macs, macOS 13 and macOS 14 are untested. The automatic tests run on macOS 15, and every night on macOS 26 and 27 and on an Intel machine with macOS 15. They don't load the driver into Core Audio.
- On hardware: stereo and 8-channel streams, runs of several hours, a change of grandmaster, and stopping and restarting a send stream while a receiver is playing it.

The clocking design is in the [clocking plan](Docs/Step2-Clocking-Plan.md).

## Roadmap

The work is in phases that match the issue labels. Multichannel transmit (phase 2) and PTP accuracy (phase 3) are done apart from [#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309) and [#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28), which need real hardware. Phase 4 is under way. Finding streams on the network, the Mac as grandmaster and many of the pre-release fixes are done. Testing with Dante and the rest of the fixes are left. After that come shared networks (phase 5), which now includes the PTP faults left in [#337](https://github.com/soundsofthesir/AES67_macos_Driver/issues/337), [#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339), [#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342) and [#367](https://github.com/soundsofthesir/AES67_macos_Driver/issues/367), a Manager app that controls the driver (phase 6) and per-app routing (phase 7). Hardware testing with Dante and RAVENNA devices runs alongside. See the [roadmap](Docs/Roadmap.md) for the issues in each phase and how to help.

## Known limitations

- Don't bridge the AES67 interface, for example with Internet Sharing. While the interface is in a bridge, macOS doesn't answer the switch's IGMP queries, so a snooping switch stops forwarding PTP and audio groups about 4 minutes after the driver joins them. Receivers drop the Mac's audio and receive streams go silent. The driver joins the PTP group and each receive stream's group again when they go quiet, which should bring them back, but that hasn't been tried on a bridged interface ([#353](https://github.com/soundsofthesir/AES67_macos_Driver/issues/353)).
- Without PTP the driver follows one sender's clock, and a second sender on a different clock drifts and occasionally resyncs. With PTP the same goes for any sender that isn't on the grandmaster ([#43](https://github.com/soundsofthesir/AES67_macos_Driver/issues/43)).
- With more than 8 streams each way, packets can arrive late and play as silence ([#309](https://github.com/soundsofthesir/AES67_macos_Driver/issues/309)). The nightly CI load test runs at 8 and at 16 streams each way, with nothing in between. From 12 to 16 December 2026, under 0.5% of packets were late at 8, and 8 to 29% at 16. It hasn't been measured on a real Mac.
- PTP can report lock while its time is more than 100 µs off. In simulation this still happens in some runs after a small step up in the master's time, for 20 seconds to about 2 minutes, and longer on some networks ([#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339)). A sudden rise of the master's rate can be taken for such a step. With end-to-end delay, after a step down of 0.2 to 0.45 ms it happens for about 4 seconds on average with 8 Syncs a second and 15 with one ([#367](https://github.com/soundsofthesir/AES67_macos_Driver/issues/367)). It lasts longer when some Syncs are timestamped early, when the network delays nearly all PTP packets, or when the master answers few Delay_Reqs. A sudden fall of the master's rate can be followed as if it were such a step. With [peer-to-peer delay](Docs/StreamConfig.md#peer-to-peer-delay) the driver doesn't recognise a step down of up to 10 ms, so it lasts longer. It also happens when some Syncs are timestamped early ([#337](https://github.com/soundsofthesir/AES67_macos_Driver/issues/337)) and after gaps in the Syncs ([#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342)).
- PTP measures the network delay end to end, with Delay_Req. [Peer-to-peer delay](Docs/StreamConfig.md#peer-to-peer-delay) is an option in `ptp.json`, off by default and not tested with a real switch ([#349](https://github.com/soundsofthesir/AES67_macos_Driver/issues/349)).
- Received packets that arrive later than the receive latency (8 ms by default) play as silence. So do packets that arrive on time but that the receive thread writes after Core Audio has read past them, which happens when the thread is held off the CPU. The driver counts both per stream and writes the counts to its log, on the `Stream counters:` line.
- The Manager app doesn't control the driver yet.
- Stream addresses are IPv4 only: any multicast group (224.0.0.0/4) or a unicast host address. IPv6 isn't supported. A unicast receive stream needs a port no other receive stream uses, and unicast send streams aren't announced over SAP.
- The driver has no SIP. According to public papers on AES67, the standard asks for SIP with unicast streams, so the driver doesn't cover all of AES67. Set up a unicast stream by hand at both ends: in `streams.json` on the Mac, and on the other device.
- Dante's default AES67 multicast range is 239.69.x.x. The driver logs a warning for multicast send streams outside it, including ones loaded from `streams.json`.
- If you set a stream's interface as an IP address, it breaks when the address changes. Use the interface name (e.g. `en0`). A send stream on a named interface announces its current address as the source, so receivers that filter on source keep playing it after the address changes. A send stream with no interface announces no source filter.
- The driver refuses a send stream over 8 channels, the AES67 limit ([#171](https://github.com/soundsofthesir/AES67_macos_Driver/issues/171)), and a stream whose packets are too big ([#100](https://github.com/soundsofthesir/AES67_macos_Driver/issues/100)). A send stream's packets must fit in one network packet, so a send stream (L24, 1 ms packets) carries at most 5 channels at 88.2 and 96 kHz, 2 at 176.4 and 192 kHz, and 1 at 352.8 and 384 kHz. For more, use several send streams or shorter packets. The driver receives at most 1500 bytes of audio a packet, and refuses a receive stream whose packets are bigger.
- Some apps can't open a 128-channel device. ffmpeg's AVFoundation input fails on it, because its resampler stops at 64 channels.

## Installing

Download the latest `.pkg` from [Releases](https://github.com/soundsofthesir/AES67_macos_Driver/releases) and double-click it. It's signed and notarized, runs on Apple Silicon and Intel Macs, and needs macOS 13 or later. It installs the driver, `aes67ctl` and the keepalive service, and restarts Core Audio. Then see [Setting up a stream](#setting-up-a-stream). To remove it all, run `sudo aes67driver-uninstall`.

This page describes the current code. 0.1.0-alpha.5 doesn't have `aes67driver-uninstall`, `aes67ctl browse`, `aes67ctl sdp`, `setup` without a stream, its grandmaster options, or `add receive` with `--session` or a stream format yet. Its [release notes](https://github.com/soundsofthesir/AES67_macos_Driver/releases/tag/v0.1.0-alpha.5) say what it has and how to remove it.

### Updating

A new package replaces the installed driver and keeps your streams and PTP settings. Before you update from 0.1.0-alpha.5 or earlier, read these points:

- Run `sudo aes67ctl list`. If it shows "Test AES67 Stream" on 239.1.1.1 and you don't use that group, run `sudo aes67ctl remove 239.1.1.1`. Those versions added the stream themselves.
- If you have edited `streams.json` by hand, run `grep sampleRate "/Library/Application Support/AES67Driver/streams.json"`. Streams at other rates than 48000 didn't run before, and now they can. If no 48 kHz stream loads, the device starts at the other rate and its send streams go on air at once. Set `enabled` to `false` for each stream you don't want to run.
- The driver starts at 0 dB and not muted each time Core Audio restarts, also at the end of the update, and now asks Core Audio not to restore an earlier volume or mute. If you turned the output of "AES67 Device" down or muted it, turn down the receiving equipment first. If you did that to its input, recordings get louder, so lower the level in the recording app. For a level that stays, set [`trimDb`](Docs/StreamConfig.md#level-trim) on the stream after the update. If you set it before, 0.1.0-alpha.5 deletes it at its next save.
- If a receive stream goes silent after the update, check its `sourceAddress` and `connectionAddress` under `sdp` in `streams.json`. The driver now ignores packets that come from another sender or were sent to another address. [Docs/StreamConfig.md](Docs/StreamConfig.md) has the exact rules. After you correct a field, run `sudo aes67ctl restart`. Adding the stream again by its group doesn't correct a wrong `sourceAddress`, because the new stream keeps it.

## Building

```bash
brew install cmake

git clone https://github.com/soundsofthesir/AES67_macos_Driver.git
cd AES67_macos_Driver

# libASPL is not in Homebrew: build it universal and install into /usr/local.
# The script checks that the tag is still the commit this driver was tested with.
.github/scripts/clone-libaspl.sh v3.1.2 ../libASPL
cmake -S ../libASPL -B ../libASPL/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
cmake --build ../libASPL/build -j4
sudo cmake --install ../libASPL/build

mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j4
ctest --output-on-failure
```

With the macOS 27 SDK the Manager app needs Xcode, not only the Command Line Tools. That is known from the SDK and hasn't been tried. If you have Xcode, select it with `sudo xcode-select -s /Applications/Xcode.app`. Without it, add `-DBUILD_MANAGER_APP=OFF` to the `cmake ..` line, which still builds the driver, `aes67ctl` and the tests.

Install from the build directory. This copies the driver, `aes67ctl` and the Manager app, gives the driver its config directory, starts the keepalive service (see [Setting up a stream](#setting-up-a-stream)), and restarts Core Audio:

```bash
sudo cmake --install .
```

`Installer/build-installer.sh --build` builds the same install as a .pkg, without the Manager app. [Installer/README.md](Installer/README.md) covers signing and notarization.

The device appears as "AES67 Device" in Audio MIDI Setup, with 128 inputs and 128 outputs. [Docs/StreamConfig.md](Docs/StreamConfig.md#device-and-channel-names) says how to give it another name.

Apps that pick a device by UID need `com.aes67.driver.device`, or the UID of a [renamed device](Docs/StreamConfig.md#device-and-channel-names). JACK is one: `-d` takes the UID, and with anything else (including the name "AES67 Device") it quietly falls back to the system default devices.

```bash
jackd -d coreaudio -d com.aes67.driver.device -r 48000 -p 256
```

## Setting up a stream

`aes67ctl` sets up streams without editing JSON. `en0` in these examples is often Wi-Fi on a MacBook: run `networksetup -listallhardwareports` and use the `Device:` name under your AES67 network's port instead. To send the Mac's audio to an AES67 receiver:

```bash
aes67ctl doctor --interface en0
sudo aes67ctl setup --interface en0 --send 239.69.1.2
```

`doctor` checks the driver, the interface's link and IPv4 address, whether the interface is bridged (Internet Sharing) and whether a VPN has taken the multicast route of the streams on it. A stream without an interface of its own gets a warning if a VPN has taken its route, because it then moves to the VPN. `doctor` also checks for a bridge on every interface that `ptp.json` and `streams.json` use, with or without `--interface`. `doctor` fails if the driver isn't loaded, or if an enabled stream or enabled PTP names an interface that the Mac doesn't have, such as an unplugged adapter, or one without a link or an IPv4 address, such as a port without a cable. An interface that is in a bridge makes `doctor` fail, even if the stream or PTP that names it is off. One that is a bridge itself, such as Thunderbolt Bridge, only gets a warning. It only reads.

`setup` does these steps in order:

1. Checks the driver and the interface you give it, as `doctor` does, and stops on a failure. It doesn't check the other interfaces that `ptp.json` and `streams.json` use.
2. Writes a 2-channel send stream carrying the Mac's stereo output, and turns PTP on for that interface.
3. Restarts Core Audio once.
4. Makes "AES67 Device" the default output. It does this only with `--send`, because without a send stream the Mac's sound would go nowhere. `--no-default-output` leaves the output as it is.
5. Waits up to 30 seconds for PTP to lock, then reports packets and level for each stream. Without a lock, it says what to do next, if the driver's log shows enough. The stream runs either way.

Options:

- `--receive <group>` adds a receive stream, which appears on device inputs 1 and 2.
- `--send-channels` sets the send channel count, from 1 to 128. `--receive-channels` sets the receive channel count, from 1 to 8.
- `--ptp-domain` sets the PTP domain, from 0 to 127. The default is 0.
- `--ptp-hybrid` sends Delay_Req unicast, as some grandmasters need. If four or more in a row go unanswered or can't be sent over at least 4 seconds, the driver sends them multicast until the master, grandmaster or interface changes.
- `--ptp-grandmaster` lets this Mac be the PTP master, see below. It stays on in later runs, and `setup` says so, until you give `--no-ptp-grandmaster`. Both turn PTP on, and keep the domain and the other settings in `ptp.json`.
- `--no-ptp` with a stream leaves `ptp.json` alone. If PTP is on in that file, `setup` says so and names the command that turns it off.

Most AES67 devices play a stream only if they share a PTP clock with its sender, so one device on the network has to be the PTP master. Turn that on in a mixing desk or another audio device. Only if none can do it, try the Mac as the master:

```bash
sudo aes67ctl setup --interface en0 --ptp-grandmaster
```

The Mac takes over when its PTP domain has had no master for 20 seconds, and stops when another one appears. No other device has been tried with it yet. Each restart of Core Audio, which most `aes67ctl` changes cause, interrupts the clock of the whole network. The Mac takes over again after 6 seconds without a master, and the time doesn't jump. While the Mac sleeps, the network has no clock, so keep it awake. [Docs/StreamConfig.md](Docs/StreamConfig.md#when-there-is-no-grandmaster) has the details.

Without `--send` and `--receive`, `setup` changes only PTP. The streams and the default output stay as they are:

```bash
sudo aes67ctl setup --interface en0            # turns PTP on
sudo aes67ctl setup --interface en0 --no-ptp   # turns PTP off
```

If PTP is already off, the second one changes and restarts nothing. Turning PTP on again sets domain 0 and no hybrid mode, unless you pass `--ptp-domain` and `--ptp-hybrid` again. With one of the grandmaster options, both stay as they are in `ptp.json`. Use the first one after `add receive --session`, which doesn't turn PTP on.

When there was no `streams.json`, drivers up to 0.1.0-alpha.5 saved a test receive stream on 239.1.1.1 that takes inputs 1 to 8. It stays there when you update the driver. While it is there, `setup --receive` refuses. Remove it first with `sudo aes67ctl remove 239.1.1.1 --no-restart`, then run `setup`, which restarts Core Audio.

Running `setup` again with the same group replaces that stream; other streams stay. If the stream was on another interface, `setup` and `add` name that interface: one group can't be used on two networks at once. It refuses to replace a receive stream that has another format or channel count, such as one from `add receive --session`: run the command that `setup` prints to keep that stream, or remove it first. To change a stream's group, remove the old one first, for example with `sudo aes67ctl remove 239.69.1.2 --no-restart`. Otherwise `setup` refuses, because the old stream still uses the device channels. Unless you pass `--no-ptp` or one of the grandmaster options, it also sets the domain and hybrid mode in `ptp.json` again, so pass `--ptp-domain` and `--ptp-hybrid` every time if you need them.

An AES67 send stream carries at most 8 channels. With `--send-channels` over 8, `setup` writes one stream per 8 channels, on the next device channels and the next groups after `--send`. It refuses, and writes nothing, if one of those groups already has another entry on the same port: a send stream, a receive stream, or an entry `aes67ctl` can't read. Running `setup` or `add send` again with the same `--send` group and name replaces every part. `add` with another `--name`, or aimed at a later part's group, changes only the entry on that group. `remove` on any part's group removes every part. [Docs/StreamConfig.md](Docs/StreamConfig.md) has the details.

### Adding a stream another device announces

```bash
aes67ctl browse --interface en0
sudo aes67ctl add receive --session "Stage Box 1-8" --interface en0
```

`browse` lists the streams other devices announce over SAP on the interface, as it hears them, until Ctrl-C. `--seconds` stops it sooner. Most AES67 devices announce every 30 s or so. It also lists the streams RAVENNA devices offer over mDNS, some of which don't use SAP, and asks each device for the stream's details over RTSP. A stream found in more than one way is listed once. A RAVENNA stream's details are read once, when it is found, so an edit made on the device later may not show until `browse` is run again. When `--seconds` is over, `browse` can take a few more seconds to read the RAVENNA streams already found. The RAVENNA part follows the published specification and hasn't been tried with a real RAVENNA device yet.

When a device gives a description of an audio stream that the driver can't read, `browse` names the stream and says what is wrong with the description. `add receive --session` says so too, if it finds the stream only with such a description.

`browse` also looks over mDNS for NMOS registries and devices (AMWA IS-04), reads the list of senders from each over HTTP, and then each sender's details. It only reads: it doesn't register the Mac or connect anything. It asks a registry again every 30 s, and a device's own list once, so an edit on a device without a registry may not show until `browse` is run again. It doesn't read senders over HTTPS or those that need a login, and doesn't find a registry that is only in unicast DNS. A sender that is turned off is listed too, if it has a description. This follows the published specification and hasn't been tried with a real NMOS device yet.

```
$ aes67ctl browse --interface en0
listening on en0
239.69.12.1:5004  8 ch  L24  48 kHz  1 ms  10.46.70.20  Stage Box 1-8
    will play here
239.69.12.9:5004  2 ch  L24  48 kHz  1 ms  10.46.70.31  Desk
    PTP: it follows 00-1D-C1-FF-FE-12-34-56 domain 1, and PTP is off here
    no packets in 1 s: check the sender and the address, then the switch's IGMP querier, the firewall and this terminal's Local Network permission
```

Under each stream it says what would stop it from playing on this Mac. It checks the address, format, sample rate and packet time, the PTP grandmaster and domain, whether enough device inputs are free, and whether packets arrive when it joins the group for a second. If the announcement names the device the stream comes from, only that device's packets count. It reads the PTP lock from the driver's log and the inputs from `streams.json`, again when what it read is a minute old. Each stream is checked on its own, so two that need the same free inputs can both say they will play. A sender without PTP names its own clock, as `localmac=`. That gets a line only if this Mac has a PTP lock, may have one, or may follow another clock than that stream's. For a stream that this Mac sends, it says only `sent by this Mac`.

A Dante device announces a stream only when its AES67 mode is on and it has a multicast flow with AES67 on. `browse` also looks for Dante devices over mDNS, and lists each one that announces no stream for 40 s:

```
Dante device  10.46.70.40  FOH-Console
    announces no AES67 streams: in Dante Controller, turn on its AES67 mode and add a multicast flow with AES67 on
```

In Dante Controller, AES67 mode is on the AES67 Config tab of the device's Device View, if the device supports AES67, and the device restarts to change it. This hasn't been tried with a real Dante device yet.

`add receive --session` adds the stream with that name as announced: its group, port, channel count, format and PTP clock, on the first free device inputs. It makes the same check as `browse` and prints the result, but adds the stream even if PTP doesn't match or no packets arrive. `--first-channel` places it elsewhere. It listens for 45 s, so it can tell whether another device announces the same name, and then asks for the group. Given the group as well, as in `add receive 239.69.12.1 --session "Stage Box 1-8"`, it listens for at least 3 s and stops at the first description it finds on that group. One that differs and comes later isn't seen. Leave out the group to compare all that are heard in the 45 s. After listening, it can take up to 8 s to read the streams already found over RTSP and NMOS, and it names the devices that gave no description. It finds the streams `browse` lists, over SAP, RTSP and NMOS, and says which way it found the one it adds. If the same stream has descriptions that differ, for example in the payload type, it lists them and adds nothing, unless one is a newer version of the other from the same sender.

`add receive` with only a group expects payload type 97, L24, 48 kHz and 1 ms packets. The driver drops packets with another payload type or size, so a stream that uses other values stays silent. Many devices use payload type 96 or 98. If `--session` can't find the stream, give the sender's values:

```bash
sudo aes67ctl add receive 239.69.12.1 --interface en0 --channels 8 --payload-type 98
```

`--encoding` takes `L16` or `L24`, `--rate` the sample rate in Hz, and `--packet-time` the packet time in ms, such as `0.125`. `aes67ctl` refuses values the driver can't play.

### From one Mac to another

Two Macs with this driver need no other device. The commands follow from the code, and no two real Macs have been tried with them yet. Use each Mac's own interface name in place of `en0`.

On Mac A, which sends its sound and is the PTP master:

```bash
sudo aes67ctl setup --interface en0 --send 239.69.1.2 --ptp-grandmaster
```

"AES67 Device" is then the default output on A, so A's own speakers go quiet.

On Mac B, with the name that `browse` shows for A's stream:

```bash
sudo aes67ctl setup --interface en0
aes67ctl browse --interface en0 --seconds 45
sudo aes67ctl add receive --session "Mac-A out" --interface en0
```

A's sound is then on inputs 1 and 2 of "AES67 Device" on B. You hear it only when an app on B plays those inputs to the speakers. The app needs System Settings > Privacy & Security > Microphone turned on.

For the other direction as well, B sends to another group:

```bash
# Mac B
sudo aes67ctl setup --interface en0 --send 239.69.1.1
# Mac A
sudo aes67ctl add receive --session "Mac-B out" --interface en0
```

"AES67 Device" is now the default output on both Macs. Set the app that plays the inputs to your speakers, or the sound goes back to the other Mac. Give `--ptp-grandmaster` to one Mac only. The other one follows its clock, and streams both ways need that shared clock.

### Giving a send stream's description to other equipment

Some equipment doesn't list announced streams and wants the description (SDP) pasted in. `aes67ctl sdp` prints it for a send stream, given by its name, its address or `address:port`. A unicast stream isn't announced, so this is the only way to get its description.

```bash
aes67ctl sdp "Studio-Mac out" | pbcopy
```

It is the text the driver announces, except for the version number in the `o=` line, which is the time now. It names the PTP grandmaster that the driver follows, which it reads from the driver's log, so use an administrator account. Without PTP it names no grandmaster and warns. If the driver isn't loaded, or refuses the stream (because its device channels, address or `streamID` are taken, for example), or the device's sample rate, the clock or the Mac's address isn't known, or Core Audio doesn't answer, it prints only the reason and exits with 1. macOS drops old log lines, so after a long time the clock may not be known until `sudo aes67ctl restart`. The command can't see whether the driver could start the stream, and says so. Reasons and warnings go to stderr. Paste the description again after a change of grandmaster, address or format. This hasn't been tried with real equipment yet.

### Sending and receiving at once

"AES67 Device" always has 128 inputs and 128 outputs. Only channels mapped to a stream carry audio. Unmapped inputs are silent, and audio sent to unmapped outputs is dropped. Inputs and outputs are numbered separately, so a send stream and a receive stream can both start at channel 1.

Stereo both ways:

```bash
sudo aes67ctl setup --interface en0 --send 239.69.1.2 --receive 239.69.1.1
```

Device outputs 1 and 2 go out on 239.69.1.2, and the stream on 239.69.1.1 arrives on device inputs 1 and 2. `setup` makes "AES67 Device" the default output but not the default input. Choose it as the input in System Settings > Sound or in the recording app. The app also needs System Settings > Privacy & Security > Microphone turned on. Without it the app records silence, while `aes67ctl status` shows packets and a level.

4 channels both ways:

```bash
sudo aes67ctl setup --interface en0 \
  --send 239.69.1.2 --send-channels 4 \
  --receive 239.69.1.1 --receive-channels 4
```

If you ran the stereo example first, remove its receive stream before this one, with `sudo aes67ctl remove 239.69.1.1 --no-restart`. `setup` refuses to change its channel count.

32 channels both ways, with no streams saved yet and one restart of Core Audio at the end:

```bash
sudo aes67ctl add receive 239.69.2.1 --interface en0 --channels 8 --name "Desk 1-8" --no-restart
sudo aes67ctl add receive 239.69.2.2 --interface en0 --channels 8 --name "Desk 9-16" --no-restart
sudo aes67ctl add receive 239.69.2.3 --interface en0 --channels 8 --name "Desk 17-24" --no-restart
sudo aes67ctl add receive 239.69.2.4 --interface en0 --channels 8 --name "Desk 25-32" --no-restart
sudo aes67ctl setup --interface en0 --send 239.69.1.2 --send-channels 32
```

One AES67 stream has at most 8 channels, so the sender uses four. Each `add` takes the next free inputs. `setup` writes the four send streams, on 239.69.1.2 to 239.69.1.5. To only receive, leave out its `--send` options.

To add a receive stream to an existing setup without changing the send stream:

```bash
sudo aes67ctl add receive 239.69.1.1 --interface en0 --channels 4
```

Use your receiver's group for `--send` and your sender's group for `--receive`. Between two Macs, the groups are therefore swapped on the second one. With one group for both, a Mac can receive its own sound, and `setup`, `add` and `status` say so. `aes67ctl list` shows the resulting channel mapping.

To use the 4 channels in REAPER:

1. In Preferences > Audio > Device, choose CoreAudio, then "AES67 Device", at 48000 Hz.
2. Set the input range and output range to channels 1 to 4, so track menus don't list all 128.
3. Set a track's input to Input 1 (mono) or Inputs 1/2 (stereo) to record from the network. Route a track or the master to hardware outputs 1 to 4 to send.

Because `setup --send` makes "AES67 Device" the default output, macOS system sound also plays on outputs 1 and 2. To keep it off the stream, set the Mac's output back to your speakers in System Settings > Sound. Do the same after you remove the last send stream. `remove` reminds you if "AES67 Device" is still the output.

### Seeing which channels and addresses are in use

`aes67ctl list` prints one line per stream: direction, multicast group and port, channel count, device channels, interface and session name. After the 4-channel example above:

```
$ aes67ctl list
send     239.69.1.2:5004  4 ch  outputs 1-4  en0  Studio-Mac out
receive  239.69.1.1:5004  4 ch  inputs 1-4  en0  Studio-Mac in
```

`aes67ctl status` prints the same mapping with packets per second and peak level for each group, which shows which streams are carrying audio. It doesn't listen to a unicast stream, because that could take the driver's packets, or to a disabled one.

For a receive stream, `status` counts only packets with the sender, payload type and size that the driver expects. It can't see packets that the driver drops for coming too late or too early. If the sender uses another payload type, or packets of another size, it says what differs: `payload type 98, the stream expects 97: the driver can't play it`. Packets of another size come from another channel count, sample format, sample rate or packet time. Two formats whose packets have the same size can't be told apart. To take the format from the sender's announcement, add the stream again with `add receive --session`. Without a description, add it again by its group with `--payload-type`, `--encoding`, `--rate`, `--packet-time` and `--channels`.

For a send stream, `status` counts only packets from this Mac, and names another device that sends to the same group.

A receive stream can have a source address, which `add receive --session` takes from the announcement. The driver plays only packets from that address. Both commands show it, as in `from 10.0.0.5`, and `status` counts only its packets. If only another device sends to the group, `status` says so: `no packets from 10.0.0.5, but 10.0.0.9 is sending`. If the address is wrong or the sender's has changed, run `aes67ctl add receive --session` again, with `--first-channel` set to the stream's first input. That takes the new address from the announcement and keeps the stream on the same inputs. If `--session` can't find the stream, run `sudo aes67ctl remove 239.69.12.1 --no-restart` with its group first, then add it by its group. Without the `remove`, the new stream keeps the old address and stays silent. `remove` takes every stream on that group, sent or received and on any port, so add the others again too. The new stream accepts any sender but loses the saved port, inputs and format, so give those with `--port`, `--first-channel`, `--channels`, `--payload-type`, `--encoding`, `--rate` and `--packet-time`. A trim is lost too. Versions before this check could save a wrong address and ignored it, so look at `status` after an update if a stream goes silent.

A send stream's source address is the IPv4 address of its interface (`ipconfig getifaddr en0`). Without a source address, neither command shows which device sends a receive stream.

| Command | What it does |
|---|---|
| `aes67ctl status` | Whether the driver isn't loaded or another version than the installed one is running, PTP lock since Core Audio started, or why there can be none or it isn't known (only an administrator can read the log, and macOS drops old lines), when PTP last failed to start, another PTP domain that has a master if the driver's own has none or only this Mac, whether this Mac fails to send as the grandmaster, the last grandmaster ignored because it isn't in `expectedGrandmasters` if there is no lock, and whether the path delay is being measured, then packets per second and peak level on each stream's group, from its source address if it has one. Last, whether the device is the default output, and whether its input or output is muted or at volume 0. If Core Audio doesn't answer within 5 seconds, it leaves out what it would have asked. It only listens. |
| `aes67ctl list` | The configured streams, their device channels and their source addresses. |
| `aes67ctl browse --interface en0` | The streams other devices announce over SAP, and those RAVENNA and NMOS devices offer, as they are found, and what would stop each from playing here. Also Dante devices that announce none. It runs until Ctrl-C or `--seconds`. It sends only mDNS queries, and asks RAVENNA devices for their streams' details over RTSP, and NMOS registries and devices over HTTP. |
| `aes67ctl sdp <name or address>` | The description of a send stream, to paste into other equipment. |
| `sudo aes67ctl add send\|receive <group> --interface en0` | Adds one stream. `--channels` sets its size (default 2). It goes on the first free device channels in its direction, or from `--first-channel` if given. For a receive stream, `--payload-type`, `--encoding`, `--rate` and `--packet-time` set the format (default 97, L24, 48000 and 1). |
| `sudo aes67ctl add receive --session <name> --interface en0` | Adds the receive stream with that name, as its sender describes it over SAP, RTSP or NMOS. |
| `sudo aes67ctl remove <group>` | Removes the streams on a group. On any part's group of a send split into 8-channel parts, it removes every part. |
| `sudo aes67ctl restart` | Restarts Core Audio so the driver reads its files again. |
| `aes67ctl version` | Versions of `aes67ctl`, the installed driver and the driver Core Audio is running, with the git commit each was built from. Include it in bug reports. |

The device runs at one sample rate, and `add` and `setup` write 48 kHz streams, except `add receive --session`, which keeps the announced rate, and `add receive --rate`. If a new stream would change the device's rate so that saved streams no longer play, both commands name those streams, write nothing and exit with 1.

An option or argument that a command doesn't have is an error: `aes67ctl` names it, changes nothing and exits with 2.

For scripts, `status` and `doctor` exit with 0 when they find nothing wrong, and with 1 in these cases:

- `status`: while it listened, no packets came from this Mac for an enabled send stream, or the driver can play none of those that came for a receive stream. Also if it can't use `streams.json`. It doesn't check streams that are unicast or name no interface. A silent receive stream or PTP without a lock doesn't change the exit code. Nor does a receive stream whose interface the Mac doesn't have, which gets `interface not found` on its line, or one whose interface has no address, which gets `interface has no IPv4 address`. Both make `doctor` fail. `setup` ends with the same report and returns its exit code, so it can also exit with 1 after it has set up the streams.
- `doctor`: a line starts with `FAIL`, as for a `streams.json` or `ptp.json` that it can't use. A line that starts with `warn` doesn't change the exit code. A file that it can't read without `sudo` gets a `warn` line.
- Both: the driver isn't loaded.

`add`, `remove` and `setup` restart Core Audio when they finish. Pass `--no-restart` to make several changes, then run `restart` once. `restart` doesn't change the default output, so after `setup --send` with `--no-restart`, choose "AES67 Device" in System Settings > Sound yourself. Restart as rarely as you can: on macOS 26.0.1, about 20 restarts in one session left system audio daemons using all CPU until logout.

While a send stream is configured, a background service (`com.aes67driver.keepalive`, which runs `aes67ctl keepalive`) keeps the device running and plays silence to it. Without a running client, macOS throttles the driver and send streams skip packets ([#201](https://github.com/soundsofthesir/AES67_macos_Driver/issues/201)). While it runs, the Mac doesn't go to sleep on its own, and receive streams stay joined. macOS lets you switch off background services in System Settings > General > Login Items (Login Items & Extensions on newer macOS). Leave this one on. `aes67ctl doctor` warns if a send stream is enabled and the installed service isn't running. Its log is `/var/log/aes67driver-keepalive.log`.

Receive streams join their multicast group only while an app is using the device. A switch with IGMP snooping won't forward the stream until then. Send streams start when the driver loads and send silence when nothing is playing.

On macOS 15 or later, `status`, `browse` and the tests need Local Network permission when you run them from a terminal app other than Terminal. If the app is listed in System Settings > Privacy & Security > Local Network, turn it on there. macOS allows Terminal without asking.

## Configuration

The driver reads `streams.json` and `ptp.json` from `/Library/Application Support/AES67Driver/` when Core Audio loads it. [Docs/StreamConfig.md](Docs/StreamConfig.md) describes both files, for editing by hand. `ptp.json` also takes optional [servo settings](Docs/StreamConfig.md#servo-settings), for networks where PTP doesn't lock or keeps losing lock.

With PTP on, the driver log says `PTP: locked to grandmaster` once it locks. If it logs `PTP: no PTP multicast from the network`, nothing has come for 10 seconds or more and the driver is joining the PTP group again. If that line comes back every few minutes, something keeps stopping PTP on its way to the Mac, most likely the switch (see [Known limitations](#known-limitations)); [Docs/StreamConfig.md](Docs/StreamConfig.md#when-ptp-goes-quiet) says what to check. `PTP: no master on domain 0; Announces on domain 1` means that the master uses another domain than `ptp.json`; [Docs/StreamConfig.md](Docs/StreamConfig.md#when-the-master-is-on-another-domain) says more. Lines that start `PTP: path delay:` say whether the master answers the driver's Delay_Req; [Docs/StreamConfig.md](Docs/StreamConfig.md#path-delay-messages) says what to check for each.

## Testing tools

- CI (`.github/workflows/ci.yml`) builds and runs `ctest` on macOS in Release (universal), with AddressSanitizer + UndefinedBehaviorSanitizer (`-DAES67_SANITIZE=ON`) and with ThreadSanitizer (`-DAES67_SANITIZE_THREAD=ON`). On Linux it runs the tests that need no Apple frameworks with both sanitizers (`Tests/Linux/run-portable-tests.sh`) under both g++ and clang++.
- CI also checks that the driver bundle is universal with a macOS 13 minimum and that its version matches `VERSION.txt`, installs it into a temporary `DESTDIR` to check the layout, builds the unsigned `.pkg` and inspects its payload, and measures coverage of the portable suite. A lint job runs shellcheck, actionlint, whitespace checks and SwiftLint, and a separate job runs `clang-tidy` on changed lines; CodeQL and OpenSSF Scorecard run separately.
- A PR starts only the macOS jobs that can test its changes (`.github/scripts/ci-jobs.sh` has the rules, and a path without a rule runs everything), and a draft PR starts none until it is marked ready for review. When a PR that is ready changes only text, the Linux tests don't run either. CodeQL analyses the C++ code after a merge and weekly.
- CI sets `AES67_TEST_RELAXED_TIMING=1`, which widens the tests' limits on timing accuracy (PTP phase, packet departure times, and how many packets a sender gets out in a set time) for shared runners. Ordering and continuity checks don't change. Receive tests excuse only packets their own sender sent late, or that the driver counted as written after playout.
- `Tests/Fuzz/run-fuzzers.sh` fuzzes the parsers that read network packets and config files (RTP, RTCP, PTP, SAP, SDP, RTSP, NMOS, `streams.json`, `ptp.json`), and what a receive stream and the PTP receiver do with a series of packets, with libFuzzer on Linux. CI replays `Tests/Fuzz/corpus` on every PR that changes more than text, and fuzzes each target for 5 minutes on every core nightly (`.github/workflows/fuzz.yml`). The nightly run keeps the corpus it grows and opens an issue when it finds a crash.
- `ctest` runs the tests, one of which checks the driver bundle's signature. A test that can't make all its checks on this Mac prints `SKIPPED:` with the reason, and `ctest` lists it as skipped. Network tests take a resource lock, so `ctest -j` runs the rest of the suite in parallel. Tests that send audio, SAP or PTP packets stay on your machine and never reach the network. Multicast tests fail if the 224.0.0.0/4 route goes through a VPN interface (check `netstat -rn -f inet | grep 224`), or if the terminal app running them lacks Local Network permission (System Settings > Privacy & Security > Local Network).
- `LoadTest` runs up to 16 send and 16 receive streams of 8 channels (128 channels each way) on this Mac and reports CPU, packet loss, IO underruns and thread wake times. `.github/workflows/load-test.yml` runs it nightly; [Docs/LoadTest.md](Docs/LoadTest.md) says how to run it yourself.
- `AES67TestSender` sends a test tone **onto your network** (default 239.1.1.1:5004).
- `AES67ClockProbeClient` measures the device's clock and checks the audio is continuous. Build it with `-DBUILD_SPIKES=ON`.
- Driver logs go to the unified log: `sudo log show --info --predicate 'subsystem == "com.aes67driver"'`, or `/usr/bin/log stream --info` with the same predicate to watch live. If a stream is silent, look for a line with its name and `isn't running:` or `RTP: no packet yet for`. When a stream loses, refuses or plays too late some of its packets, or fails to send them, its counts go there on a line that starts with `Stream counters:`, at most once a minute. The line also says how close packets came to their deadlines: for a receive stream, how many ms before its playout time each packet arrived (the margin, 0 or less is too late), and for a send stream, how many ms after its due time each packet was handled.

## Project layout

```
Driver/          Core Audio device and IO
NetworkEngine/   RTP send/receive, media clock, SAP, stream management
Shared/          Common types
Tools/           aes67ctl, test sender, receiver and probes
Tests/           Test suites
Docs/            Design plan and investigation write-ups
Installer/       Installer package scripts
Examples/        Channel mapper and SDP parser examples
ManagerApp/      SwiftUI app (not yet connected); Docs/Translation.md says how to translate it
```

## Contributing

Hardware test reports are the most useful thing right now, especially with Dante, RAVENNA or other AES67 gear. [Docs/HardwareTesting.md](Docs/HardwareTesting.md) says what to test and how to report it. Bug reports with steps to reproduce are welcome too. [CONTRIBUTING.md](CONTRIBUTING.md) says how to build, test and send a change.

## License

[MIT](LICENSE). Releases made before the change from GPL-3.0 stay under GPL-3.0. Uses [libASPL](https://github.com/gavv/libASPL) (MIT).

## Thanks

- [libASPL](https://github.com/gavv/libASPL)
- [marcnnn's fork](https://github.com/marcnnn/AES67_macos_Driver), whose testing with a Behringer WING led to the SAP support and several fixes
