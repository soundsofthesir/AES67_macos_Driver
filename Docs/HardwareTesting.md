# Testing with real hardware

This guide is for anyone with a Mac and Dante, RAVENNA or other AES67 gear. You don't need to be a developer. Do as much or as little as you like: one test with one device is a useful report.

Use a test network or a quiet day, not a live show. The tests restart Core Audio, which stops all sound on the Mac for a moment, and the driver sends packets onto the network. Get the permission of whoever runs the network.

## Before you start

1. Connect the Mac by cable. Turn Wi-Fi off for the test.
2. Install the latest [release](https://github.com/soundsofthesir/AES67_macos_Driver/releases), or [build](../README.md#building) current `main`. The packet loss counts and `aes67ctl browse` need a version after 0.1.0-alpha.5. `aes67ctl version` shows what you have.
3. Find the name of the network interface: run `networksetup -listallhardwareports` in Terminal and look for the `Device:` line under your Ethernet adapter. This guide uses `en7`. Put your own name in its place.
4. Allow Terminal to use the network: System Settings > Privacy & Security > Local Network.
5. Run the checks, and fix anything marked `FAIL`:

   ```bash
   aes67ctl doctor --interface en7
   ```

6. Download the report script. It is short, so you can read it before you run it. The repository has it in `Tools`.

   ```bash
   cd ~/Downloads
   curl -fLO https://raw.githubusercontent.com/soundsofthesir/AES67_macos_Driver/main/Tools/hardware-report.sh
   ```

Write these down for the report:

- The device, its firmware version, and whether its AES67 mode is on. In Dante Controller that is on the AES67 Config tab of the Device View.
- The switch model.
- Whether IGMP snooping is on, and whether something on the network is the IGMP querier. With snooping on and no querier, audio and PTP stop after a few minutes.
- Whether Energy Efficient Ethernet (EEE, "green Ethernet") is off on the switch. It can delay packets.
- Which device is the PTP grandmaster, and its PTP domain. For Dante's AES67 mode that is normally domain 0.

## The report script

Run it after each test, while the log is fresh. macOS drops part of the driver's log within hours.

```bash
bash ~/Downloads/hardware-report.sh --interface en7
```

It makes a new folder on your Desktop each time, with:

- `report.txt`: macOS version, Mac model, network link, driver version, checks, streams, PTP state and `ptp.json`
- `driver.log`: the driver's log for the last 60 minutes. Use `--minutes 180` for a longer test.

It changes no settings and uploads nothing. It asks for your password only if you add `--capture`. Use an administrator account, because macOS doesn't let others read the log.

**Read the files before you post them.** They hold network addresses, and device and stream names. PTP clock names contain a device's hardware address.

## Receive test: device to Mac

1. Send a steady tone from the device. If you can, use the same group address for all your tests.
2. See what the Mac hears:

   ```bash
   aes67ctl browse --interface en7 --seconds 45
   ```

   Keep the lines about your stream for the report.
3. Set the stream up, with its own address and channel count:

   ```bash
   sudo aes67ctl setup --interface en7 --receive 239.69.1.1 --receive-channels 2 --no-default-output
   ```

   Add `--ptp-domain` if the domain isn't 0.
4. Choose "AES67 Device" as the input in your recording app and record for at least 10 minutes. The Mac joins the stream only while an app uses the device.
5. Stop, run the report script, and listen to the recording for clicks and gaps.
6. Look in `driver.log` for lines with `Stream counters:`. They appear only when something went wrong, and the numbers count up from when the Mac joined the stream. With a version that has the counts, no such line means the driver counted no problems.

| The line says | What happened |
|---|---|
| `lost` | Packets that never arrived. |
| `late` | Packets that arrived after their time to play, so they played as silence. |
| `read too late to play` | Packets that arrived in time, but the Mac was too slow to use them. |
| `from another sender` | Another device sends to the same address. |
| `input had audio missing in N IO cycles` | N times, the app got a buffer with a gap. This one counts from when the driver started. |

A few hours is even more useful than 10 minutes ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)). So are 8 channels.

## Send test: Mac to device

1. Set the stream up. Dante devices need an address that starts with 239.69.

   ```bash
   sudo aes67ctl setup --interface en7 --send 239.69.1.2 --no-default-output
   ```

2. Choose "AES67 Device" as the output in your audio app, play to outputs 1 and 2, and select the Mac's stream on the device. In Dante Controller it appears among the transmitters.
3. Listen for 10 minutes. Note whether it plays, and any clicks or dropouts.
4. For a Dante receiver, set its latency to 2 ms if it offers that, and play for at least 2 minutes. That is 120,000 packets at the usual 1 ms per packet. Note any late or lost packets that Dante Controller shows.
5. If another device on the same grandmaster can send too, play the same click through both and record both on the receiver. Measure the gap between the two clicks at the start and again after 10 minutes. The gap should not change. Report both numbers in samples.
6. Run the report script. For a stream you send, a `Stream counters:` line shows packets that the Mac `failed to send` or `skipped`.

## PTP tests

`setup` turns PTP on. The log lines below are in `driver.log`. To watch them live, run this in a second Terminal window:

```bash
/usr/bin/log stream --info --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: "'
```

`aes67ctl status` shows the last state. The driver doesn't log its offset from the grandmaster, so report how often it locks and loses lock, and the path delay on each `locked` line.

1. **Time to lock.** Run `sudo aes67ctl restart`. The time from `PTP: servo window` to `PTP: locked to grandmaster` is the time to lock. Up to a minute is normal. If it doesn't lock, see [the PTP messages](StreamConfig.md#path-delay-messages). Some grandmasters need `--ptp-hybrid` on the `setup` command.
2. **Long run.** Leave it locked for an hour or more. Note every `PTP: not locked` line.
3. **Grandmaster away for 30 seconds.** Do this with only one possible grandmaster on the network. Unplug the grandmaster, not the Mac, then plug it in again. The Mac should keep its lock, with no `not locked` line. A `no PTP multicast from the network` line is normal here.
4. **Grandmaster away for 3 minutes.** The Mac should let go after about a minute, with a `not locked` line, and lock again after the grandmaster returns. Note both times.
5. **Another grandmaster takes over.** With two devices that can be the grandmaster, unplug the active one. The Mac should lock to the other, and the `locked` line names it. Then plug the first one in again. Note how long each change took and what you heard.
6. **A jump in the grandmaster's time.** Only if your grandmaster lets you set its time or offset. Move it by a known amount. Report the amount, how long the Mac took to lock again and what you heard.

Restart Core Audio as little as you can. About 20 restarts in one session have left macOS audio services using all of the CPU until logout.

## Recording network packets

This helps when a stream doesn't play or PTP doesn't lock.

```bash
bash ~/Downloads/hardware-report.sh --interface en7 --capture 60 --group 239.69.1.2
```

It asks for your password, because macOS lets only an administrator record packets. It adds these files to the folder:

- `ptp-sap.pcap`: 60 seconds of PTP (UDP ports 319 and 320) and stream announcements (SAP, UDP port 9875)
- `rtp-headers.pcap`: 60 more seconds, with only the packet headers of the stream on the `--group` address. Add `--port` if it isn't 5004. For a stream you receive, keep your recording app running, or the switch may not send it.
- `browse.txt`: the streams `aes67ctl browse` found meanwhile

**Don't post packet captures in public without checking them.** They hold the network and hardware addresses of every device in them. The script leaves the audio out, but a capture made any other way, for example in Wireshark or with plain `tcpdump`, contains the audio itself, and anyone who has the file can play it. Say in your report that you have a capture, and we will agree on how to share it.

To make the same PTP and SAP capture by hand:

```bash
sudo tcpdump -i en7 -n -w ~/Desktop/ptp-sap.pcap 'udp port 319 or udp port 320 or udp port 9875'
```

Stop it with Ctrl-C. For a stream, the `-s 54` keeps the audio out:

```bash
sudo tcpdump -i en7 -n -s 54 -w ~/Desktop/rtp-headers.pcap 'udp and dst host 239.69.1.2 and dst port 5004'
```

### Reading a capture in Wireshark

[Wireshark](https://www.wireshark.org) is free. Open a file and type one of these in the filter bar:

| Filter | What to look for |
|---|---|
| `ptp.v2.messagetype == 0xb` | Announce. Open one to see the grandmaster's identity and the domain. Two identities in one domain mean two grandmasters. |
| `ptp.v2.messagetype == 0x0` | Sync. They should come at a steady rate. |
| `ptp.v2.messagetype == 0x1` | Delay_Req, the Mac's question to the grandmaster. |
| `ptp.v2.messagetype == 0x9` | Delay_Resp, the answer. If there are none, the grandmaster doesn't answer the Mac. |
| `sap` | Stream announcements. Open one to see the stream's SDP: address, format and clock. |
| `ip.dsfield.dscp == 46` | Packets with the priority mark for PTP. The Mac's PTP packets should be here. Its audio has 34. |

For a stream, right-click a packet, choose Decode As, and set the UDP port to RTP. Then open Telephony > RTP > RTP Streams. `Lost` should be 0. `Max Delta` is the longest gap between two packets. With 1 ms packets it should stay near 1 ms, and well below the receiver's latency.

## Measuring `kernelSendTime`

This one is for people who are comfortable in Terminal. `kernelSendTime` is a setting in [`ptp.json`](StreamConfig.md#ptpjson), off by default. It changes how the driver notes the time at which it sends a Delay_Req. We need numbers from real hardware to decide whether it should be on. The risk is a note that is too late: the path delay then looks too short, and the clock is off while the driver says it is locked.

You need a wired network and a grandmaster that answers multicast Delay_Req. `ptp.json` must have `"hybrid": false`, because the setting has no effect on unicast requests.

### Path delay with the setting off and on

1. Keep a copy of the file:

   ```bash
   sudo cp "/Library/Application Support/AES67Driver/ptp.json" ~/Desktop/ptp-before.json
   ```

2. Turn the setting off and restart:

   ```bash
   sudo plutil -replace kernelSendTime -bool false "/Library/Application Support/AES67Driver/ptp.json"
   sudo aes67ctl restart
   ```

3. Check that the driver took it. The line should end with `t3 from user space`, or with `t3 from kernel loopback` when the setting is on:

   ```bash
   /usr/bin/log show --last 5m --info --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: on"'
   ```

4. Wait until `aes67ctl status` says `locked`, and write down the path delay on that line.
5. Do steps 2 to 4 again with `true` in place of `false`.
6. Repeat until you have three numbers for each, taking turns between off and on. That is six restarts.
7. With the setting on, leave it for 10 minutes. Note any `not locked` line, and any `PTP: path delay: answers refused` line that says `the delay is zero or less`.

The path delay differs from one lock to the next anyway, so also do the next part. If the switch or another PTP device shows its own path delay to the same grandmaster, report that too.

### Whether the note is late

The driver takes its note when macOS hands it back a copy of its own packet, on the interface `lo0`. Recording both interfaces at once shows how that compares with the time the packet went to the network adapter. The setting can be on or off for this.

1. In one Terminal window:

   ```bash
   sudo tcpdump -i en7 -n -c 120 -w ~/Desktop/delay-en7.pcap "udp dst port 319 and src host $(ipconfig getifaddr en7)"
   ```

2. At the same time, in a second window:

   ```bash
   sudo tcpdump -i lo0 -n -c 120 -w ~/Desktop/delay-lo0.pcap "udp dst port 319 and src host $(ipconfig getifaddr en7)"
   ```

3. Both stop after 120 requests, about 2 minutes at one a second. Press Ctrl-C if they don't. If the `lo0` file is empty, say so in the report.
4. Open both in Wireshark and set View > Time Display Format > Time of Day and Microseconds. Find requests with the same `sequenceId` in both files, and subtract the `en7` time from the `lo0` time. A result above zero means that the note can be late by about that much. Report the smallest, the middle and the largest of at least 20.

These times are close to the driver's own but not the same, so they show the size of the error, not its exact value. The driver also ignores a note from after its send call has finished, which these files don't show. A capture from a switch's mirror port, on a recorder with hardware timestamps, is better evidence if you have one.

Put your settings back when you are done:

```bash
sudo cp ~/Desktop/ptp-before.json "/Library/Application Support/AES67Driver/ptp.json"
sudo aes67ctl restart
```

Post the numbers in [#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143), with the Mac model, macOS version, network adapter and grandmaster.

## Sending the results

Fill in the [hardware test report](https://github.com/soundsofthesir/AES67_macos_Driver/issues/new?template=hardware-report.yml) form, one for each device. Reports of things that work are as useful as reports of things that don't.

To take the test streams off the Mac again, run `aes67ctl list`, then `sudo aes67ctl remove` with each address.

## Compatibility table

Each row comes from a report.

| Device | Firmware | Direction | Stream | PTP | Driver | Result |
|---|---|---|---|---|---|---|
| Riedel (model not recorded) | Not recorded | Device to Mac | 1 ch, L24 | With and without | Before 0.1.0-alpha.1 | Played, no loss in 10 minutes |
| Riedel Artist | Not recorded | Mac to device | 1 ch, L24, 48 kHz, 1 ms | On | Before 0.1.0-alpha.1 | Played |
