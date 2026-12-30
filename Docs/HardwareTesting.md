# Testing with real hardware

This guide is for anyone with a Mac and Dante, RAVENNA or other AES67 gear. You don't need to be a developer. Do as much or as little as you like: one test with one device is a useful report.

Use a test network or a quiet day, not a live show. The tests restart Core Audio, which stops all sound on the Mac for a moment, and the driver sends packets onto the network. Get the permission of whoever runs the network.

## Before you start

1. Install the latest [release](https://github.com/soundsofthesir/AES67_macos_Driver/releases), or [build](../CONTRIBUTING.md#build) current `main`. Then see whether it has the newer features:

   ```bash
   aes67ctl help | grep "aes67ctl browse"
   ```

   If that prints a line, you have them, as with 0.1.0-alpha.6. If it prints nothing, you have an older version, such as 0.1.0-alpha.5. You can still do most of the tests with it. The parts marked **Newer version:** say what to do instead. The version number doesn't tell you, because it can be the same for both.
2. See whether you have the report script. Releases after 0.1.0-alpha.6 install it as a command:

   ```bash
   command -v aes67driver-report
   ```

   If that prints nothing, download the script. You can read it before you run it. Then type `bash ~/Downloads/hardware-report.sh` wherever this guide says `aes67driver-report`.

   ```bash
   cd ~/Downloads
   curl -fLO https://raw.githubusercontent.com/soundsofthesir/AES67_macos_Driver/main/Tools/hardware-report.sh
   ```

   If you want to [read packet captures](#reading-a-capture-in-wireshark) yourself, download [Wireshark](https://www.wireshark.org) now too. It is optional.
3. Connect the Mac to the AES67 network by cable. Turn Wi-Fi off for the test.
4. Find the name of the network interface: run `networksetup -listallhardwareports` in Terminal and look for the `Device:` line under your Ethernet adapter. This guide uses `en7`. Put your own name in its place.
5. On macOS 15 or later, if you use a terminal app other than Terminal, turn it on in System Settings > Privacy & Security > Local Network if it is listed there, or allow it when macOS asks. macOS allows Terminal without asking.
6. Run the checks, and fix anything marked `FAIL`:

   ```bash
   aes67ctl doctor --interface en7
   ```

Write these down for the report:

- The device, its firmware version, and whether its AES67 mode is on. In Dante Controller that is on the AES67 Config tab of the Device View. To send to the Mac, the device also needs a multicast flow with AES67 on.
- The switch model.
- Whether IGMP snooping is on, and whether something on the network is the IGMP querier. With snooping on and no querier, audio and PTP stop after a few minutes.
- Whether Energy Efficient Ethernet (EEE, "green Ethernet") is off on the switch. It can delay packets.
- Which device is the PTP grandmaster, and its PTP domain. For Dante's AES67 mode that is normally domain 0.

## The report script

Run it after each test, while the log is fresh. macOS drops part of the driver's log within hours.

```bash
aes67driver-report --interface en7
```

It makes a new folder on your Desktop each time, with:

- `report.txt`: macOS version, Mac model, network link, versions of the driver and AES67 Manager, checks, streams, PTP state, `streams.json` and `ptp.json`. It also has the names of Core Audio's crash reports and whether each mentions this driver, but not what is in them ([what to do with one](StreamSetup.md#if-core-audio-crashes)), the names of the app's crash reports, and the last lines of the keepalive service's log file, which versions up to 0.1.0 alpha 5 write. **Newer version:** the description (SDP) of each stream you send.
- `driver.log`: all of the driver's log for the last 60 minutes. Before that, it has only the more important lines, the driver's notices, back to the start of Core Audio but at most 24 hours. The end of `report.txt` says which times it covers. For a longer test, give its length in minutes, such as `--minutes 180`. The most is 1440. **Newer version:** the keepalive service's messages are in it too.

The script can take a few minutes if Core Audio has run for days. It stops a search of the log that takes too long, and `report.txt` says so. It changes no settings and uploads nothing. It asks for your password only if you add `--capture`. Use an administrator account, because macOS doesn't let others read the log.

**Read the files before you post them.** They hold network addresses, and device and stream names. PTP clock names contain a device's hardware address, and the Mac's own if it is the grandmaster. The script leaves out the user names, descriptions and attributes in `streams.json` and in the descriptions of your streams, and the whole file if it can't be read as JSON. The clocks that other devices name for their streams stay in. The streams that `setup` makes are named after the Mac, which often has a person's name in it. Other devices on the network see that name too.

## Receive test: device to Mac

1. Send a steady tone from the device. If you can, use the same group address for all your tests.
2. **Newer version:** see what the Mac hears.

   ```bash
   aes67ctl browse --interface en7 --seconds 45
   ```

   Keep the lines about your stream for the report. Without `browse`, look up the stream's address, port and channel count on the device or in its control software, and put those in the report.
3. Run `aes67ctl list`. If it shows a stream on 239.1.1.1, remove it. Versions up to 0.1.0-alpha.5 add this test stream on a new install, it stays after an update, and `setup` refuses a receive stream while it is there.

   ```bash
   sudo aes67ctl remove 239.1.1.1 --no-restart
   ```

4. Set the stream up. **Newer version:** if `browse` lists the stream, add it with the name `browse` shows. This takes its format from the sender. Then turn PTP on:

   ```bash
   sudo aes67ctl add receive --session "NAME" --interface en7 --no-restart
   sudo aes67ctl setup --interface en7
   ```

   If `browse` doesn't list it, or you have an older version, give the address and channel count yourself:

   ```bash
   sudo aes67ctl setup --interface en7 --receive 239.69.1.1 --receive-channels 2 --no-default-output
   ```

   Add `--port` if the port isn't 5004.

   This second way works only for payload type 97, L24, 48 kHz and 1 ms packets. Many devices use payload type 96 or 98, and then the recording is silent. **Newer version:** `aes67ctl status` names the payload type that arrives. Use it to replace the stream, for example:

   ```bash
   sudo aes67ctl add receive 239.69.1.1 --interface en7 --channels 2 --payload-type 98
   ```

   Give `--port` again if you used it. If the device sends another format, add what differs: `--encoding L16`, `--rate` in Hz, such as `--rate 96000`, or `--packet-time` in ms, such as `--packet-time 0.125`.

   An older version can't play such a stream, so set the device to 97 if it lets you.

   Either way, add these to `setup` if you need them: `--ptp-domain` if the PTP domain isn't 0, and `--ptp-hybrid` if the grandmaster needs it (see [PTP tests](#ptp-tests)).
5. Choose "AES67 Device" as the input in your recording app. Allow the app to use the microphone when macOS asks, or turn it on in System Settings > Privacy & Security > Microphone. Without that it records silence, and the report looks healthy. Check that its level meter moves on the stream's inputs, and record for at least 10 minutes. The Mac joins the stream only while an app uses the device.
6. Stop, run the report script, and listen to the recording for clicks and gaps.
7. **Newer version:** look in `driver.log` for lines with `Stream counters:`. They appear only when something went wrong, and the numbers count up from when the Mac joined the stream. No such line is a good result only if the recording has the tone. If it is silent, look for the lines [below the table](#if-the-recording-is-silent). An older version never writes these lines, so report what you heard in the recording. To count lost packets with an older version, [record the packets](#recording-network-packets) and read `Lost` in Wireshark.

| The line says | What happened |
|---|---|
| `lost` | Packets that never arrived. |
| `late` | Packets that arrived after their time to play, so they played as silence. |
| `read too late to play` | Packets that arrived in time, but the Mac was too slow to use them. |
| `early` | Packets that arrived much too soon to play, so they were dropped. |
| `from another sender` | Another device sends to the same address. |
| `malformed` | Packets that the driver couldn't read or that didn't fit the stream, and what was wrong with the last one. |
| `out of order` | Packets that arrived after a later one, or twice. This alone is not a fault. |
| `input had audio missing in N IO cycles` | N times, the app got a buffer with a gap. This one counts from when the driver started. |

A few hours is even more useful than 10 minutes ([#28](https://github.com/soundsofthesir/AES67_macos_Driver/issues/28)). Give the report script the length of the test, such as `--minutes 300`. 8 channels are more useful too.

### If the recording is silent

**Newer version:** these lines in `driver.log` say why:

- `isn't running:`, with the reason why the driver doesn't play the stream
- `RTP: no packet yet for`, which means that nothing has arrived since the Mac joined the stream
- `were sent to another address`, which means that packets came to the stream's port, but not to its address

If there is no such line, check the app's Microphone permission and its input. Send the report either way.

## Send test: Mac to device

1. Set the stream up. Dante devices need an address that starts with 239.69.

   ```bash
   sudo aes67ctl setup --interface en7 --send 239.69.1.2 --no-default-output
   ```

   Add `--port` if the port isn't 5004, and `--ptp-domain` if the PTP domain isn't 0. `setup` writes the PTP settings again each time. If you used `--ptp-hybrid` before, add it here too, or hybrid mode is turned off.

2. Choose "AES67 Device" as the output in your audio app, play to outputs 1 and 2, and select the Mac's stream on the device. In Dante Controller it appears among the transmitters. **Newer version:** if the device doesn't list the stream but takes a description (SDP), run `aes67ctl sdp 239.69.1.2 | pbcopy` and paste the description into the device. The warnings that stay in Terminal don't belong to it. If you see `no description printed`, there is nothing to paste. Say in the report whether the device accepted it.
3. Listen for 10 minutes. Note whether it plays, and any clicks or dropouts.
4. For a Dante receiver, set its latency to 2 ms if it offers that, and play for at least 2 minutes. That is 120,000 packets at the usual 1 ms per packet. Note any late or lost packets that Dante Controller shows.
5. If another device on the same grandmaster can send too, play the same click through both and record both on the receiver. Measure the gap between the two clicks at the start and again after 10 minutes. The gap should not change. Report both numbers in samples.
6. Run the report script. **Newer version:** for a stream you send, a `Stream counters:` line shows packets that the Mac `failed to send` or `skipped`.

## RTCP reports

**Newer version:** this test is for the newer version only. RTCP is off by default and hasn't been tried with another device. Set up a receive stream and a send stream as above.

1. Add `"rtcp": true` to `streams.json`, as [RTCP reports](StreamConfig.md#rtcp-reports) shows, then run `sudo aes67ctl restart`.
2. Play and record for at least 5 minutes, and run the report script.
3. In `driver.log`, look for lines with `RTCP:`. For a multicast stream you send, one says how many receivers report back. Others say why the Mac sends no reports. For a stream you receive, a `Stream counters:` line can say how many packets its sender has counted.
4. Report which lines you see, or that there are none, and whether the device shows anything about RTCP. Also report whether either stream plays differently from before.

Set `rtcp` to `false` and restart again when you are done.

## Volume and mute

**Newer version:** this test is for the newer version only. Set up a send stream as above, choose "AES67 Device" as the output, and listen on the device.

1. Mute the output of "AES67 Device" in Audio MIDI Setup. `aes67ctl status` should say `output   muted`.
2. Run `sudo aes67ctl restart`. "AES67 Device" should not be muted any more, and `status` should not say so. Play audio again and check that the device plays it.
3. Play a steady tone, such as a sine at 440 Hz. Mute and unmute the output a few times, then move its volume up and down. The tone should fade within a moment each time. Note any click you hear from the device.

## Replug and sleep tests

The driver should bring its streams back by itself. These two tests need no other device than the one you send to or receive from. Set up a receive stream and a send stream as above, and keep your recording app running and audio playing in both.

**A USB or Thunderbolt network adapter, replugged quickly**

1. Pull the adapter out and put it back within a second. Repeat this 5 times, and wait a minute after each.
2. Do it once more, and leave it out for 10 seconds.
3. For each time, note whether the received and the sent stream came back, and after how many seconds.

**Sleep and wake**

A Mac that sleeps leaves the network and stops its clock. After it wakes, both directions and PTP should come back without a restart of Core Audio.

1. Check that you hear both streams and that `aes67ctl status` shows PTP as locked.
2. Put the Mac to sleep from the Apple menu. Wake it after 5 minutes and note the time. Don't restart anything.
3. Note when you hear the received stream again, when the device plays the Mac's stream again, and when PTP locks again (the next `PTP: locked to grandmaster` line in `driver.log`). Up to a minute for the lock is normal.
4. Listen for 5 more minutes for clicks and gaps.
5. If you can, do it again with a whole night of sleep, and with a USB or Thunderbolt adapter. After the night, run the report script with `--minutes 720`.

**If something doesn't come back**

If a stream is still silent after 3 minutes, or PTP isn't locked:

1. Leave everything as it is and run the report script first.
2. Stop and start playback and recording in your apps, and note whether that helps.
3. Only then run `sudo aes67ctl restart`, and note whether that does.

After each test, run `ifconfig en7` and the report script. Look in `driver.log` for these lines, and keep them for the report:

- `RTP: cannot leave` or `RTP: cannot join`
- `RTP: nothing from`
- `RTP: already out of`, which means that macOS had dropped the received stream from its group without the driver seeing a change
- `Stream counters: sending`, with a number that `failed to send` and the reason after `last:`
- `it has a new socket now`, which means that every packet of the sent stream failed and the driver opened a new socket for it
- `a new socket could not be opened`, which means that the driver tried that and failed
- `changed; its streams restarted`, which means that the driver saw the interface change

## Checks on the Mac itself

**Newer version:** these need no other device, only a send stream as in the [send test](#send-test-mac-to-device).

1. **The keepalive service.** Open System Settings > General > Login Items, which newer versions of macOS call Login Items & Extensions. Note the name it shows for the driver's service. Switch it off, wait a minute, and run `aes67ctl doctor`. It should warn that the service isn't running. Switch it on again, and check that the warning is gone.
2. **After days without a restart.** With PTP on, leave the Mac running for some days, then run `time aes67ctl status`. Report how long it took and what the `ptp` line says. The report script stops it after 120 seconds, and `report.txt` then has none of its lines. The driver logs its lock again once a day. This shows how far back macOS keeps those lines, so report the time of the first one:

   ```bash
   /usr/bin/log show --last 14d --style compact --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: locked"' | head -n 3
   ```

3. **The driver's own status.** Only for a release after 0.1.0-alpha.6. Add a receive stream too, as in the [receive test](#receive-test-device-to-mac), with or without a sender. Quit the apps that use the device, switch off the keepalive service as in item 1, and run `aes67ctl status`. There should be a `clock` row and no `driver` row, and the row below the receive stream should say `waiting for an app to use the device`. Start a recording from "AES67 Device" and run it twice, some seconds apart. The row should say `running`, and with a sender the number of packets should grow. Do the same from an account that isn't an administrator: the `ptp` row should be the same. Switch the service on again. Report the output if anything differs, and your macOS version.
4. **Reloading streams.** Only for a release after 0.1.0-alpha.6. Keep the send stream and the receive stream from item 3, with a sender. Play a steady tone to "AES67 Device" and record from it during all of this.

   ```bash
   sudo aes67ctl add receive 239.69.9.1 --interface en7 --channels 2
   sudo aes67ctl remove 239.69.9.1
   sudo aes67ctl reload
   ```

   The first command should print `1 stream started, 0 stopped, 2 unchanged`, the second `0 streams started, 1 stopped, 2 unchanged`, and the last `0 streams started, 0 stopped, 2 unchanged`. None should print `restarting coreaudiod`. The recording, and the tone on the receiving device, should have no gap. While they play, open and quit a few apps that use sound, and run the first two commands again. Then run `aes67ctl reload` without `sudo`: it should print `run with sudo`, and change nothing. From an account that isn't an administrator, `cat "/Library/Application Support/AES67Driver/control/key"` should print `Permission denied`. From an administrator's account it prints the key: don't put that in a report. Report each gap and what you did at that moment, the output if it differs, and your macOS version.

5. **The old driver after a restart.** Only for a release after 0.1.0-alpha.6. Play to "AES67 Device", then run this:

   ```bash
   sudo aes67ctl restart; for i in 1 2 3 4 5 6 7 8; do pgrep -fl "AES67Driver.driver"; echo; sleep 0.5; done
   ```

   There should never be two lines between two empty ones. Two lines are two drivers that both send your streams. Report the output if you see that, and your macOS version.

Releases after 0.1.0-alpha.6 have the Manager app in the Applications folder. Check these too:

1. Record from AES67 Device with a receive stream, then unplug the stream's sender. Report how long the window takes to say "No packets for", and whether the symbol in the menu bar gets its warning sign with the window closed. That can take 30 seconds.
2. Without the mouse, choose each stream, then the Channels view, and open a stream from there.
3. Turn on VoiceOver and go through the window. Report what it leaves out or says twice.
4. In System Settings > Displays, choose the largest text. Report any text in the window that is cut off.
5. Choose Driver > System Checks and click Firewall Settings. Report which pane opens, and your macOS version.
6. Play through AES67 Device from an app, then from a browser, and stop each again. Do the same with a recording. Report if a name after Playing or Recording in the sidebar is wrong or stays, or is there while no app uses the device. A browser can show the name of its helper, such as "Safari Graphics and Media".
7. In Settings, turn on Advanced view, choose a send stream and click Copy SDP. Report if another device can't use the copied text.
8. Change Receive latency in Settings and click Apply. Cancel the password first, then try again. Report if a cancelled password changes anything, if Settings doesn't close by itself after the restart, or if another setting changed.
9. Open Settings, unplug a network adapter and plug it in again. Report if the Network menu doesn't follow.
10. While a receive stream plays, give it another number of channels on its sender. The window should say "Wrong format" and, within about a minute, have a button such as "Use 2 ch". Click it. Report if the button doesn't come, if the sound doesn't come back, or if another stream has a gap.

## PTP tests

`setup` turns PTP on. The log lines below are in `driver.log`. To watch them live, run this in a second Terminal window:

```bash
/usr/bin/log stream --info --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: "'
```

`aes67ctl status` shows the last state. The driver doesn't log its offset from the grandmaster, so report how often it changes between `locked` and `unlocked`, with the reasons, and the path delay on each `locked` line.

1. **Time to lock.** Run `sudo aes67ctl restart`. The time from `PTP: servo window` to `PTP: locked to grandmaster` is the time to lock. Up to a minute is normal. A release after 0.1.0-alpha.7 needs about 8 seconds of it to confirm the time, and [says `unlocked` until then](StreamConfig.md#locked-and-unlocked). If it doesn't lock, see [the PTP messages](StreamConfig.md#path-delay-messages). Some grandmasters need `--ptp-hybrid`: run the same `setup` command again with it added. If you added the stream with `add receive`, run `sudo aes67ctl setup --interface en7 --ptp-hybrid` instead, because `setup` with `--receive` refuses to replace such a stream. Add `--ptp-domain` again if you used it.
2. **Long run.** Leave it locked for an hour or more. Give the report script the length of the test, such as `--minutes 300`. Note every `PTP: unlocked` line. Releases up to 0.1.0-alpha.7 write `PTP: not locked` instead, here and in the tests below.
3. **Grandmaster away for 30 seconds.** Do this with only one possible grandmaster on the network. Unplug the grandmaster's network cable, then plug it in again. Leave its power on, because starting up can take longer than the 60 seconds the Mac holds the time. Don't unplug the Mac. The Mac should hold the time: no line should end in `PTP lets go of the clock`. In a release after 0.1.0-alpha.7 there should be a `PTP: unlocked (no Sync now)` line, and `PTP: locked` again within about 90 seconds after the grandmaster is back. A `no PTP multicast from the network` line is normal here.
4. **Grandmaster away for 3 minutes.** Unplug the same cable. The Mac should let go after about a minute, with a line that ends in `PTP lets go of the clock`, and lock again after the grandmaster returns. Note both times.
5. **Another grandmaster takes over.** With two devices that can be the grandmaster, unplug the network cable of the active one. The Mac should lock to the other, and the `locked` line names it. Then plug the first one in again. Note how long each change took and what you heard.
6. **A jump in the grandmaster's time.** Only if your grandmaster lets you set its time or offset. Move it by a known amount. Report the amount, how long the Mac took to lock again and what you heard.

7. **A restart with the Mac as the grandmaster.** **Newer version:** only with no other PTP master on the network. Run `sudo aes67ctl setup --interface en7 --ptp-grandmaster` with your interface, and wait until `aes67ctl status` shows a lock `via this Mac` and another device is locked to it. After two minutes run `sudo aes67ctl restart`. The log should say `PTP: this Mac goes on with the time it gave out before`. Report whether the other device kept its lock or how long it took to lock again, and what you heard.
8. **A master the Mac followed goes away.** **Newer version:** leave `--ptp-grandmaster` on, and turn on another device that can be the grandmaster. The Mac should lock to it. After five minutes, unplug that device's network cable. After about 80 seconds or less the log should say `PTP: this Mac goes on with the time of the grandmaster it followed`. If a third device is locked to the same PTP domain, report whether it lost its lock, and what you heard. Turn the option off again with `--no-ptp-grandmaster` in its place.

If a device plays a stream from the Mac during tests 3 to 8, note whether it clicks, goes silent or stops when the Mac lets go of PTP or locks again. The first packet after a jump in the stream's timestamps has the RTP marker bit set, and we don't know how other receivers take that. In a [capture](#recording-network-packets), the Wireshark filter `rtp.marker == 1` finds those packets, but only once Wireshark reads the stream's UDP port as RTP. [Reading a capture in Wireshark](#reading-a-capture-in-wireshark) says how to set that.

Restart Core Audio as little as you can. About 20 restarts in one session have left macOS audio services using all of the CPU until logout.

## Recording network packets

This helps when a stream doesn't play or PTP doesn't lock.

```bash
aes67driver-report --interface en7 --capture 60 --group 239.69.1.2
```

It asks for your password, because macOS lets only an administrator record packets. It adds these files to the folder:

- `ptp-sap.pcap`: 60 seconds of PTP (UDP ports 319 and 320) and stream announcements (SAP, UDP port 9875). Don't post this file. It holds the full description of each announced stream, with the user name, the description and the attributes that `report.txt` and `browse.txt` leave out.
- `rtp-headers.pcap`: 60 more seconds, with only the packet headers of the stream on the `--group` address. Add `--port` if it isn't 5004. For a stream you receive, keep your recording app running, or the switch may not send it.
- **Newer version:** `browse.txt`, the streams `aes67ctl browse` found meanwhile. Without `browse`, a switch with IGMP snooping may not send the Mac any stream announcements, so `ptp-sap.pcap` can lack them.

Ctrl-C stops the script. The folder then has only what was saved so far.

**Don't post packet captures in public.** They hold the network and hardware addresses of every device in them. The script leaves the audio out, but a capture made any other way, for example in Wireshark or with plain `tcpdump`, contains the audio itself, and anyone who has the file can play it. Say in your report that you have a capture, and we will agree on how to share it.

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

You need a wired network and a grandmaster that answers multicast Delay_Req. If yours works only with `--ptp-hybrid`, skip this part: the setting has no effect on the unicast requests that hybrid mode sends.

### Path delay with the setting off and on

These steps change `ptp.json`, so run `setup` first, as in the [receive](#receive-test-device-to-mac) or [send test](#send-test-mac-to-device). It makes the file.

1. Keep a copy of the file:

   ```bash
   sudo cp "/Library/Application Support/AES67Driver/ptp.json" ~/Desktop/ptp-before.json
   ```

2. Turn hybrid mode off, in case it is on:

   ```bash
   sudo plutil -replace hybrid -bool false "/Library/Application Support/AES67Driver/ptp.json"
   ```

3. Turn the setting off and restart. A new `ptp.json` from `setup` doesn't have the setting, which is the same as off, and this command adds it.

   ```bash
   sudo plutil -replace kernelSendTime -bool false "/Library/Application Support/AES67Driver/ptp.json"
   sudo aes67ctl restart
   ```

4. Check that the driver took it. The line should end with `t3 from user space`, or with `t3 from kernel loopback` when the setting is on:

   ```bash
   /usr/bin/log show --last 5m --info --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: on"'
   ```

5. Wait until `aes67ctl status` says `locked`, and write down the path delay on that line.
6. Do steps 3 to 5 again with `true` in place of `false`.
7. Repeat until you have three numbers for each, taking turns between off and on. That is six restarts.
8. With the setting on, leave it for 10 minutes. Note any `PTP: unlocked` line, and any `PTP: path delay: answers refused` line that says `the delay is zero or less`.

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
| AES67 intercom system (model not recorded) | Not recorded | Device to Mac | 1 ch, L24 | With and without | Before 0.1.0-alpha.1 | Played, no loss in 10 minutes |
| AES67 intercom system | Not recorded | Mac to device | 1 ch, L24, 48 kHz, 1 ms | On | Before 0.1.0-alpha.1 | Played |
