# streams.json and ptp.json

`aes67ctl` writes both files (see the README). This page is for reading them, or for editing them by hand.

The driver reads both files only when Core Audio loads it. After editing either one, restart coreaudiod with `sudo killall coreaudiod` or `sudo aes67ctl restart`.

## Where the driver looks

`streams.json`:

1. `$AES67_CONFIG_PATH`. If it is set, the driver uses only this path, even before the file exists.
2. `~/Library/Application Support/AES67Driver/`. This is for tests and tools only, because the installed driver's home is `/var/empty`.
3. `/Library/Application Support/AES67Driver/`

`ptp.json` is looked for in `$AES67_PTP_CONFIG_PATH`, then in the same two folders.

`aes67ctl` uses the system folder (3), or the two environment variables if they are set.

## streams.json

With no file, the driver creates one test receive stream (239.1.1.1:5004, 8 channels) and no send streams. A file with no streams, or none that load, stays as it is.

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
| `networkInterface` | The interface name, such as `en0`. Leave it empty to use the main interface. An IP address also works, but stops working when the address changes. |
| `dscp` | Optional, send streams only. The DSCP mark on the stream's packets, 0 to 63. Without it the driver marks them AF41 (34), as AES67 recommends. A stream with a value outside 0 to 63 doesn't load. |
| `sdp.connectionAddress`, `sdp.port` | The stream's multicast group and port. |
| `sdp.direction` | `recvonly` receives the stream; `sendonly` sends it. |
| `sdp.numChannels` | A send stream carries 1 to 8 channels, the AES67 limit. Its packets must also fit in one network packet, so it carries at most 5 channels at 88.2 and 96 kHz, 2 at 176.4 and 192 kHz, and 1 at 352.8 and 384 kHz. The driver doesn't load a wider send stream: it logs why and keeps the entry in the file. A receive stream may be wider, as long as its packets carry at most 1500 bytes of audio. |
| `sdp.encoding` | `L24` or `L16`. |
| `sdp.ptime`, `sdp.framecount` | Packet time in ms, and the samples per packet (48 at 48 kHz and 1 ms). |
| `sdp.ttl` | Multicast TTL for a send stream. 0 keeps it on this Mac. |
| `sdp.sessionID` | A send stream's SAP session ID. Keep it the same across edits, so receivers list the stream only once. |
| `sdp.sourceAddress` | Optional. A send stream announces its interface's current address whatever this says. |
| `sdp.ptpMasterMAC`, `sdp.ptpDomain`, `sdp.ptpVersion` | Optional, receive streams only. The PTP grandmaster the sender says it follows, its domain, and `IEEE1588-2008` (the default) or `IEEE1588-2019`. With PTP on, the driver logs a warning if this isn't the grandmaster it follows itself. |
| `sdp.otherRefClocks` | Optional, receive streams only. The sender's other `a=ts-refclk` values, as text without `a=ts-refclk:`. |
| `mapping.streamID` | A UUID that is unique per stream (`uuidgen` makes one). |
| `mapping.deviceChannelStart` | The first device channel, counted from 0. Inputs and outputs are numbered separately, so a receive stream and a send stream can both start at 0. |

The Mac's stereo output plays on device outputs 1 and 2 (`deviceChannelStart` 0, 2 channels). A 1-channel send stream on output 1 carries only the left channel.

To send more than 8 channels, use one send stream per 8 channels, each on its own multicast address and device channels. `aes67ctl setup --send-channels N` writes them: for 12 channels from 239.69.1.2 it writes "HOST out 1-8" on 239.69.1.2 with outputs 1-8, and "HOST out 9-12" on 239.69.1.3 with outputs 9-12, both on the same port. SAP announces each by its name. Running setup again with the same address replaces all of them, and so does `aes67ctl add send` with the same address and name. `add` with a different `--name`, or aimed at a later part's address rather than the first, changes only the entry on that address. Setup refuses, and writes nothing, if the addresses would go past .255, or if an address after the first already has another entry on the same port: a send stream, a receive stream, or an entry it can't read.

`aes67ctl remove` on any part's address removes every part of the split. Parts are told apart from streams that are only named like them by their session IDs: setup gives each part after the first the first part's session ID plus its number, and the driver keeps session IDs when it saves the file. So "Bus 1-8" and "Bus 9-16" written by hand on neighbouring addresses stay separate. If the first part is missing, `remove` still finds the other parts from the ones left. An entry `aes67ctl` can't read counts as a part only if its name, address, port, direction and session ID can still be read; otherwise it is removed only by its own address.

When the driver saves the file, it keeps disabled streams and entries it can't read. If the file isn't valid JSON, the driver copies it to `streams.json.bak` and leaves it in place. `aes67ctl` refuses to change a file that isn't valid JSON.

## ptp.json

PTP is off unless `ptp.json` turns it on:

```json
{ "enabled": true, "interface": "en0", "domain": 0, "hybrid": false }
```

- `interface` is a name, an address, or `""` for the main interface.
- `domain` is 0 to 127.
- `hybrid` sends Delay_Req unicast to the master instead of multicast.
- `dscp` is optional: the DSCP mark on every PTP packet the driver sends, 0 to 63. Without it the driver marks them EF (46), as AES67 recommends.
- `kernelSendTime` is optional, `false` by default. When `true`, the Delay_Req send time (t3) comes from the kernel stamp on the driver's own multicast Delay_Req as it loops back, instead of the time read before sending. This is for testing: it has not been measured on hardware yet ([#143](https://github.com/soundsofthesir/AES67_macos_Driver/issues/143)), and a stamp later than the real send time would make the path delay look too short. It has no effect with `hybrid`.
- `servo` is optional: tuning for the clock that follows the master. See below.

A file that can't be read, or that has a value the driver doesn't accept, leaves PTP off, and the driver's log says why. With PTP on, the driver sends about one Delay_Req packet a second onto the network.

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
| `windowSeconds` | 64 | 32 to 128 | How many seconds of Syncs the driver works out the master's time and rate from. | Lower it on a clean wired network if the master's rate drifts and the driver should follow sooner. Raise it if few packets arrive undelayed. Longer takes more memory and processor time, and a step in the master's time under 0.5 ms can take longer to follow ([#339](https://github.com/soundsofthesir/AES67_macos_Driver/issues/339)). |
| `lockThresholdNs` | 100000 | 50000 to 250000 | How close, in nanoseconds, a Sync must be to the time the driver expected to count as good. A quarter of the last 16 must be good to lock. To stay locked, an eighth of the last 64 must be within twice this. | Raise it on Wi-Fi or in a virtual machine if PTP doesn't lock or keeps losing lock. The clock can then be further off while the driver reports it as locked. Lower it on a clean wired network to lose lock sooner when timing gets worse. |
| `holdoverLimitSeconds` | 60 | 10 to 120, and below `windowSeconds` | How long the driver carries on with the last known time after the master goes quiet, or after it loses lock, before it lets go of the clock. | Raise it to ride out longer gaps. The clock drifts for as long as the gap lasts. Lower it to let a received stream steer the clock sooner. |
| `maxRateErrorPpm` | 500 | 200 to 800 | The most the master's clock rate may differ from this Mac's, in parts per million. Beyond it the driver never locks. | Raise it only if the master's clock, or a virtual machine's, is known to be that far off. Above 500, a step in the master's time may not be confirmed if it sends only one Sync every 2 s. |

`holdoverLimitSeconds` must be below `windowSeconds`, whether the window is set or left at 64. If it isn't, PTP stays off. If you leave `holdoverLimitSeconds` out and set a window of 60 or less, the driver uses a limit 4 s below the window, so 36 for a window of 40. After a gap longer than the window the driver has only new Syncs to work from, and can be wrong about the time for a while after it locks again. Staying below the window makes that less likely but doesn't rule it out ([#342](https://github.com/soundsofthesir/AES67_macos_Driver/issues/342)).

`lockThresholdNs` isn't the only test for lock. The driver's last 16 estimates must also agree within 50 µs, and no setting changes that, so a higher threshold may not be enough on a very noisy network. The driver also uses the threshold when the same grandmaster starts arriving through another device: it starts a new timeline unless the new path agrees with the old one to within the threshold and the path delay is no more than the threshold. At 50000, any path delay over 50 µs starts a new one.

When PTP is on, the driver logs the four values it uses, on the line that starts `PTP: servo window`. If it refuses the file, it logs `PTP: off` with the reason. A setting whose name is misspelled is ignored, so check after a change:

```bash
sudo log show --last 10m --predicate 'subsystem == "com.aes67driver" AND composedMessage BEGINSWITH "PTP: "'
```

### What `aes67ctl setup` does with the file

`aes67ctl setup` writes `ptp.json` again with the interface, domain and mode you give it. It keeps the values of `dscp`, `kernelSendTime` and `servo`, and drops any other field. With `--no-ptp` it leaves the file alone. It stops, says why and writes nothing if the existing `ptp.json`:

- isn't valid JSON, or is empty
- is a symlink
- can't be read
- has a `dscp`, `kernelSendTime` or `servo` value the driver wouldn't accept

Fix the file or remove it, then run `setup` again. Without a `ptp.json`, `setup` writes a new one.
