# Setting up streams

This is the reference for `aes67ctl`, the command that sets up streams. The [README](../README.md#setting-up-a-stream) has a short start for one stream, also with the Manager app. `aes67ctl help` lists every option.

`aes67ctl` sets up streams without editing JSON. `en0` in these examples is often Wi-Fi on a MacBook: run `networksetup -listallhardwareports` and use the `Device:` name under your AES67 network's port instead.

On macOS 15 or later, `status` and `browse` need Local Network permission when you run them from a terminal app other than Terminal. If the app is listed in System Settings > Privacy & Security > Local Network, turn it on there. macOS allows Terminal without asking.

## Checking the Mac with doctor

```bash
aes67ctl doctor --interface en0
```

`doctor` checks the driver, the interface's link and IPv4 address, whether the interface is bridged (Internet Sharing) and whether a VPN has taken the multicast route of the streams on it. A stream without an interface of its own gets a warning if a VPN has taken its route, because it then moves to the VPN. With PTP on, it says whether PTP is locked, and warns if it isn't. `doctor` also checks for a bridge on every interface that `ptp.json` and `streams.json` use, with or without `--interface`. `doctor` fails if the driver isn't loaded, or if an enabled stream or enabled PTP names an interface that the Mac doesn't have, such as an unplugged adapter, or one without a link or an IPv4 address, such as a port without a cable. An interface that is in a bridge makes `doctor` fail, even if the stream or PTP that names it is off. One that is a bridge itself, such as Thunderbolt Bridge, only gets a warning. It only reads.

## Setting up with one command

```bash
sudo aes67ctl setup --interface en0 --send 239.69.1.2
```

`setup` does these steps in order:

1. Checks the driver and the interface you give it, as `doctor` does, and stops on a failure. It doesn't check the other interfaces that `ptp.json` and `streams.json` use.
2. Writes a 2-channel send stream carrying the Mac's stereo output, and turns PTP on for that interface.
3. Restarts Core Audio once, or only [reloads the streams](#restarts-and-the-background-service) if PTP was already set like this.
4. Makes "AES67 Device" the default output. It does this only with `--send`, because without a send stream the Mac's sound would go nowhere. `--no-default-output` leaves the output as it is.
5. Waits up to 30 seconds for PTP to be [`locked`](StreamConfig.md#locked-and-unlocked), then reports packets and level for each stream. With a master that doesn't answer the driver's Delay_Req, it always waits the full time. If PTP is still `unlocked`, it says what to do next or the likely reason, if the driver's log shows enough. The stream runs either way.

Options:

- `--receive <group>` adds a receive stream, which appears on device inputs 1 and 2.
- `--send-channels` sets the send channel count, from 1 to 128. `--receive-channels` sets the receive channel count, from 1 to 8.
- `--ptp-domain` sets the PTP domain, from 0 to 127. The default is 0.
- `--ptp-hybrid` sends Delay_Req unicast, as some grandmasters need. If four or more in a row go unanswered or can't be sent over at least 4 seconds, the driver sends them multicast until the master, grandmaster or interface changes.
- `--ptp-grandmaster` lets this Mac be the PTP master, see [PTP](#ptp). It stays on in later runs, and `setup` says so, until you give `--no-ptp-grandmaster`. Both turn PTP on, and keep the domain and the other settings in `ptp.json`.
- `--no-ptp` with a stream leaves `ptp.json` alone. If PTP is on in that file, `setup` says so and names the command that turns it off.

## PTP

Most AES67 devices play a stream only if they share a PTP clock with its sender, so one device on the network has to be the PTP master. Turn that on in a mixing desk or another audio device. Only if none can do it, try the Mac as the master:

```bash
sudo aes67ctl setup --interface en0 --ptp-grandmaster
```

The Mac takes over when its PTP domain has had no master for 20 seconds, and stops when another one appears. No other device has been tried with it yet. Each restart of Core Audio, which a change to PTP needs, interrupts the clock of the whole network. The Mac takes over again after 6 seconds without a master, and the time doesn't jump. While the Mac sleeps, the network has no clock, so keep it awake. [StreamConfig.md](StreamConfig.md#when-there-is-no-grandmaster) has the details.

Without `--send` and `--receive`, `setup` changes only PTP. The streams and the default output stay as they are:

```bash
sudo aes67ctl setup --interface en0            # turns PTP on
sudo aes67ctl setup --interface en0 --no-ptp   # turns PTP off
```

If PTP is already off, the second one changes and restarts nothing. Turning PTP on again sets domain 0 and no hybrid mode, unless you pass `--ptp-domain` and `--ptp-hybrid` again. With one of the grandmaster options, both stay as they are in `ptp.json`. Use the first one after `add receive --session`, which doesn't turn PTP on.

### Changing one setting

With `--keep`, `setup` changes only the settings that you give. It leaves every stream, the default output and all other settings as they are:

```bash
sudo aes67ctl setup --keep --ptp-domain 3        # another domain
sudo aes67ctl setup --keep --latency 4           # the receive latency, 2 to 20 ms
sudo aes67ctl setup --keep --interface en7       # PTP on another interface
sudo aes67ctl setup --keep --no-ptp-hybrid       # Delay_Req multicast again
```

The domain, the interface and the hybrid mode don't turn PTP on. Both grandmaster options do, and `--no-ptp` turns it off. If [`clockSource`](StreamConfig.md#clock-source) in `streams.json` keeps PTP off, a grandmaster option also sets it back to `"auto"`, and `setup` prints a line that says so. Streams stay on the interface they were added on. If one of the settings can't be used, `setup` says why and writes nothing. Otherwise it restarts Core Audio, unless you add `--no-restart`. The Manager app changes its settings with this command, in the copy of `aes67ctl` that is in the driver's own bundle.

## Running setup again

Running `setup` again with the same group replaces that stream; other streams stay. If the stream was on another interface, `setup` and `add` name that interface: one group can't be used on two networks at once. It refuses to replace a receive stream that has another format or channel count, such as one from `add receive --session`: run the command that `setup` prints to keep that stream, or remove it first. To change a stream's group, remove the old one first, for example with `sudo aes67ctl remove 239.69.1.2 --no-restart`. Otherwise `setup` refuses, because the old stream still uses the device channels. Unless you pass `--no-ptp` or one of the grandmaster options, it also sets the domain and hybrid mode in `ptp.json` again, so pass `--ptp-domain` and `--ptp-hybrid` every time if you need them.

When there was no `streams.json`, drivers up to 0.1.0-alpha.5 saved a test receive stream on 239.1.1.1 that takes inputs 1 to 8. It stays there when you update the driver. While it is there, `setup --receive` refuses. Remove it first with `sudo aes67ctl remove 239.1.1.1 --no-restart`, then run `setup`.

## More than 8 channels

An AES67 send stream carries at most 8 channels. With `--send-channels` over 8, `setup` writes one stream per 8 channels, on the next device channels and the next groups after `--send`. It refuses, and writes nothing, if one of those groups already has another entry on the same port: a send stream, a receive stream, or an entry `aes67ctl` can't read. Running `setup` or `add send` again with the same `--send` group and name replaces every part. `add` with another `--name`, or aimed at a later part's group, changes only the entry on that group. `remove` on any part's group removes every part. [StreamConfig.md](StreamConfig.md) has the details.

## Adding a stream another device announces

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

## From one Mac to another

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

## Giving a send stream's description to other equipment

Some equipment doesn't list announced streams and wants the description (SDP) pasted in. `aes67ctl sdp` prints it for a send stream, given by its name, its address or `address:port`. A unicast stream isn't announced, so this is the only way to get its description.

```bash
aes67ctl sdp "Studio-Mac out" | pbcopy
```

It is the text the driver announces, except for the version number in the `o=` line, which is the time now. It names the PTP grandmaster that the driver follows, which it reads from the driver's log, so use an administrator account. Without PTP it names no grandmaster and warns. If the driver isn't loaded, or refuses the stream (because its device channels, address or `streamID` are taken, for example), or the device's sample rate, the clock or the Mac's address isn't known, or Core Audio doesn't answer, it prints only the reason and exits with 1. macOS drops old log lines, so after a long time the clock may not be known until `sudo aes67ctl restart`. The command can't see whether the driver could start the stream, and says so. Reasons and warnings go to stderr. Paste the description again after a change of grandmaster, address or format. This hasn't been tried with real equipment yet.

## Sending and receiving at once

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

32 channels both ways, with no streams saved yet and at most one restart of Core Audio, at the end:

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

## Seeing which channels and addresses are in use

`aes67ctl list` prints one line per stream: direction, multicast group and port, channel count, device channels, interface and session name. After the 4-channel example above:

```
$ aes67ctl list
send     239.69.1.2:5004  4 ch  outputs 1-4  en0  Studio-Mac out
receive  239.69.1.1:5004  4 ch  inputs 1-4  en0  Studio-Mac in
```

`aes67ctl status` prints the same mapping with packets per second and peak level for each group, which shows which streams are carrying audio. It doesn't listen to a unicast stream, because that could take the driver's packets, or to a disabled one.

For a receive stream, `status` counts only packets with the sender, payload type and size that the driver expects. It can't see packets that the driver drops for coming too late or too early. If the sender uses another payload type, or packets of another size, it says what differs: `payload type 98, the stream expects 97: the driver can't play it`. Packets of another size come from another channel count, sample format, sample rate or packet time. Two formats whose packets have the same size can't be told apart. To take the format from the sender's announcement, add the stream again with `add receive --session`. Without a description, add it again by its group with `--payload-type`, `--encoding`, `--rate`, `--packet-time` and `--channels`.

For a send stream, `status` counts only packets from this Mac, and names another device that sends to the same group.

In releases after 0.1.0-alpha.6, the driver reports its own status, and `status` prints it in a row below each stream:

```
receive  239.69.1.1  2 ch  inputs 1-2  en0  1000 packets/s, peak -20.0 dBFS
         running, 360000 packets received, 3 lost, 4 late
```

The numbers count from when the stream last started, and those that are 0 are left out. [HardwareTesting.md](HardwareTesting.md#receive-test-device-to-mac) says what each means. `timing restarts` counts how often the driver lined the stream up with the clock again, for example after the sender restarted. `not running:` is followed by the reason. `waiting for an app to use the device` is no fault: a receive stream runs only while an app uses the device. The row also says if the stream's addresses, interface, format, channels, trim, TTL or DSCP in `streams.json`, or whether it is enabled, have changed since the driver loaded it. `sudo aes67ctl reload` then has the driver use them.

The `ptp` and `clock` rows then show the state now, with the offset from PTP, instead of the last line in the log. That needs no administrator account. If `status` can't use what the driver reports, a `driver` row says why, and the `ptp` row comes from the log. This also happens if `aes67ctl` and the driver are too far apart in version.

A receive stream can have a source address, which `add receive --session` takes from the announcement. The driver plays only packets from that address. Both commands show it, as in `from 10.0.0.5`, and `status` counts only its packets. If only another device sends to the group, `status` says so: `no packets from 10.0.0.5, but 10.0.0.9 is sending`. If the address is wrong or the sender's has changed, run `aes67ctl add receive --session` again, with `--first-channel` set to the stream's first input. That takes the new address from the announcement and keeps the stream on the same inputs. If `--session` can't find the stream, run `sudo aes67ctl remove 239.69.12.1 --no-restart` with its group first, then add it by its group. Without the `remove`, the new stream keeps the old address and stays silent. `remove` takes every stream on that group, sent or received and on any port, so add the others again too. The new stream accepts any sender but loses the saved port, inputs and format, so give those with `--port`, `--first-channel`, `--channels`, `--payload-type`, `--encoding`, `--rate` and `--packet-time`. A trim is lost too. Versions before this check could save a wrong address and ignored it, so look at `status` after an update if a stream goes silent.

A send stream's source address is the IPv4 address of its interface (`ipconfig getifaddr en0`). Without a source address, neither command shows which device sends a receive stream.

## Commands

| Command | What it does |
|---|---|
| `aes67ctl status` | Whether the driver isn't loaded or another version than the installed one is running, whether PTP is [locked or unlocked](StreamConfig.md#locked-and-unlocked) and why, or why that isn't known (with a driver up to 0.1.0-alpha.6 it comes from the log, which only an administrator can read, and macOS drops old lines), when PTP last failed to start, another PTP domain that has a master if the driver's own has none or only this Mac, whether this Mac fails to send as the grandmaster, the last grandmaster ignored because it isn't in `expectedGrandmasters` if the driver follows none, and whether the path delay is being measured, what the device's clock follows, then packets per second and peak level on each stream's group, from its source address if it has one, and what the driver says of the stream. Last, whether the device is the default output, and whether its input or output is muted or at volume 0. If Core Audio doesn't answer within 5 seconds, it leaves out what it would have asked. It only listens. |
| `aes67ctl list` | The configured streams, their device channels and their source addresses. |
| `aes67ctl browse --interface en0` | The streams other devices announce over SAP, and those RAVENNA and NMOS devices offer, as they are found, and what would stop each from playing here. Also Dante devices that announce none. It runs until Ctrl-C or `--seconds`. With `--json` it prints a JSON object on each line and checks nothing, as the Manager app needs it. It sends only mDNS queries, and asks RAVENNA devices for their streams' details over RTSP, and NMOS registries and devices over HTTP. |
| `aes67ctl sdp <name or address>` | The description of a send stream, to paste into other equipment. |
| `sudo aes67ctl add send\|receive <group> --interface en0` | Adds one stream. `--channels` sets its size (default 2). It goes on the first free device channels in its direction, or from `--first-channel` if given. For a receive stream, `--payload-type`, `--encoding`, `--rate` and `--packet-time` set the format (default 97, L24, 48000 and 1). |
| `sudo aes67ctl add receive --session <name> --interface en0` | Adds the receive stream with that name, as its sender describes it over SAP, RTSP or NMOS. |
| `sudo aes67ctl remove <group>` | Removes the streams on a group. On any part's group of a send split into 8-channel parts, it removes every part. |
| `sudo aes67ctl reload` | Has the driver read `streams.json` again without a restart. Only streams that were changed or removed stop. |
| `sudo aes67ctl restart` | Restarts Core Audio so the driver reads both files again. |
| `aes67ctl version` | Versions of `aes67ctl`, the installed driver, the driver Core Audio is running and the package installed last. For `aes67ctl` and the running driver it also names the git commit and, in a release after 0.1.0-alpha.6, the release: `0.1.0 build 25 (abc1234, v0.1.0-alpha.7)`. The package has the build number at the end, as in `0.1.0.25`. It says so if `aes67ctl` and the installed driver have different builds, and so does `doctor`. Include it in bug reports. |

The device runs at one sample rate, and `add` and `setup` write 48 kHz streams, except `add receive --session`, which keeps the announced rate, and `add receive --rate`. If a new stream would change the device's rate so that saved streams no longer play, both commands name those streams, write nothing and exit with 1.

An option or argument that a command doesn't have is an error: `aes67ctl` names it, changes nothing and exits with 2.

## Exit codes for scripts

For scripts, `status` and `doctor` exit with 0 when they find nothing wrong, and with 1 in these cases:

- `status`: while it listened, no packets came from this Mac for an enabled send stream, or the driver can play none of those that came for a receive stream. Also if it can't use `streams.json`. It doesn't check streams that are unicast or name no interface. A silent receive stream or PTP without a lock doesn't change the exit code. Nor does a receive stream whose interface the Mac doesn't have, which gets `interface not found` on its line, or one whose interface has no address, which gets `interface has no IPv4 address`. Both make `doctor` fail. `setup` ends with the same report and returns its exit code, so it can also exit with 1 after it has set up the streams.
- `doctor`: a line starts with `FAIL`, as for a `streams.json` or `ptp.json` that it can't use. A line that starts with `warn` doesn't change the exit code. A file that it can't read without `sudo` gets a `warn` line.
- Both: the driver isn't loaded.

## Restarts and the background service

`add` and `remove` have the driver add or remove the streams and save them. If it can't do that, for example because a stream replaces another one, they change `streams.json` and have the driver reload it, as `setup` always does. Streams that didn't change play on, and other apps' sound isn't interrupted. The commands print how many streams started, stopped and stayed. They restart Core Audio, which stops all sound on the Mac for a moment, in these cases:

- `setup` changed `ptp.json`.
- No stream runs, and the new ones have another sample rate than the device.
- The driver can't reload, or gives no result within 10 seconds. A `reload` line says why, as it does in the case above. Releases up to 0.1.0-alpha.6 can't.

If a new or changed send stream has longer packets than the output latency that the device reports, the device's sound can stop for a moment when that stream starts. A `warning` line says so first.

`reload` also applies what you changed in `streams.json` by hand. If the driver can't use the file, it says why, nothing changes and it exits with 1. If only some streams can't be loaded, or an entry can't be read, the others run, and it says how many and also exits with 1. A stream whose entry can't be read after an edit stops. It never restarts Core Audio. Changes to `latencyMs`, `rtcp`, `clockSource`, `deviceName` and `ptp.json` still need `restart`, and `reload` names those that wait for one.

Pass `--no-restart` to make several changes without a reload or a restart, then run `reload` once, or `restart` if you changed PTP. Neither changes the default output, so after `setup --send` with `--no-restart`, choose "AES67 Device" in System Settings > Sound yourself. Restart as rarely as you can: on macOS 26.0.1, about 20 restarts in one session left system audio daemons using all CPU until logout.

While a send stream is configured, a background service (`com.aes67driver.keepalive`, which runs `aes67ctl keepalive`) keeps the device running and plays silence to it. Without a running client, macOS throttles the driver and send streams skip packets ([#201](https://github.com/soundsofthesir/AES67_macos_Driver/issues/201)). While it runs, the Mac doesn't go to sleep on its own, and receive streams stay joined. macOS lets you switch off background services in System Settings > General > Login Items (Login Items & Extensions on newer macOS). Leave this one on. `aes67ctl doctor` warns if a send stream is enabled and the installed service isn't running. Its messages go to the unified log. An administrator can read them with `/usr/bin/log show --last 1d --predicate 'subsystem == "com.aes67driver" AND category == "keepalive"'`.

Receive streams join their multicast group only while an app is using the device. A switch with IGMP snooping won't forward the stream until then. Send streams start when the driver loads and send silence when nothing is playing.

## Files and log messages

The driver reads `streams.json` and `ptp.json` from `/Library/Application Support/AES67Driver/` when Core Audio loads it, and `streams.json` again at a `reload`. [StreamConfig.md](StreamConfig.md) describes both files, for editing by hand. `ptp.json` also takes optional [servo settings](StreamConfig.md#servo-settings), for networks where PTP doesn't lock or keeps losing lock.

With PTP on, the driver log says `PTP: locked to grandmaster` once it has the master's time and has confirmed it; [StreamConfig.md](StreamConfig.md#locked-and-unlocked) says what `locked` and `unlocked` mean. If it logs `PTP: no PTP multicast from the network`, nothing has come for 10 seconds or more and the driver is joining the PTP group again. If that line comes back every few minutes, something keeps stopping PTP on its way to the Mac, most likely the switch (see [Known limitations](TestStatus.md#known-limitations)); [StreamConfig.md](StreamConfig.md#when-ptp-goes-quiet) says what to check. `PTP: no master on domain 0; Announces on domain 1` means that the master uses another domain than `ptp.json`; [StreamConfig.md](StreamConfig.md#when-the-master-is-on-another-domain) says more. Lines that start `PTP: path delay:` say whether the master answers the driver's Delay_Req; [StreamConfig.md](StreamConfig.md#path-delay-messages) says what to check for each.

Driver logs go to the unified log: `sudo log show --info --predicate 'subsystem == "com.aes67driver"'`, or `/usr/bin/log stream --info` with the same predicate to watch live. If a stream is silent, look for a line with its name and `isn't running:` or `RTP: no packet yet for`. When a stream loses, refuses or plays too late some of its packets, or fails to send them, its counts go there on a line that starts with `Stream counters:`, at most once a minute. The line also says how close packets came to their deadlines: for a receive stream, how many ms before its playout time each packet arrived (the margin, 0 or less is too late), and for a send stream, how many ms after its due time each packet was handled.

## If Core Audio crashes

If the sound stops and "AES67 Device" goes away for a moment, a part of Core Audio may have crashed. macOS then stores a crash report in `/Library/Logs/DiagnosticReports`, and moves older ones to `Retired` in that folder. Use an administrator account to read them.

Drivers from other makers run in processes with the same name, so look for the files that mention this one:

```bash
grep -rl AES67Driver /Library/Logs/DiagnosticReports
```

A file it lists is probably about this driver. Nobody has reported a crash of the driver yet, so this is not certain. The [report script](HardwareTesting.md#the-report-script), `aes67driver-report --interface en0`, lists the crash reports of Core Audio too and says for each whether it mentions the driver. It leaves out what is in them.

To report the crash, open the file in a text editor and read it first. It can have the Mac's name, identifiers of the Mac and the paths of other software. Then compress it in Finder and add the `.zip` to a [bug report](https://github.com/soundsofthesir/AES67_macos_Driver/issues/new?template=bug-report.yml).

## Choosing the device by its UID

Apps that pick a device by UID need `com.aes67.driver.device`, or the UID of a [renamed device](StreamConfig.md#device-and-channel-names). JACK is one: `-d` takes the UID. With anything else (including the name "AES67 Device") it uses the system default device without saying so, or stops with `Cannot open default device` if the default input and output are different devices.

```bash
jackd -d coreaudio -d com.aes67.driver.device -r 48000 -p 256
```

With JACK 1.9.22:

- The first start waits, without a message, until you answer the microphone question.
- After Core Audio restarts, for example after `sudo aes67ctl setup`, stop `jackd` and start it again. It either quits or keeps running without sound.
- If it stops with `Did not get buffer size notification...` or hangs while it starts, Core Audio may be overloaded after [many restarts](#restarts-and-the-background-service). This also happens with other audio devices. If Activity Monitor shows `coreaudiod` using a lot of CPU, restart the Mac.

## Updating from 0.1.0-alpha.5 or earlier

A new package replaces the installed driver and keeps your streams and PTP settings. Before you update, read these points:

- Run `sudo aes67ctl list`. If it shows "Test AES67 Stream" on 239.1.1.1 and you don't use that group, run `sudo aes67ctl remove 239.1.1.1`. Those versions added the stream themselves.
- If you have edited `streams.json` by hand, run `grep sampleRate "/Library/Application Support/AES67Driver/streams.json"`. Streams at other rates than 48000 didn't run before, and now they can. If no 48 kHz stream loads, the device starts at the other rate and its send streams go on air at once. Set `enabled` to `false` for each stream you don't want to run.
- The driver starts at 0 dB and not muted each time Core Audio restarts, also at the end of the update, and now asks Core Audio not to restore an earlier volume or mute. If you turned the output of "AES67 Device" down or muted it, turn down the receiving equipment first. If you did that to its input, recordings get louder, so lower the level in the recording app. For a level that stays, set [`trimDb`](StreamConfig.md#level-trim) on the stream after the update. If you set it before, 0.1.0-alpha.5 deletes it at its next save.
- If a receive stream goes silent after the update, check its `sourceAddress` and `connectionAddress` under `sdp` in `streams.json`. The driver now ignores packets that come from another sender or were sent to another address. [StreamConfig.md](StreamConfig.md) has the exact rules. After you correct a field, run `sudo aes67ctl reload`. Adding the stream again by its group doesn't correct a wrong `sourceAddress`, because the new stream keeps it.
