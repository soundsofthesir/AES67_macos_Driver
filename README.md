# AES67 macOS Audio Driver

[![CI](https://github.com/soundsofthesir/AES67_macos_Driver/actions/workflows/ci.yml/badge.svg)](https://github.com/soundsofthesir/AES67_macos_Driver/actions/workflows/ci.yml)

A free, open-source driver that sends and receives AES67 network audio on a Mac. It adds a sound device, "AES67 Device", with 128 inputs and 128 outputs that any Core Audio app can use. It needs no kernel extension and no change to the Mac's security settings.

> **Experimental.** Don't use it for a live show.

## Status

- **Tried on real equipment:** one channel each way with an AES67 intercom system, with PTP, in runs of about 15 minutes. That was before the first release.
- **0.1.0-alpha.7:** installed in virtual machines only, not on a real Mac yet.
- **0.1.0-alpha.6:** installed on one Apple Silicon Mac with macOS 27. An app played through the device normally, with no network stream running.
- **Tried only in virtual machines:** AES67 Manager with its first start, settings and changes to streams, and two fixes of 0.1.0-alpha.7. One is for a fault of 0.1.0-alpha.5 and 0.1.0-alpha.6 that stopped the sound while a stream was received, the other for programs that went silent after a busy moment.
- **Not tried:** Dante and RAVENNA devices, streams of more than one channel and runs of several hours on real equipment, and the driver on Intel Macs, macOS 13 or macOS 14.

[What has been tested](Docs/TestStatus.md) has the details.

### Eight hours of sound

On 26 December 2026 two virtual Macs sent each other sound for 8 hours, with 2 and 16 channels each way, at 48 kHz and with PTP. The driver passed. **One of seven checks failed, the memory of AES67 Manager.**

| | Result |
|---|---|
| Crashes and restarts of the driver | none |
| Packets lost | 0 of 172.8 million |
| Sound that arrived exact | 99.99998% of 49.7 billion samples |
| Silence | once, 1 ms on one Mac and 8 ms on the other, when the computer that ran both was late |
| PTP | locked in all 57,100 readings |
| **Memory of AES67 Manager** | **failed:** grew from 40 to 176 MB on one of the two Macs |

0.1.0-alpha.7 limits that growth. We froze the app on purpose for about five minutes. With this change it grew by 0.7 KB a second, without it by 9.2 KB. We haven't proved that a frozen app was the cause in the 8 hours. With its window open, the app used about 3.1% of one processor core with this change and 2.8% without it. We compared four launches in a virtual machine, and it used more in three and less in one, so a small cost is likely but not proven.

These were virtual machines, not real hardware, and the 8 hours ran on a build from shortly before 0.1.0-alpha.7 with the same driver.

[Full details of the test](Docs/StabilityTest.md)

## Installing

You need macOS 13 or later, on Apple Silicon or Intel.

1. If you are updating, read [Updating](#updating) first.
2. Download the latest `.pkg` from [Releases](https://github.com/soundsofthesir/AES67_macos_Driver/releases) and double-click it. It is signed and notarized. Core Audio restarts at the end, so all sound on the Mac stops for a moment.

The package installs the driver, the AES67 Manager app, the `aes67ctl` command, the `aes67driver-report` command that collects files for a bug report, and a background service that keeps send streams running. Leave that service on in System Settings > General > Login Items & Extensions, or send streams can lose packets. To remove it all, run `sudo aes67driver-uninstall`. It asks whether to delete the app and your settings too.

To hear about new releases, open the [project on GitHub](https://github.com/soundsofthesir/AES67_macos_Driver), choose Watch > Custom > Releases, and GitHub tells you about each one. `aes67ctl version` shows which build you have. 0.1.0-alpha.8 is build 26, 0.1.0-alpha.7 is build 25, and 0.1.0-alpha.6 is build 24.

### Updating

Your streams and PTP settings stay. **The sound can be louder after the update**, because the device starts at 0 dB and not muted each time Core Audio restarts. If you turned down or muted "AES67 Device", turn down the receiving equipment before you update. If you turned down its input, recordings get louder too.

From 0.1.0-alpha.6 or earlier, receivers can get each stream twice for up to 5 seconds during the update.

From 0.1.0-alpha.5 or earlier, also read [these points](Docs/StreamSetup.md#updating-from-010-alpha5-or-earlier). A stream you edited by hand can start by itself or go silent.

## Setting up a stream

Connect the Mac to the AES67 network by cable. Most AES67 devices play a stream only if they share a PTP clock with its sender, so turn on a PTP master in a mixing desk or another audio device.

### With AES67 Manager

The app is in the Applications folder, from 0.1.0-alpha.7 on. Only an administrator of the Mac can change streams.

1. Open it. With nothing set up yet, it asks for the network and the clock. "Set up" needs your password and restarts Core Audio.
2. **To receive,** click "Add" beside Receive. Choose a stream under "On the network" and click its "Add". Then choose "AES67 Device" as the input in your recording app.
3. **To send,** click "Add" beside Send, check the name, the channels and the sound, and click "Start sending". "All Mac sound" makes "AES67 Device" the Mac's output, so the Mac's own speakers go quiet. Turn down the receiving equipment first, because the device's volume starts at 0 dB.

To change the network, the clock or the receive latency later, open the app's Settings.

### With aes67ctl in Terminal

1. Find the name of the network port. Run `networksetup -listallhardwareports` and look for `Device:` under your Ethernet adapter. The examples use `en0`, which is often Wi-Fi on a MacBook.
2. Check the Mac, and fix any line that starts with `FAIL`:

   ```bash
   aes67ctl doctor --interface en0
   ```

3. Send or receive, as below. Turning PTP on restarts Core Audio.
4. Run `aes67ctl status`. It shows whether PTP is locked, and the packets and level of each stream.

**To send the Mac's sound,** pick a multicast address that nothing else uses. For Dante it has to start with 239.69 by default.

```bash
sudo aes67ctl setup --interface en0 --send 239.69.1.2
```

This sends outputs 1 and 2, turns PTP on and makes "AES67 Device" the Mac's output, so the Mac's own speakers go quiet. Add `--no-default-output` to leave the output as it is. Then select the stream on the receiving device.

**To receive a stream,** see what the network has, then add a stream by its name and turn PTP on:

```bash
aes67ctl browse --interface en0 --seconds 45
sudo aes67ctl add receive --session "Stage Box 1-8" --interface en0 --no-restart
sudo aes67ctl setup --interface en0
```

Replace "Stage Box 1-8" with the name that `browse` shows. `add` can listen for up to 45 seconds, then prints which inputs the stream uses. A line saying that PTP is off is expected until the last command.

Choose "AES67 Device" as the input in your recording app. The app needs System Settings > Privacy & Security > Microphone turned on, or it records silence.

If the PTP master isn't on domain 0, add `--ptp-domain` to `setup`. Some masters also need `--ptp-hybrid`. Give both again each time you run `setup`.

## Common tasks

| To do this | Read |
|---|---|
| Receive a stream that `browse` doesn't list | [Adding a stream another device announces](Docs/StreamSetup.md#adding-a-stream-another-device-announces) |
| Send and receive at once, or use more channels | [Sending and receiving at once](Docs/StreamSetup.md#sending-and-receiving-at-once) |
| Connect two Macs | [From one Mac to another](Docs/StreamSetup.md#from-one-mac-to-another) |
| Paste a stream's description (SDP) into other equipment | [Giving a send stream's description to other equipment](Docs/StreamSetup.md#giving-a-send-streams-description-to-other-equipment) |
| Make one stream louder or quieter | [Level trim](Docs/StreamConfig.md#level-trim) |
| Change the receive latency, 8 ms by default | [Latency](Docs/StreamConfig.md#latency) |
| Give the device another name | [Device and channel names](Docs/StreamConfig.md#device-and-channel-names) |
| Find out why a stream is silent | [What `list` and `status` show](Docs/StreamSetup.md#seeing-which-channels-and-addresses-are-in-use), then [Files and log messages](Docs/StreamSetup.md#files-and-log-messages) |
| Look up a command | [Commands](Docs/StreamSetup.md#commands) |
| Install the driver on many Macs | [Setting up many Macs](Docs/ManagedMacs.md) |
| Edit the settings files by hand | [streams.json and ptp.json](Docs/StreamConfig.md) |

### Seeing which channels and addresses are in use

```
$ aes67ctl list
send     239.69.1.2:5004  4 ch  outputs 1-4  en0  Studio-Mac out
receive  239.69.1.1:5004  4 ch  inputs 1-4  en0  Studio-Mac in
```

To remove a stream, run `sudo aes67ctl remove` with its address. [More about `list` and `status`](Docs/StreamSetup.md#seeing-which-channels-and-addresses-are-in-use).

### When no device can be the PTP master

The Mac can be the master with `--ptp-grandmaster`. Don't use this if one of your devices can do it. No other device has been tried with it yet, each restart of Core Audio interrupts the clock of the whole network, and the clock stops while the Mac sleeps. [PTP](Docs/StreamSetup.md#ptp) says how to turn it on.

## Known limitations

- Don't share the AES67 port with Internet Sharing. The switch can stop sending audio and PTP to the Mac after about 4 minutes.
- A stream carries at most 8 channels when the Mac sends it, and fewer at 88.2 kHz and up. `setup` splits a wider send into several streams.
- With more than 8 streams each way, packets can arrive late and play as silence. This was seen on GitHub's virtual machines with 3 cores. A Mac with 18 cores didn't have it in a [test inside the Mac](Docs/LoadTest.md#on-a-real-mac), without a network card.
- All streams run at one sample rate. Without PTP, senders on different clocks drift apart and the sound can jump.
- PTP can say that it is locked while the Mac's time is more than 0.1 ms off, mostly for seconds and sometimes for minutes. [Locked and unlocked](Docs/StreamConfig.md#locked-and-unlocked) says what the driver checks and what it can't see.
- Each change to PTP restarts Core Audio, which stops all sound on the Mac for a moment. So does each change to the streams in releases up to 0.1.0-alpha.6. Restart as rarely as you can.
- The Mac doesn't go to sleep on its own while a send stream is set up.
- Some apps can't open a device with 128 channels.

The [full list](Docs/TestStatus.md#known-limitations) has the numbers and the less common ones. The [roadmap](Docs/Roadmap.md) says what is planned.

## How to help

Test reports from real equipment help most, above all with Dante, RAVENNA or other AES67 gear. One test with one device is a useful report. The [hardware test guide](Docs/HardwareTesting.md) says what to test and how to report it.

Report other problems in [issues](https://github.com/soundsofthesir/AES67_macos_Driver/issues), with the steps that show them and the output of `aes67ctl version`. Report a security problem in private, as [SECURITY.md](SECURITY.md) says.

## Building

[CONTRIBUTING.md](CONTRIBUTING.md#build) says how to build the driver, test it and send a change.

## License

[MIT](LICENSE). Releases made before the change from GPL-3.0 stay under GPL-3.0. Uses [libASPL](https://github.com/gavv/libASPL) (MIT).

Thanks to [marcnnn's fork](https://github.com/marcnnn/AES67_macos_Driver), whose testing with a Behringer WING led to the SAP support and several fixes.
