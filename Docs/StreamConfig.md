# streams.json and ptp.json

`aes67ctl` writes both files (see [Setting up streams](StreamSetup.md)). This page is for reading them, or for editing them by hand.

The driver reads both files when Core Audio loads it. After editing the streams in `streams.json`, run `sudo aes67ctl reload`, which stops only the streams you changed. After editing `ptp.json`, or `latencyMs`, `rtcp`, `clockSource` or `deviceName`, run `sudo aes67ctl restart`, which restarts Core Audio.

## Where the driver looks

`streams.json`:

1. `$AES67_CONFIG_PATH`. If it is set, the driver uses only this path, even before the file exists.
2. `~/Library/Application Support/AES67Driver/`. This is for tests and tools only, because the installed driver's home is `/var/empty`.
3. `/Library/Application Support/AES67Driver/`

`ptp.json` is looked for in `$AES67_PTP_CONFIG_PATH`, then in the same two folders.

`aes67ctl` uses the system folder (3), or the two environment variables if they are set. As root it ignores them, and every other variable that starts with `AES67_`.

## streams.json

With no file, the device has no streams, and the driver writes no file until a stream is added. A file with no streams, or none that load, stays as it is.

The example below has one stream of each kind. The receive stream puts a 1-channel stream on device input 1. The send stream carries device outputs 1 and 2, which are the Mac's stereo output.

```json
{
  "version": "1.0",
  "streams": [
    {
      "enabled": true,
      "description": "",
      "networkInterface": "en0",
      "sdp": {
        "sessionName": "Intercom feed",
        "connectionAddress": "239.69.1.1",
        "port": 5004,
        "ttl": 32,
        "payloadType": 97,
        "encoding": "L24",
        "sampleRate": 48000,
        "numChannels": 1,
        "ptime": 1,
        "framecount": 48,
        "direction": "recvonly"
      },
      "mapping": {
        "streamID": "609097ea-20a4-4493-b256-ec048978c223",
        "streamName": "Intercom feed",
        "streamChannelCount": 1,
        "deviceChannelStart": 0,
        "deviceChannelCount": 1
      }
    },
    {
      "enabled": true,
      "description": "",
      "networkInterface": "en0",
      "sdp": {
        "sessionName": "Studio Mac out",
        "sessionID": 2849120193,
        "sessionVersion": 1,
        "connectionAddress": "239.69.1.2",
        "port": 5004,
        "ttl": 32,
        "payloadType": 97,
        "encoding": "L24",
        "sampleRate": 48000,
        "numChannels": 2,
        "ptime": 1,
        "framecount": 48,
        "direction": "sendonly"
      },
      "mapping": {
        "streamID": "0f7d4a52-6c55-4f61-9d0e-0d6a4b0f2a77",
        "streamName": "Studio Mac out",
        "streamChannelCount": 2,
        "deviceChannelStart": 0,
        "deviceChannelCount": 2
      }
    }
  ]
}
```

| Field | Meaning |
|---|---|
| `enabled` | `false` keeps the stream in the file without running it. It still holds its device channels. |
| `networkInterface` | The interface name, such as `en0`. Leave it empty, or write `auto`, to use the interface that the Mac's routing table gives for the stream's group. The stream moves when that route does, so a VPN that takes over the default route can pull a running stream onto the VPN interface. Name the interface if you use a VPN. An IP address also works, but stops working when the address changes. A send stream then sends from exactly that address and announces it, also if the interface has others. |
| `dscp` | Optional, send streams only. The DSCP mark on the stream's packets and its [RTCP reports](#rtcp-reports), 0 to 63. Without it the driver marks them AF41 (34), as AES67 recommends. A stream with a value outside 0 to 63 doesn't load. |
| `trimDb` | Optional. A fixed level correction in dB, -20 to 20, for a device that is too quiet or too loud. See [Level trim](#level-trim). A stream with a value outside -20 to 20 doesn't load. |
| `description` | Optional. Your own note. The driver doesn't use it. |
| `createdTimestamp`, `modifiedTimestamp` | Optional. When the stream was added and last changed, in seconds since 1970. |
| `sdp.connectionAddress`, `sdp.port` | The stream's multicast group and port. A receive stream plays only packets sent to its group. If the sender sends straight to the Mac, put the Mac's own IPv4 address here, and a port that no other receive stream uses. The stream then plays only packets sent to that address. While the Mac doesn't have the address, it plays packets sent to that port on any of the Mac's addresses, and the log says so. |
| `sdp.direction` | `recvonly` receives the stream; `sendonly` sends it. `sendrecv` sends too, and `inactive` receives. Any other text, for example `sendOnly`, makes a receive stream too, and the driver logs a warning that names it. |
| `sdp.numChannels` | A send stream carries 1 to 8 channels, the AES67 limit. Its packets must also fit in one network packet, so with 1 ms packets of L24 it carries at most 5 channels at 88.2 and 96 kHz, 2 at 176.4 and 192 kHz, and 1 at 352.8 and 384 kHz. Shorter packets carry more: 8 channels fit at up to 192 kHz with a `ptime` of 0.25, and at up to 384 kHz with 0.125. The receiver must take that packet time too. The driver doesn't load a wider send stream: it logs why and keeps the entry in the file. A receive stream may be wider, as long as its packets carry at most 1500 bytes of audio. |
| `sdp.payloadType` | The number, 96 to 127, that marks the stream's packets. The driver drops a receive stream's packets that have another number, so it must be the sender's: the last number on the `m=audio` line of its SDP. `aes67ctl add receive --session` takes it from there. Added by its group, a stream gets 97 unless `--payload-type` is given. `aes67ctl status` says if the sender uses another. |
| `sdp.encoding` | `L24` or `L16`. |
| `sdp.sampleRate` | 44100, 48000, 88200, 96000, 176400, 192000, 352800 or 384000. The device runs at one rate, and only streams at that rate load. It starts at 48 kHz, or, if no stream loads at 48 kHz, at the rate of the first enabled stream at another rate. While streams run, the device offers only their rate. With none running, changing the rate in Audio MIDI Setup loads the streams saved at the new rate. |
| `sdp.ptime`, `sdp.framecount` | Packet time in ms, and the samples per packet (48 at 48 kHz and 1 ms). At 44.1 kHz, AES67's "1 millisecond" packet also holds 48 samples, so it lasts 1.088 ms and its `ptime` is 1.09. A receive stream at 44.1 kHz with `ptime` 1 takes packets of 44, 45 or 48 samples. The other AES67 packet times also have as many samples as at 48 kHz, so a receive stream takes 6 for `ptime` 0.125, 12 for 0.25, 16 for 0.333 and 192 for 4, besides the calculated number. A send stream with `ptime` 1.09 sends 48. One saved with `ptime` 1 keeps sending 44, and a device that takes only 48 can't play it. Set `ptime` to 1.09 and `framecount` to 48 to change that. |
| `sdp.ttl` | Multicast TTL for a send stream. 0 keeps it on this Mac. |
| `sdp.sessionID` | A send stream's SAP session ID. Keep it the same across edits, so receivers list the stream only once. Without it, or with 0, the driver makes one from `mapping.streamID`. `aes67ctl setup` and `add` [keep it](#adding-a-stream-again) too. |
| `sdp.sessionIDText`, `sdp.sessionVersionText` | Optional, written only when set. The session ID and version of a received stream's SDP, if they are above 64 bits, as some intercom systems write them. `sessionID` and `sessionVersion` are then 0. A send stream doesn't use them. |
| `sdp.sourceAddress` | Optional. The IPv4 address a receive stream comes from: the driver ignores packets from any other. `aes67ctl add receive --session` takes it from the announcement's source filter. Change it if the sender's address changes, or leave it empty to accept any sender. `aes67ctl setup` and `add` [keep it](#adding-a-stream-again). `0.0.0.0` also means any sender. A value that isn't an IPv4 address also accepts any sender: the driver logs a warning, and `aes67ctl list` and `status` show it. Older versions ignored this field and could save a wrong address in it; `aes67ctl status` says if another device is sending instead. A send stream announces its interface's current address whatever this says. |
| `sdp.ptpMasterMAC`, `sdp.ptpDomain` | The PTP grandmaster and domain a receive stream is timed to, from its SDP's first `a=ts-refclk` line. With PTP on, the driver logs a warning if they aren't the ones it follows. |
| `sdp.ptpVersion`, `sdp.otherRefClocks` | Optional, written only when set. `ptpVersion` is `IEEE1588-2008` or `IEEE1588-2019`. `otherRefClocks` lists the stream's further `a=ts-refclk` values, at most 16, such as a second grandmaster. `aes67ctl add receive --session` writes them from the announcement. |
| `sdp.customAttributes` | Optional, written only when set. The `a=` lines of the stream's SDP that have no field of their own, by name: `{ "mid": "primary" }`. Of lines with the same name, such as two `a=extmap` lines, only the last is kept. A send stream announces them. The rest of the SDP, such as `transport` or `timeStart`, is also written only when it isn't the usual value. |
| `mapping.streamID` | A UUID that is unique per stream (`uuidgen` makes one). If you copy an entry, give the copy a new one: of two streams with the same ID only the first loads. The driver logs it and keeps the other in the file. |
| `mapping.deviceChannelStart` | The first device channel, counted from 0. Inputs and outputs are numbered separately, so a receive stream and a send stream can both start at 0. |

The Mac's stereo output plays on device outputs 1 and 2 (`deviceChannelStart` 0, 2 channels). A 1-channel send stream on output 1 carries only the left channel.

### Latency

`latencyMs`, next to `streams`, sets how far behind the current time the device plays received audio. It is one setting for all receive streams:

```json
{ "version": "1.0", "latencyMs": 4, "streams": [] }
```

It is optional, 2 to 20, and 8 without it. Anything else is ignored: the driver logs a warning and uses 8. The log line `AES67Device: receive latency` shows the value in use. The driver's saves and `aes67ctl` keep the setting. `sudo aes67ctl setup --keep --latency 4` changes it and nothing else, and so does Receive latency in the Manager app's Settings.

- A packet that arrives later than this plays as silence. Lower it only on a wired network with short, even delays. Raise it if audio drops out on a busy network or Wi-Fi.
- It must be longer than the packet time of every receive stream, with time left for the network. The driver logs a warning for a stream whose packets are as long as the latency or longer.
- The driver reports it to Core Audio as the input's latency. As the output's latency it reports the longest packet time of the send streams, because a packet is sent when it is full. What the network and the receiving device add isn't in that number.

### Level trim

`trimDb` in a stream's entry, next to `networkInterface`, makes the stream louder (above 0) or quieter (below 0) by that many dB:

```json
"networkInterface": "en0",
"trimDb": -6.5,
```

It works for receive and send streams, and on all channels of the stream. Other streams don't change. Without it, or with 0, the samples stay exactly as they are.

- On a receive stream it comes before the device's input volume. Audio that a boost takes above full scale isn't clipped by the driver, so the input volume or the app can bring it down again.
- On a send stream it comes after the device's output volume and mute, just before the samples are put into packets. Anything above full scale is clipped there, so leave room for a boost.
- Level meters in the app that records or plays are outside the driver: a recording app shows the received level with the trim, and a playing app shows its own level without it.
- The peak level in `aes67ctl status` is measured in the packets on the network. It includes the trim of a send stream, but not that of a receive stream.
- The driver's saves keep the setting, and `aes67ctl list` shows it. The Manager doesn't write this file.
- When `aes67ctl setup` or `add` [replaces a stream](#adding-a-stream-again), the new one keeps the trim. The command prints the trim it kept. If the new stream comes from another sender, check that the trim still fits.
- Each part of a [split send stream](#wide-send-streams) has its own `trimDb`. If you add an 8-channel stream again with 16 channels, only the first 8 keep the trim. Set it on the second part too.

### Clock source

`clockSource`, next to `streams`, sets what the device clock may follow:

```json
{ "version": "1.0", "clockSource": "239.69.1.1:5004", "streams": [] }
```

| Value | The device clock follows |
|---|---|
| `"auto"`, or no `clockSource` | PTP while `ptp.json` turns it on and it is locked. Otherwise the first receive stream that is heard, and if that one is silent for a second, the next one heard. |
| `"ptp"` | PTP only. Receive streams never steer the clock. |
| `"239.69.1.1:5004"` | Only the receive stream with this `connectionAddress` and `port`. The driver doesn't run PTP, whatever `ptp.json` says. |
| `"mac"` | Nothing: it is the Mac's own clock. The driver doesn't run PTP. |

Any other value is ignored: the driver logs a warning and uses `"auto"`. The driver's saves and `aes67ctl` keep the setting, with one exception: if it keeps PTP off, `aes67ctl setup --keep` with a grandmaster option [sets it back to `"auto"`](StreamSetup.md#changing-one-setting), and so does Clock in the Manager app's Settings. With a value other than `"auto"`, the driver logs it on a line that starts `Clock source:`. When it keeps PTP off, `aes67ctl status` and `browse` say so, and `setup` doesn't wait for a lock.

Two Macs that send to each other without PTP each follow the other's stream. They stay together, but no clock decides the rate they share. The driver pulls that rate back when it is more than 100 ppm from nominal. In simulation it then stayed within about 330 ppm on a cable and 500 ppm with delays as on Wi-Fi. That hasn't been measured on two Macs yet. For a rate that one clock decides, make one Mac the [PTP grandmaster](#when-there-is-no-grandmaster), or set `"clockSource": "mac"` on one of them.

When the chosen source goes away, nothing else takes over. The device clock runs on at the rate it had, without a jump, until the source is back:

- A chosen stream counts as gone after 5 seconds without a packet the clock can follow. The log says `Clock source: nothing to follow from stream ...` once, and `Clock source: following stream ... again` when it is back.
- PTP first holds over, up to its [holdover limit](#servo-settings). The log says `PTP: unlocked (no Sync now)`, and once the limit has passed a line that ends in `PTP lets go of the clock`.
- Each start of audio on the device begins at the Mac's own rate, so that is the rate if the source is still away then. It is also the rate if the chosen stream isn't in the file or doesn't load, or if `ptp.json` leaves PTP off. The log says so when the driver loads.

A receive stream that isn't on the clock the device follows drifts against it. When the drift has used up the latency, the driver places that stream again, which can be heard.

The device's clock domain tells an aggregate device whether two devices share a clock. Core Audio takes two devices with the same domain, other than 0, to need no drift correction.

- With PTP it comes from the grandmaster and the PTP domain.
- With a chosen stream it comes from the stream's address and port, its sender's address and its SSRC. Two Macs have the same one only if they follow the same stream from the same sender, with one exception. If another device takes over the stream with the same SSRC in less than 5 seconds, a Mac that was already following keeps the first sender's domain. The device has it once the clock has settled on the sender, which takes from 10 seconds to a few minutes, and loses it when the stream is gone or audio stops.
- Otherwise it is 0, also when `"auto"` follows a stream.

### Device and channel names

`deviceName`, next to `streams`, names the device in Core Audio, so that two Macs can be told apart:

```json
{ "version": "1.0", "deviceName": "Stage left Mac", "streams": [] }
```

It is optional: at most 64 bytes of UTF-8 text without control characters. Without it the device is "AES67 Device" with the UID `com.aes67.driver.device`. The driver ignores any other value and logs a warning. The driver's saves and `aes67ctl` keep the setting.

A device with a name also has its own UID, `com.aes67.driver.device.` followed by the name: here `com.aes67.driver.device.Stage left Mac`. Apps remember a device by its UID, so after you set, change or remove the name, choose the device again in each app, in aggregate devices and as the Mac's output. The log line `AES67Device: name` shows both.

Each channel is named after the running stream that uses it: "Stage box 1" and "Stage box 2" for the two channels of "Stage box", and only the stream's name for a 1-channel stream. Other channels have their number. The names change as streams are added, removed or moved. Not every app shows them.

### RTCP reports

`rtcp`, next to `streams`, makes the streams send RTCP reports (RFC 3550):

```json
{ "version": "1.0", "rtcp": true, "streams": [] }
```

It is optional and `false` without it. It hasn't been tried with other devices yet. The driver's saves and `aes67ctl` keep the setting.

- Each send stream's reports go to its address on the port after its own (5005 for 5004), about every 5 seconds, and less often with many receivers. They have the packets and bytes sent, the wall clock time with the RTP timestamp that belongs to it, and a random name, new at each start, that says nothing about this Mac or its user. Don't use that port for another stream on the same address.
- When receivers of a multicast stream report back, the log says how many do, and which one loses the most packets, on lines that start with `RTCP:`, at most once a minute for each stream. A receiver of a unicast stream is heard only if it answers to the address and port the reports come from.
- Each receive stream reports on its sender while Core Audio IO runs: the packets lost, the highest sequence number, the jitter, and when the sender's last report came. A multicast stream's reports go to its group, on the same port and at the same intervals as a send stream's. A unicast stream's go to the address and port its sender's reports come from. That address must be the one its audio comes from, so reports from any other host are not answered. If the sender's address changes, the reports follow once a second of audio has come from the new one alone. They leave on the stream's own interface, even if the sender's came in on another. It sends none to a sender without RTCP, or once the sender has said goodbye or stopped reporting (after about 25 seconds). It also sends none while the port after its own is taken: by another unicast receive stream, by a multicast receive stream that was open on that port before it, or by another program. It tries that port again when it next starts, or when the receive stream that had it is removed.
- A receive stream's `Stream counters:` log line says how many packets its sender has counted, and how many of the sender's reports told of packets sent while the stream received none. The line also appears when that number goes up: the sender is sending, and its packets don't reach the stream.
- A send stream's reports carry the same DSCP mark as its audio. A receive stream's are marked AF41 (34).
- A report from the network never starts, stops or changes a stream.

### Adding a stream again

`aes67ctl setup` and `add` replace the stream on the same address, port and direction. The new one keeps these, and the command prints them:

- `trimDb`.
- A send stream's `sdp.sessionID`. Its `sdp.sessionVersion` goes up, so receivers notice a changed format. The parts of a [split stream](#wide-send-streams) count on from the ID of the stream on the first address. If another send stream already has one of those IDs, all parts get new ones, and the command prints the new ID of each part that replaces a stream.
- A receive stream's `sdp.sourceAddress`, unless the sender's announcement gives another, comes from another sender, or the stream was on another interface. For a stream without an interface, or with an IPv4 address as its `networkInterface`, that is the interface the driver uses for it now. If there is none, the address is kept. If the address isn't kept, the stream plays any sender, and the command says so. To clear it yourself, run `sudo aes67ctl remove` with the stream's group before you add it. That removes every stream on the group, and the trim goes too.

Everything else is new. A `dscp`, a `description` and fields you added by hand are gone.

### Wide send streams

To send more than 8 channels, use one send stream per 8 channels, each on its own multicast address and device channels. `aes67ctl setup --send-channels N` writes them: for 12 channels from 239.69.1.2 it writes "HOST out 1-8" on 239.69.1.2 with outputs 1-8, and "HOST out 9-12" on 239.69.1.3 with outputs 9-12, both on the same port. SAP announces each by its name. Running setup again with the same address replaces all of them, and so does `aes67ctl add send` with the same address and name. `add` with a different `--name`, or aimed at a later part's address rather than the first, changes only the entry on that address. Setup refuses, and writes nothing, if the addresses would go past .255, or if an address after the first already has another entry on the same port: a send stream, a receive stream, or an entry it can't read.

`aes67ctl remove` on any part's address removes every part of the split. Parts are told apart from streams that are only named like them by their session IDs: setup gives each part after the first the first part's session ID plus its number, and the driver keeps session IDs when it saves the file. So "Bus 1-8" and "Bus 9-16" written by hand on neighbouring addresses stay separate. If the first part is missing, `remove` still finds the other parts from the ones left. An entry `aes67ctl` can't read counts as a part only if its name, address, port, direction and session ID can still be read; otherwise it is removed only by its own address.

When the driver saves the file, it keeps disabled streams, entries it can't read, and fields it doesn't know. It drops three fields that older versions wrote and nothing uses: `jitterBufferDepth`, `mapping.streamChannelOffset` and `mapping.channelMap`.

If the file isn't valid JSON, or has no `streams` list, the driver loads no streams and leaves the file as it is. It makes no copy, and never writes a `streams.json.bak`, so you can keep a backup of your own under that name. It doesn't save over the file, or over one it can't read, so streams added while it runs are lost at the next restart. The log says why. That is so when the driver loads. At a `reload` such a file changes nothing, and the streams play on. Fix the file, then run `sudo aes67ctl reload`: until then the driver doesn't save over the fixed file either, because it hasn't loaded the streams in it. If you remove or empty the file instead, saving works again at once. An empty file counts as no file. `aes67ctl` refuses to change these files too.

If a setting next to `streams`, such as `clockSource`, is there twice, the last one counts, for the driver and for `aes67ctl`. The same goes for `streams` itself: with two lists, only the streams in the last one load. Neither program changes such a file, because the first list would be lost. Put all streams in one list.

The driver and `aes67ctl` read and write a `streams.json` of at most 4 MiB. The most streams the device has room for, 256, take under 1 MiB. With a larger file the driver loads no streams and logs why.

Only one program changes the file at a time. `aes67ctl` and the driver lock its directory (`flock`) from before they read the file until they have replaced it. `aes67ctl` waits up to 10 seconds for the lock, then changes nothing and says so. The driver waits up to 2 seconds. If it can't have the lock, it saves without it and logs `WARNING: streams are saved without a lock` with the reason, once until it gets the lock again. A text editor doesn't take the lock. While the file has an edit that the driver hasn't read, the driver refuses to add or remove streams for a program, and `aes67ctl` has it reload the file. The driver doesn't read the file on its own while it runs, so if it saves for another reason before Core Audio restarts, it still replaces streams added with `--no-restart` or by hand.

The driver saves only where no other user can redirect the write. It logs a line that starts `WARNING: streams are not saved` and names the reason if:

- `streams.json` is a symlink. The driver still loads streams through it, the keepalive service reads it too if it leads to a regular file, and `aes67ctl doctor` checks the file it points to, but the other `aes67ctl` commands refuse it.
- the directory belongs to a user other than root or the one the driver runs as (`_coreaudiod`), or every user can write in it. A directory with the sticky bit, such as `/tmp`, is fine.
- the path has a symlink made by a user other than those two. The symlinks macOS has at `/tmp` and `/var` are fine.

To put this right for the usual directory, install the driver again. `sudo aes67ctl setup` is enough if only the directory's owner or permissions are wrong, but only the installer replaces a directory that is a symlink. If `streams.json` itself is a symlink, first replace it with a regular file.

A send stream is announced over SAP only if its description, the SDP, is at most 1448 bytes, so that it fits in one 1500-byte network packet. A longer name, information text or list of attributes doesn't stop the stream, but other devices don't list it, and the driver logs a warning. `aes67ctl` refuses a name that is too long for it.

The version number in a changed description is the time by the Mac's clock: if that clock was set back and Core Audio then restarts, the number can be lower than before, and a receiver may keep the old description until it forgets that announcement.

`version` is `"1.0"`. The numbers `1` and `1.0`, the text `"1"`, and a file without a version are read as that, and a save writes `"1.0"`. With any other version the driver loads no streams, ignores `latencyMs`, `clockSource`, `deviceName` and `rtcp`, never saves over the file, and logs a warning that names the version. After you replace the file, run `sudo aes67ctl reload`, or `sudo aes67ctl restart` if you set one of those four fields. `aes67ctl` refuses to change it.

`aes67ctl` lets every user read the files it writes, because the driver runs as its own user, `_coreaudiod`. Otherwise saving keeps a file's permissions.

### When a receive stream goes quiet

A switch with IGMP snooping, or a bridge, can stop sending a stream's multicast group to the Mac. When none of a group's streams has had a packet for 10 seconds, the driver leaves the group, waits a second and joins it again, which makes the Mac send a new report. While the silence lasts it does this again 30 seconds after each join. [PTP](#when-ptp-goes-quiet) follows the same rule.

- Streams with the same group on the same interface leave and join together, and only when none of them hears anything. macOS reports nothing while one of them is still in the group. With [`rtcp`](#rtcp-reports) on, the streams of that group stop hearing RTCP reports for that second too.
- After a change of the interface, such as a new address or a cable plugged in again, the driver also does this once after 2 seconds. The other times stay the same.
- If a stream has a `sourceAddress`, the driver joins again for that sender.
- The driver logs one line that starts with `RTP: nothing from`, and no other until packets have come again. It logs no such line for a group that has had no packet since the driver joined it.
- A stream that has never had a packet gets one line that starts with `RTP: no packet yet for`, after 10 seconds in which an app used the device. It isn't logged again before Core Audio restarts.
- `RTP: cannot join` or `RTP: cannot leave` means that macOS refused, with the reason. The driver tries a join again every second.
- `RTP: already out of` means that macOS had dropped the stream from its group, or that the interface is gone. The driver joins the group again. It logs the line once until packets have come again.
- With `networkInterface` empty and no route to the group, the driver doesn't join again.
- The driver misses packets that are sent in the second it is out of the group.
- If another program on the Mac is in the same group on the same interface, leaving and joining doesn't make the Mac send a new report.

### When a stream can't start

A stream can fail to start because its interface isn't up yet, for example, or because another program has its port. The driver tries it again after about 1 second, then after 2, 4, 8 and 16 seconds, and then every 30 seconds. It also tries when the stream's interface changes. You don't need to restart Core Audio.

- It tries a receive stream only while an app uses the device.
- The log says `still could not start` with the stream's name after each try that fails, and `started on a retry` when it runs. macOS keeps those lines only for a few hours.
- One line that contains `isn't running:` has the reason, and stays in the log for days. The driver logs it once for each reason, and again only if the stream has run in between.
- A stream that the driver doesn't load, for example because a value in its entry is wrong, isn't tried again. The log says why, on such a line. Correct the entry, then run `sudo aes67ctl reload`.

## ptp.json

PTP is off unless `ptp.json` turns it on:

```json
{ "enabled": true, "interface": "en0", "domain": 0, "hybrid": false }
```

- `interface` is a name, an address, or `""` for the interface that the Mac's routing table gives for 224.0.1.129, the PTP group. That can differ from the one it gives for audio groups. A VPN that takes over the default route can pull PTP onto the VPN interface too, so name the interface if you use one.
- `domain` is 0 to 127, and must be the master's. If it isn't, the log [names the domain that has a master](#when-the-master-is-on-another-domain).
- `hybrid` sends Delay_Req unicast to the master instead of multicast.
- The driver sends its multicast PTP packets with a TTL of 1, so they stay inside one subnet. This can't be changed. A PTP master in another subnet never gets them. Delay_Req sent unicast with `hybrid` isn't limited this way.
- The master must send Announce, Sync and Follow_Up to the PTP group, also with `hybrid`. The driver ignores those sent to the Mac's own address, because they can come from another network that the Mac is on. The log then says `PTP: dropping Announces from ADDRESS, grandmaster ID: sent to ... and not to the PTP group 224.0.1.129`, once for each sender while it keeps announcing, and at most once a minute.
- `dscp` is optional: the DSCP mark on every PTP packet the driver sends, 0 to 63. Without it the driver marks them EF (46), as AES67 recommends.
- `kernelSendTime` is optional, `false` by default. When `true`, the Delay_Req send time (t3) comes from the kernel stamp on the driver's own multicast Delay_Req as it loops back, instead of the time read before sending. This is for testing: it has not been measured on hardware yet ([#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143)), and a stamp later than the real send time would make the path delay look too short. With `hybrid` it only affects the Delay_Req that the driver sends multicast, for example after the master has left the unicast ones unanswered. With `peerDelay` it does the same for the send time of the Pdelay_Req.
- `grandmaster` is optional, `false` by default. When `true`, the Mac becomes the PTP grandmaster if its domain has none. See [below](#when-there-is-no-grandmaster).
- `peerDelay` is optional, `false` by default. When `true`, the driver measures the network delay peer to peer instead of end to end. See [below](#peer-to-peer-delay). It can't be `true` together with `hybrid`.
- `expectedGrandmasters` is optional: a list of the only grandmasters the driver follows, by clock identity. Without it the driver follows any. See [below](#limiting-who-can-be-the-grandmaster).
- `servo` is optional: tuning for the clock that follows the master. See below.

A UTF-8 byte order mark at the start of the file is ignored, as in `streams.json`. A file that can't be read, or that has a value the driver doesn't accept, leaves PTP off, and the driver's log says why. A setting the driver doesn't know, for example a misspelled one, is ignored, and the log names it on a line that starts `PTP: unknown settings`. If its value is a list, an object, `null` or a number with a fraction, PTP stays off instead, unless the setting is inside `servo`. With PTP on, the driver sends about one Delay_Req packet a second onto the network, or one Pdelay_Req with `peerDelay`.

### When there is no grandmaster

Turn on a PTP master in one of your audio devices if any can be one. Only if none can, `"grandmaster": true` lets the Mac give out PTP time itself, so that two computers can share a clock with no other hardware. No other device has been tried with it yet.

```json
{ "enabled": true, "interface": "en0", "domain": 0, "hybrid": false, "grandmaster": true }
```

`sudo aes67ctl setup --interface en0 --ptp-grandmaster` turns it on, and `--no-ptp-grandmaster` in its place turns it off.

- It starts when no Announce has come on `domain` for 20 seconds. If the driver was locked to a master that went away, it also waits until the holdover limit has passed, in case that master returns. If the Mac was the grandmaster in the last 90 seconds, the wait is only 6 seconds without an Announce. That is so after a restart of Core Audio, and after a network adapter was pulled and plugged in again.
- It then sends an Announce every 2 seconds and 8 Syncs a second to the PTP group, and answers Delay_Req: up to 2000 a second, and up to 160 from one address. That is enough for 2000 devices that ask once a second, or 250 that ask 8 times. When it leaves some unanswered, the log says how many and which limit they were over, at most once a minute. The Mac's own streams use its time and name it as their grandmaster.
- Its priority1 and priority2 are 255 and its clockClass is 248, so other grandmasters win. After two Announces from one, the Mac stops sending and follows it.
- Streams get a new time when that happens, and also when the Mac takes over with a time of its own. When it goes on with the time of a master it followed (see below), they start again on the same time. The driver isn't locked until it has locked to the new grandmaster. What other receivers do at the step hasn't been tested.
- If two Macs have it on, the one that starts first is the grandmaster and the other follows it. If both start at once, the one with the higher clock identity stops.
- The first time, its time starts at the Mac's system clock and then runs at the rate of its own hardware clock. It isn't traceable to UTC or TAI.
- When it becomes the grandmaster again before the Mac itself restarts, it goes on with the time it gave out before. That also goes for a restart of Core Audio, which a change to PTP needs, and for a network adapter that was pulled and plugged in again. Other devices still get no Syncs while Core Audio restarts and during the wait.
- If the driver was locked to another master for 64 seconds or more (`windowSeconds` in the [servo settings](#servo-settings)), it goes on with that master's time and rate instead. If the rate is more than 200 ppm off, only the time goes on, at the rate of the Mac's own clock. A followed time doesn't survive a restart of Core Audio before the Mac has taken over: without the master, the time then starts at the system clock. A master that was there for less long doesn't count, nor does a time that jumped less than that long ago.
- For this the driver keeps a small file, `ptp-time`, next to `ptp.json`. It writes it when it becomes the grandmaster and then once a minute, and removes it once it has been locked to another master for that long. A file that is damaged, or from before the Mac last started or from another domain, isn't used: the time then starts at the system clock, and the log says why, in a line with `ptp-time isn't used`. One from another network interface isn't used either, but the log doesn't say so. To start afresh, delete the file and restart Core Audio at once, because a running driver writes it again within a minute.
- The Mac's clock stands still while it sleeps. After waking, the driver moves the time on by as long as the Mac slept and sends again at once, as the same grandmaster. The log says `PTP: this Mac slept for 30.0 s: its time as the grandmaster moves on by that`. A receiver that held its time meanwhile should find the time where it expects it. The Mac's own streams stay locked, and their time moves on once, by the same amount, within about a quarter of a second. If another device became the grandmaster meanwhile, the rules above decide which of them stays. If the network interface is gone after waking, the Mac stops being the grandmaster. Once it is back, the Mac waits again and goes on with the same time. Sleep hasn't been tested on real hardware.
- While the Mac sleeps, the network has no clock. Nothing in `grandmaster` keeps it awake. With a send stream it doesn't go to sleep on its own, but closing the lid or choosing Apple menu > Sleep still does it.
- Each restart of Core Audio interrupts the clock of the whole network for some seconds. Changes to PTP with `aes67ctl` restart it. The time doesn't jump, as said above.
- When it can't send for 2 seconds, the log says `PTP: sending as the grandmaster fails on 'en0' (REASON), still trying`, at most once a minute, and then `PTP: sending as the grandmaster works again on 'en0'`. Until that line, `aes67ctl status` shows the failure on its `sending` row.

macOS has no hardware timestamps for sent packets, so a Sync carries the time read just before it was sent. If sending took over 0.5 ms, the driver leaves out the Sync's Follow_Up, and receivers skip that Sync. It never leaves out two in a row. How well other devices lock to that hasn't been measured. The log says `PTP: locked to grandmaster ... via this Mac` when the Mac becomes the grandmaster, and `aes67ctl status` shows that line.

### Limiting who can be the grandmaster

PTP has no authentication here. Any device on the PTP network can announce itself as a better grandmaster, and after two Announces the driver follows it. Receive streams then go silent for a while, and send streams change to its time and name it in their SAP announcements.

To follow only the grandmasters you know, list the clock identity of each, also of every backup:

```json
{
  "enabled": true, "interface": "en0", "domain": 0, "hybrid": false,
  "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56", "00-1D-C1-FF-FE-65-43-21"]
}
```

`aes67ctl status` shows the identity of the one the driver follows. While it follows none, its `ignored` row shows the last grandmaster the driver ignored because it isn't in the list, and when that was logged. The list is for grandmasters, so a boundary clock in between needs no entry. An empty list, or an entry that isn't a clock identity, leaves PTP off.

- Among the grandmasters in the list, the best one wins and failover works as without the list. A replacement that isn't in the list is ignored until you add it and restart Core Audio.
- If a boundary clock the driver follows starts to forward another grandmaster, the driver stops following it at once. It then holds its time, as when a master goes away.
- With `"grandmaster": true`, the Mac doesn't need to be in its own list. While it is the grandmaster, only one from the list makes it stop. It doesn't start while any grandmaster announces on its domain, in the list or not, so that the domain doesn't get two. Between Macs that all have `grandmaster` on, list each Mac on the others. Otherwise two of them can stay grandmaster at once.
- The list is a filter, not authentication. A device that copies the identity of a listed grandmaster gets past it.

The driver logs these lines, with or without the list for the first:

| The line says | What it means |
|---|---|
| `PTP: grandmaster changed from A, which is still announced, to B via M` | B took over although A was still there. That is right if B is meant to be the better one, for example a main grandmaster that is back. If you don't know B, find the device. |
| `PTP: grandmaster changed from A, which is no longer announced, to B via M` | A went away and B took its place, as in a failover. |
| `PTP: ignoring grandmaster B announced from ADDRESS` | B isn't in the list. Add it if it should be. Otherwise find the device at that address. |
| `PTP: the list of masters is full` | More than 16 clocks announce themselves on the driver's domain. Few networks have that many, so a device may be sending false Announces. The driver still finds a new master after two Announces, unless all 16 are better. Logged once from each start of PTP. |

M is the clock that sends the Announces: B itself, or a boundary clock. The brackets give B's priority1 and clockClass. Changes are logged at most every 10 seconds, with how many there were. Each grandmaster that is ignored is logged once while it keeps announcing, with at least a minute between two lines. At most 16 are logged at a time. A change to or from this Mac as the grandmaster has [its own lines](#when-there-is-no-grandmaster).

The network can stop what the driver can't:

- Put the audio devices on a VLAN of their own, and give no one else a port on it.
- On a switch that knows PTP, let only the ports towards the grandmasters bring in Announce and Sync. Switches call this PTP role or master-only ports, PTP guard or similar.
- On a managed switch without PTP support, an access list on the other ports can drop UDP to port 320 at 224.0.1.129, unless a boundary clock, a grandmaster or a Mac with `grandmaster` on is behind them. That stops Announces but not forged Syncs, which use port 319. That port must stay open for Delay_Req.
- Use port security or 802.1X, and turn off ports that aren't used.
- Give the grandmasters a lower priority1 than any other device. That stops accidents, not an attacker.

### Peer-to-peer delay

By default the driver measures the delay all the way to the master, with Delay_Req. On a network of switches that use peer-to-peer delay, nothing may answer that. Each device there measures only the link to its neighbour, with Pdelay_Req, and the switches add up the delays on the way in the Syncs' correction field:

```json
{ "enabled": true, "interface": "en0", "domain": 0, "hybrid": false, "peerDelay": true }
```

This has been tested in simulation and on the Mac's loopback interface only, not with a real switch ([#349](https://github.com/soundsofthesir/AES67_macos_Driver/issues/349)). Turn it on only if every switch between the Mac and the master uses peer-to-peer delay. If one doesn't, its delay is missing and the Mac's time is late by that much.

- The driver sends one Pdelay_Req a second to 224.0.0.107, and no Delay_Req. It answers the neighbour's Pdelay_Req, about 160 a second at most, and as many from all other ports together. It ignores peer delay messages that are not sent to that group.
- The first port to answer is the neighbour. Answers from another port or address are ignored until the neighbour has left at least four in a row unanswered.
- A delay over 0.5 ms is too long for one link and isn't used. The log then has a line `PTP: ignored N Pdelay_Resp`, at most every 10 seconds.
- The path delay on the `PTP: locked` line is that of the link to the neighbour.
- A step down in the master's time of up to 10 ms isn't recognised as a step. End to end, the Delay_Req answers tell such a step from Syncs that are held up on the way, and here there are none. The driver keeps the old time at first, and may report lock on it until enough Syncs have come. After a step of more than 0.2 ms it then loses lock, and it comes back only as the Syncs from before the step leave the window, `windowSeconds` long. After a smaller one it can stay locked while its time is wrong by up to that much, for up to 32 seconds before it says [`unlocked`](#locked-and-unlocked). After a step of less than about 75 µs it never says so. It does recognise a step of more than 10 ms down, from the Syncs alone, once they have been late for 4 seconds, and a step up is followed as it is end to end.
- When the same grandmaster starts arriving through another device, the driver always starts a new timeline, which can interrupt streams.

The driver logs these lines instead of the [path delay messages](#path-delay-messages). `aes67ctl status` doesn't show them.

| The line says | What it means |
|---|---|
| `PTP: peer delay: being measured, N at ADDRESS answers Pdelay_Req` | It works. N is the neighbour's clock identity. |
| `PTP: peer delay: no usable answer to Pdelay_Req` | Nothing has answered for 4 seconds or more, or only with times that can't be right or a delay over 0.5 ms. The switch port may not have peer-to-peer delay turned on. The driver carries on with the last delay it measured, or without one. |
| `PTP: peer delay: cannot send Pdelay_Req` | macOS refused to send them, with the reason. |
| `PTP: peer delay: more than one port answers Pdelay_Req` | A switch in between passes the messages on, so it doesn't use peer-to-peer delay, or an answer is forged. |

### Servo settings

The defaults are what the driver is tested with. Change these only when the log shows PTP failing to lock or losing lock on your network, and one at a time. Each is optional, and one that is left out keeps its default, except that a short window also shortens the holdover limit (see below):

```json
{
  "enabled": true, "interface": "en0", "domain": 0, "hybrid": false,
  "servo": { "windowSeconds": 64, "lockThresholdNs": 100000, "holdoverLimitSeconds": 60, "maxRateErrorPpm": 500 }
}
```

| Setting | Default | Range | What it does | When to change it |
|---|---|---|---|---|
| `windowSeconds` | 64 | 32 to 128 | How many seconds of Syncs the driver works out the master's time and rate from. | Lower it on a clean wired network if the master's rate drifts and the driver should follow sooner. Raise it if few packets arrive undelayed. Longer takes more memory and processor time, and a step up in the master's time under 0.5 ms that the driver doesn't recognise as one takes longer to follow ([#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339)). |
| `lockThresholdNs` | 100000 | 50000 to 250000 | How close, in nanoseconds, a Sync must be to the time the driver expected to count as good. A quarter of the last 16 must be good to lock. To stay locked, an eighth of the last 64 must be within twice this. | Raise it on Wi-Fi or in a virtual machine if PTP doesn't lock or keeps losing lock. The clock can then be further off while the driver reports it as locked. Lower it on a clean wired network to lose lock sooner when timing gets worse. |
| `holdoverLimitSeconds` | 60 | 10 to 120, and below `windowSeconds` | How long the driver carries on with the last known time after the master goes quiet, or after it loses lock, before it lets go of the clock. | Raise it to ride out longer gaps. The clock drifts for as long as the gap lasts. Lower it to let a received stream steer the clock sooner. With one Sync a second, keep it well above 16: the driver takes that long or longer to lock again after a small step in the master's time, and lets go of the clock if the limit passes first. |
| `maxRateErrorPpm` | 500 | 200 to 800 | The most the master's clock rate may differ from this Mac's, in parts per million. Beyond it the driver never locks. | Raise it only if the master's clock, or a virtual machine's, is known to be that far off. Above 500, a step in the master's time may not be confirmed if it sends only one Sync every 2 s. |

`holdoverLimitSeconds` must be below `windowSeconds`, whether the window is set or left at 64. If it isn't, PTP stays off. If you leave `holdoverLimitSeconds` out and set a window of 60 or less, the driver uses a limit 4 s below the window, so 36 for a window of 40. The longer a gap, the fewer Syncs from before it the driver can still use, and it can then be wrong about the time for a while after it locks again. Staying below the window makes that less likely but doesn't rule it out ([#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342)). After a gap the driver can use the Syncs from before it for longer than `windowSeconds`. It stops once 24 new ones have come since the latest gap, or once the newest 16 have all come too late to fit the old ones: by more than 75 µs, plus 1 µs for each second since the latest gap began. The 16 are counted from that gap too, or from the first of several gaps with fewer than 24 Syncs from one to the next. Before that, an old Sync goes once it is two windows old, or once the Syncs after it make up nine tenths of a window, not counting gaps. After a gap of half the window or more it stops reporting lock while the new Syncs don't agree with the time it held.

`lockThresholdNs` isn't the only test for lock. The driver's last 16 estimates must also agree within 50 µs, and no setting changes that, so a higher threshold may not be enough on a very noisy network. The driver also uses the threshold when the same grandmaster starts arriving through another device: it starts a new timeline unless the new path agrees with the old one to within the threshold and the path delay is no more than the threshold. At 50000, any path delay over 50 µs starts a new one.

When PTP is on, the driver logs the four values it uses, on the line that starts `PTP: servo window`. If it refuses the file, it logs `PTP: off` with the reason. It ignores a setting whose name is misspelled and logs its name, so check after a change:

```bash
sudo log show --last 10m --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: "'
```

While PTP follows a master, the driver logs its `PTP: locked` line again once a day, or `PTP: unlocked (time not confirmed)` if that is so then, and after it the `StreamManager: PTP grandmaster` line, which names the grandmaster in the descriptions of the send streams. macOS drops old lines, and `aes67ctl` reads both from the log. So a `PTP: locked` line isn't always a new lock. `aes67ctl status` says `lock unknown` when the log has neither a lock line nor the lines from the driver's start.

### Locked and unlocked

The Manager app, `aes67ctl status`, `doctor` and `sdp`, and the log have two words for PTP. `locked` means that the driver follows a grandmaster and that the master's last answers to its Delay_Req confirm the time it has from the Syncs. `unlocked` is everything else. After it, `aes67ctl` and the log give a reason:

| Reason | What it means |
|---|---|
| `(no master)` | The driver hears no master on its domain. |
| `(acquiring)` | It hears one and doesn't have its time yet. |
| `(interface not usable)` | The network interface is gone, or its sockets can't be opened. |
| `(time not confirmed), following grandmaster G` | It follows G, and the answers don't confirm the time. That is so for about 8 seconds after a start, a new master, a changed network interface or the Mac's sleep. It stays so while the master doesn't answer, and comes back when the answers don't fit. |
| `(no Sync now), following grandmaster G` | The Syncs have stopped. The clock goes on at its last rate, up to the [holdover limit](#servo-settings). |

With the last two, only the word changes. The device's clock follows PTP as before, streams go on, send streams name the same grandmaster, and Core Audio still hears that the clock is stable. When the driver stops following, the log line ends in `PTP lets go of the clock`.

How the time is confirmed:

- The driver takes the packet that was held up least in each direction, of the Delay_Reqs of the last 16 seconds and of the Syncs of the last 8. Together the two say how far the time is off and how well the path delay in use fits. The first plus a quarter of the second must be under 75 µs. If the packets of one direction fit and those of the other don't, that is so up to 120 µs.
- A step back of the master's time shows sooner. If the last 3 Syncs or more were all over 75 µs late, and since the last one before them a Delay_Req was 50 µs or more too early, the time isn't confirmed.
- When few packets come on time, it looks back for up to 32 seconds. If the master asks for less than one Delay_Req a second, it takes the last 16 instead, but none older than 128 seconds. A master that asks for one every 16 seconds gives so few that a right time often counts as not confirmed.
- A Sync that is more than 50 µs too early has a wrong time and doesn't count. If there are more than two of them, and they are more than a tenth, they do count, because the master's time has then most likely gone up. The driver looks at the earliest Sync of each eighth of a second only, so at more than 8 Syncs a second fewer wrong ones are enough for that. In simulation, 1 wrong Sync in 40 made a right time `unlocked` for 8% of the time at 16 a second, and for 63% at 32.
- One look at which the packets don't fit is enough for `unlocked`. For `locked` they must have fitted for 8 seconds, and at least 3 new ones must have come. So the word doesn't change back and forth with each packet.
- One answer with a wrong time can make it `unlocked` for about 24 seconds. That answer counts for 16 seconds, and then the others must have fitted for 8. It takes longer if no Sync has come within 75 µs of the driver's time since that answer. With a master that asks for one Delay_Req every 8 seconds it can take about 150 seconds.
- With [`peerDelay`](#peer-to-peer-delay) there are no Delay_Reqs. Then the neighbour's link must be measured, and the Sync held up least in the last 32 seconds must lie within 75 µs of the driver's time. That is weaker, because the time comes from the same Syncs.
- While the Mac is the grandmaster, the time is its own, and it is always `locked`. The Manager app says "This Mac" then.

While it is locked, `aes67ctl status` and Stats in the Manager app also show the largest possible error. By the packets of the last 16 seconds, the time can't be further off than that, whatever the delay is in each direction. It is the path delay or a little more, so it is a limit and not a measurement. It takes the packets' times to be right to within 15 µs. There is none with `peerDelay`, or while the Mac is the grandmaster. With a master that asks for one Delay_Req every 16 seconds or less often, it comes and goes, because the last 16 seconds don't always have a Delay_Req.

The check doesn't make the time more accurate, and it can't see everything:

- **A path that is slower in one direction.** The time is then off by half the difference for as long as that lasts, and the driver says `locked`. The largest possible error covers it.
- **A small step up in the master's time.** For most of the time that the driver needs to follow one, the packets still seem to fit.
- **A master whose time drifts away smoothly, or answers that are all wrong by the same amount.** Nothing in the packets shows either.
- **The first seconds after any change,** until packets have come that show it.

In simulation, `unlocked` covered these parts of the seconds in which the servo was locked and the time over 0.1 ms off. The second number is how many such seconds a run had. Nothing here was measured on a real network. Each row is from 200 runs or more, of 5 minutes each, and the last from 100:

| What happened | At 8 Syncs a second | At 1 a second |
|---|---|---|
| The master's time went up by 0.2, 0.3 or 0.45 ms | 6% of 0.7 s a run | 15% of 5.5 s |
| It went down by as much | 62% of 3.1 s | 89% of 13 s |
| The master ran 10 ppm slower from a moment on | 79% of 10 s | 73% of 14 s |
| Gaps in the Syncs | hardly ever off | 11% of 0.3 s |
| 1 Sync in 40 with a time that is 0.2 to 1 ms too early | 63% of 0.1 s | 90% of 0.6 s |
| Every 80 seconds, 4 answers with a time that is 0.4 ms too early | 100% of 152 s | 100% of 153 s |
| From a moment on only forged answers, all with the same delay that is too short | 11% of 223 s | 11% of 223 s |

After a step, the driver said `locked` with a wrong time for 16 seconds at most with one Delay_Req a second. With one every 16 seconds it was up to 36 seconds after a step down. With the forged answers it went on until the run ended.

A right time was called `unlocked` for less than 0.1% and for 0.3% of the time on a simulated network without faults, and for 2.3% and 9.0% on a rough one with many delayed or lost packets. A Mac's own timestamps vary more than those of the simulation. With packets recorded on a virtual Mac, and noise added like its own, it was 2.2% without a fault, for 28 seconds at most. With 40% more noise it was 3.7%.

The log has a line for each change of the word, and for `(time not confirmed)` changing to `(no Sync now)` or back. To keep the lines to two a minute, `PTP: locked` on the same timeline and a changed reason can come up to a minute later than in `aes67ctl status`. `unlocked` after `locked` comes at once. Releases up to 0.1.0-alpha.7 don't confirm the time, and write `PTP: not locked`. `aes67ctl` shows that as `unlocked` too.

### Path delay messages

The driver measures the network delay to the master by sending Delay_Req and timing the Delay_Resp. It logs one line when the state of that changes, starting `PTP: path delay:`. A line is true of the Delay_Req up to the time it was logged. `aes67ctl status` shows the last one with that time, so it can be out of date. It stops showing it when a later line says that the driver's domain has no master, that PTP has locked to another master, or that PTP has started again.

| The line says | What it means | What to check |
|---|---|---|
| `being measured` | The master answers and the driver uses the answers. The delay itself is on the `PTP: locked` line. | Nothing. |
| `M has not answered any of N Delay_Req` | Syncs arrive, but master M has not answered one Delay_Req since the driver started on it. | That `hybrid` matches what the master supports. That the master uses end-to-end delay: for peer-to-peer, see [`peerDelay`](#peer-to-peer-delay). That nothing on the way blocks UDP port 319 from the Mac or port 320 to it. |
| `no answer in time from M to the last N Delay_Req` | Master M has answered before, and Syncs still arrive, but these requests had no answer by the time the next was due. | Whether the master, a switch or a firewall changed at that time. Whether the master limits how many devices it answers. Packet loss. |
| `answers refused` ... `not from the master's address` | The answers name the master but come from another IP address than its Announces. | A master with two addresses, or another device using the master's identity. |
| `answers refused` ... `late, or the wrong sequence number` | The answers don't match the latest Delay_Req. | An overloaded master or network that answers after the next Delay_Req has gone. Another PTP program on this Mac that uses the same clock identity also causes these. |
| `answers refused` ... `from another clock, or another port of the master's clock` | The answers to the driver's Delay_Req don't come from the port that sends the Announces. | Two active masters in one domain, or a master that answers with a different port number from its Announces. |
| `answers refused` ... `the delay is zero or less, or far below the others` | The times in the answers can't be right against the Syncs. | A master whose Sync and Delay_Resp times disagree, a step in its time, or forged answers. |
| `could not send the last N Delay_Req` | macOS refused to send them. The brackets give the last error. | The Mac's own network: the interface, its address and its route. With `hybrid`, the route to the master's address. The driver then changes to multicast, as it does for unanswered ones, so this stays only if those can't be sent either, or while the master answers only some of them. |

Every line but the first also says what the driver does meanwhile. `carrying on with the last path delay` gives the delay it keeps using. `carrying on without a path delay` means it has none, so its time is behind the master's by the real network delay. The driver can follow the master without a path delay, so its clock goes on in any of these states. It says [`unlocked`](#locked-and-unlocked) if no answer has fitted its time for 16 seconds, if none has come for 32, or if none has come yet. One refused answer far below the others can still lower the delay in use, to at most 50 µs below the least delayed of the rest. `refused so far` counts the refused answers that came while a Delay_Req was waiting for its answer, since the driver started on this master and grandmaster. It counts them while the delay is being measured normally too.

While no line has been logged for a master, the first answer the driver uses gives `being measured`. Every other change needs at least four Delay_Req in a row over at least 4 seconds, either all with a used answer or all without one. That takes about 4 to 6 seconds at one a second, and several minutes at the slowest rate a master can ask for, one every 64 s. To go from one problem to another, all of them must have the new one, so a mix of problems keeps the old line. Lines are always at least 4 seconds apart, also when the master changes, so a first answer that comes sooner after a line is reported with a later answer, if no problem is logged first.

A master that answers only some requests:

- If it never misses a whole run of four over 4 seconds, for example when it answers one in three, the state stays `being measured`.
- If it does, for example when it answers one in eight at one a second, `no answer in time` is logged once. The driver still uses each answer that comes, but the state goes back to `being measured` only after four in a row are used.

With `hybrid`, requests that go unanswered or can't be sent make the driver change to multicast first, and it reports no answer only if those go unanswered too. If the Syncs stop as well, missing answers are not reported, because the master or the network has gone. For the same reason a master that sends Syncs more than 4 seconds apart is never reported as not answering. Answers that still come, used or refused, and requests that can't be sent are reported with or without Syncs.

### When the master is on another domain

The driver follows masters on its own `domain` only. When that domain has had no master for 10 seconds and another one has, the driver logs:

```
PTP: no master on domain 0; Announces on domain 1 from grandmaster 00-1D-C1-FF-FE-D1-7B-F3
```

While this Mac is [the grandmaster](#when-there-is-no-grandmaster) of its domain, the line starts `PTP: no master on domain 0 but this Mac`.

`aes67ctl status` shows the line on its `domain` row with the time it was logged. What it says, also how many more domains there are, is from that time. When no other domain has a master any more, the driver logs `PTP: no master on domain 0; no more Announces on other domains`, and the row goes. When its own domain gets a master, the driver logs nothing more about other domains, except with [`peerDelay`](#peer-to-peer-delay): then it logs `PTP: domain 0 has a master`, and the row goes. With or without `peerDelay`, these later PTP lines end the row too: `PTP: locked` to another device than this Mac, `PTP: unlocked (acquiring)`, `PTP: unlocked (interface not usable)`, `PTP: unlocked since` and `PTP: path delay:`, which only comes without `peerDelay`. When a master returns while the driver still holds its time, the `locked` line comes only once the time is confirmed, so without `peerDelay` it is normally the path delay line that ends the row.

Check which domain the grandmaster is meant to use, then set `domain` in `ptp.json` to it and restart Core Audio. The driver can't use a domain over 127, although it names one if it hears it: a larger value in `ptp.json` turns PTP off. In that case change the grandmaster's domain. The driver never changes domain itself. Announces aren't authenticated, so any device on the network can cause this line.

- A domain counts when two Announces on it have named the same grandmaster, the second while the first was still recent, and for as long as the last one is recent. Recent means at most 10 seconds old, or three times the interval the Announce carries if that is longer. The slowest interval the driver takes is 16 seconds, so that is at most 48 seconds.
- A master on the driver's own domain also needs two Announces to count. One that announces every 8 or 16 seconds can take longer than 10 seconds after a start, so the line can come once although the setting is right.
- If the grandmaster on the other domain changes, the new one counts only when the old one's last Announce is no longer recent and the new one has been named twice after that.
- Forged Announces can get in the way. A grandmaster or domain that is forged in two or more Announces can be the one named. A flood of Announces that each name a new grandmaster can keep a domain from counting, so that no line comes for it.
- Three or more grandmasters that take turns on one domain can delay the line. If the first one named announces at a 16 second interval and then stops after one Announce, the others may not count until that Announce is no longer recent, 48 seconds later.
- If several domains count, the line names the one heard for the longest without a break and ends with how many others there are, for example `, and on 2 more domains`. If they have been heard equally long it names the lowest number.
- The line is logged once, and again when the domain or the grandmaster it names changes, or when the driver's own domain has had a master in between. Lines are always at least 60 seconds apart, also the one that says there are no more Announces. A change that comes sooner is logged when the 60 seconds are over, if it still holds.
- A change of the PTP interface starts this again: what was heard before is forgotten, and the 10 seconds run from then.

### When PTP goes quiet

A switch with IGMP snooping sends PTP only to ports where a device has reported that it wants the PTP group, 224.0.1.129, and forgets a port that stops reporting. When nothing has come from the network on either PTP port for 10 seconds, or up to 48 seconds with a slow master (see below), the driver leaves the group, waits a second and joins it again, which makes the Mac send a new report. While the silence lasts it does this again 30 seconds after each join, so about every 31 seconds. The servo carries on meanwhile, so if it was locked and the same master comes back within the holdover limit, the driver keeps the same timeline.

| The line says | What it means | What to check |
|---|---|---|
| `no PTP multicast from the network on 'en0' for 10 s: joining 224.0.1.129 again` | Nothing came for that long: 10 seconds, or up to 48 with a slow master. | See the list below. |
| `cannot join multicast group` or `cannot leave multicast group` | macOS refused, with the reason. The driver tries again: a join every second until it works, a leave 30 seconds later if PTP is still quiet. Logged once until a rejoin works, or until the interface changes. | That the interface is still there and has an IP address. |

Both lines start with `PTP:`. The first is logged once for a silence, however many times the driver joins again, and not again until the driver has heard the master it follows, or has started again because the interface went away and came back. So one line and no lock means that the network has no PTP master the driver can use, or that joining again didn't help. A line every few minutes, with lock kept or regained in between, means that joining again does help but something keeps stopping PTP. Check:

1. Internet Sharing. `aes67ctl doctor` says whether an interface that `ptp.json` or `streams.json` uses is in a bridge, or is a bridge itself. A bridged Mac doesn't answer the switch's IGMP queries. Turn Internet Sharing off for that interface. For `"auto"`, `doctor` checks the interface that routes the group now.
2. The switch's IGMP snooping and querier. With snooping on, one device on the network must be the querier. Without one, the Mac is never asked to report and the switch forgets its port. Turn the querier on, or turn snooping off.
3. The master, the cable and the PTP VLAN, if the line comes once and PTP doesn't return.

What counts as something from the network:

- Any packet on UDP port 319 or 320 counts, in any PTP domain and usually even if it isn't PTP. An Announce, Sync or Follow_Up sent to the Mac's own address doesn't count, nor does a packet there that only looks like one by its first byte. A host that keeps sending to those ports hides a silence, and the driver then doesn't join again. Unless it poses as a PTP master it can't cause extra lines, and it can't make the driver join again sooner than 30 seconds after the last time.
- The driver's own packets don't count, nor do those of other programs on this Mac unless they act as a PTP master. With `hybrid`, the master's answers to the driver's unicast Delay_Req don't count either, because the switch forwards those without the group.
- If the shortest interval the Announces and Syncs carry is over 10/3 seconds, the driver waits for three of it instead of 10 seconds, at most 48 seconds. It learns the interval afresh after a start, a change of interface and each rejoin. If the first packet after a start or a change of interface takes more than 10 seconds to come, the driver can join again once before it, and log the line.

The driver misses whatever is sent in the second it is out of the group. If PTP returns just then, it waits for the master's next Announce and Sync, which can take longer than that second. On a switch port with fast leave, another device on the same port, for example behind a small unmanaged switch, also loses the group for about a second each time.

With `interface` empty, the driver looks up which interface the Mac's routing table uses for 224.0.1.129 when it opens its sockets, and does everything on that one. If the route moves to another interface, it opens its sockets again there. Without a route it takes the first Ethernet or Wi-Fi interface that is up. If there is none of those either, it doesn't join again after a silence and doesn't log the line. Name the interface to be sure.

Time the Mac spends asleep doesn't count. If another program on the Mac is in the same group on the same interface, the driver's leaving and joining doesn't make the Mac send anything.

### What `aes67ctl setup` does with the file

`aes67ctl setup` writes `ptp.json` again with the interface, domain and mode you give it. It keeps the values of `dscp`, `kernelSendTime`, `grandmaster`, `peerDelay`, `expectedGrandmasters` and `servo`, and drops any other field. Without `--send` and `--receive` it changes only this file, not the streams.

With `--ptp-grandmaster` or `--no-ptp-grandmaster` it sets `enabled` to `true`, `interface` and `grandmaster`, and keeps every other field. `domain` and `hybrid` change only if you give `--ptp-domain` or `--ptp-hybrid`.

With `--no-ptp` and a stream to set up, it leaves the file alone, and says so if PTP is on in it. With `--no-ptp` alone, as in `sudo aes67ctl setup --interface en0 --no-ptp`, it sets `enabled` to `false` and keeps every other field. It then doesn't check the interface or read `streams.json`. If PTP is already off there, or there is no file, it writes nothing and doesn't restart Core Audio. `--ptp-domain` and `--ptp-hybrid` do nothing with `--no-ptp`: `setup` says so, and without a stream it refuses them.

With `--keep` it changes only the fields you give an option for, see [Changing one setting](StreamSetup.md#changing-one-setting).

When it writes the file, it stops, says why and writes nothing if the existing `ptp.json`:

- isn't valid JSON, or is empty
- is larger than 64 KiB. The driver leaves PTP off with such a file
- is a symlink
- can't be read
- has, when PTP is turned on, a `dscp`, `kernelSendTime`, `grandmaster`, `peerDelay`, `expectedGrandmasters` or `servo` value the driver wouldn't accept
- has `peerDelay` set to `true` and you pass `--ptp-hybrid`

Fix the file or remove it, then run `setup` again. Without a `ptp.json`, `setup` writes a new one.
