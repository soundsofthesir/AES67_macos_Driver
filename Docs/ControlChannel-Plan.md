# Plan: a control channel between the apps and the driver

Date: 22 December 2026, for main at b5034cb. Issue: [#27](https://github.com/soundsofthesir/AES67_macos_Driver/issues/27).

This is a design. [Steps](#steps) says which parts are built. Steps 1 to 4, 6 and 8 are among them: the driver publishes status and the stream list, `aes67ctl status` and the Manager app show them, `aes67ctl reload` has the driver read `streams.json` again, and the driver adds, removes and moves streams for a program that an administrator runs. Statements marked **[not confirmed]** need a run on a Mac with the driver installed. [Step 0](#step-0-probe) checks the ones that this plan depends on. It doesn't check the ones about Unix sockets, shared memory and Authorization Services, which the plan doesn't use.

The probe of step 0 ran on two machines on 23 December 2026, and all ten items passed on both ([results](Spikes/S5-Control-Channel.md#results)). The first was a GitHub runner with macOS 15.8.3 and System Integrity Protection (SIP) off. The second was a virtual machine with macOS 27.3.1 and SIP on. "Step 0 showed" below means both, unless a version is named. Nobody has run it on macOS 26, or on macOS 13 to 15 with SIP on.

## The question

The Manager app and `aes67ctl` run as a user. The driver runs as `_coreaudiod` in Apple's sandboxed driver host. How can the apps read live status from the driver, and change its streams, without a restart of Core Audio?

Restarts are worth avoiding. They stop all audio on the Mac. On macOS 26.0.1, about 20 in one session left system audio daemons using all CPU until logout ([Setting up streams](StreamSetup.md#restarts-and-the-background-service)).

## Recommendation

1. **Use custom Core Audio properties on the AES67 device.** The driver already has one, the version (`aesv`), and `aes67ctl version` reads it. [Step 0](#step-0-probe) showed on macOS 15.8.3 and 27.3.1 that a client can also write one. This needs no helper process, no entitlement and no signing team.
2. **Send JSON text in them**, with stream entries in the form `streams.json` has.
3. **Start with status, which only reads.** Then add a reload of `streams.json` without a restart. Then add changes made directly by an app.
4. **Let only administrators change streams.** An app proves it by sending a key from a file that only administrators can read. This worked in step 0, also with SIP on. The owner [decided](#decisions) that administrators need no password.

## What happens today

| Who | How it gets its data |
|---|---|
| Driver | Reads `streams.json` and `ptp.json` when Core Audio loads it (`AES67Device` constructor, `Initialize`, `StartPtp`). `StreamManager` can add, remove and move streams while it runs, but nothing outside the driver can call it. |
| `aes67ctl status` | PTP: runs `log show` and looks for the driver's last "PTP: locked" and similar lines (`lastPtpLog`). Streams: reads `streams.json`, joins each multicast group itself for 2 seconds and counts packets (`probe`). Default output: asks Core Audio. |
| `aes67ctl add`, `remove`, `setup` | Write the files as root, then stop `coreaudiod` so that launchd starts it again. |
| Manager app | Before step 4: kept its own list in the user's `config.json`, which the driver never reads. From the driver it got only the device and its sample rate. |

That was before steps 3, 4 and 6. So `aes67ctl status` showed what is on the network and in the file, not what the driver does with it. It couldn't show lost or late packets, a stream that failed to start, or the PTP offset now.

## Limits of the driver host

Apple's text is in the overview of `CoreAudio/AudioServerPlugIn.h`, repeated in [QA1811](https://developer.apple.com/library/archive/qa/qa1811/_index.html):

- The driver may not call the client side of Core Audio.
- The host is sandboxed. The driver may read files only in its own bundle and the system's libraries, and write only to the system's cache and temporary directories.
- It may talk to other processes, but must list the Mach services it uses under `AudioServerPlugIn_MachServices` in its Info.plist.
- The host offers [storage](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/writetostorage) that lasts across restarts.

The real sandbox was less strict on macOS 26.0.1. [Spike S4](Spikes/S4-Config-Storage.md) showed that the driver can read and write `/Library/Application Support/AES67Driver`. The driver depends on that already, against Apple's text. A new channel should not add a second dependency of that kind. On macOS 27.3.1 the driver's process had no sandbox at all, on a real Mac and in the virtual machine ([S5](Spikes/S5-Control-Channel.md#the-sandbox-of-the-drivers-process)). Another macOS version can differ, so the driver must still cope with a refused file.

## Options

| | Custom properties | XPC | Unix socket | Watched file | Shared memory |
|---|---|---|---|---|---|
| Allowed by Apple's text | Yes | Yes, as a client of a listed service | Not mentioned | No, though it works today | Not mentioned |
| Extra process | None | A LaunchDaemon | None | None | None |
| Live status | Yes | Yes | Yes | By writing a file again and again | Yes |
| Changes, with an answer | Yes, the answer is a second read | Yes | Yes | Needs a second file for answers | Needs a protocol of its own |
| Caller's identity | Process ID, and a bundle ID for clients of the device. Both are weak proof | User ID and code signature | User ID | File owner and permissions | Permissions only |
| Paid signing needed | No | No for the user ID, yes in practice for the signature | No | No | No |
| Test in CI without installing the driver | Yes, all but Core Audio itself | Partly | Yes, all but the sandbox | Yes, all but the sandbox | Yes, all but the sandbox |

### Custom device properties

**How it works.** The driver lists its properties, and Core Audio carries the values between the driver and its clients. Two types are allowed, text (`CFString`) and property lists ([`AudioServerPlugInCustomPropertyInfo`](https://developer.apple.com/documentation/coreaudio/audioserverplugincustompropertyinfo)). A client reads, writes ([`AudioObjectSetPropertyData`](https://developer.apple.com/documentation/coreaudio/audioobjectsetpropertydata(_:_:_:_:_:_:))) and listens for changes ([`AudioObjectAddPropertyListenerBlock`](https://developer.apple.com/documentation/coreaudio/audioobjectaddpropertylistenerblock(_:_:_:_:))). The driver reports a change with [`PropertiesChanged`](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/propertieschanged). The header allows that call for a device when the change doesn't affect IO or the device's structure, as is the case here.

**What we know.** Reading works: a comment in `AES67Device.cpp` says so, and `aesv` depends on it. Writing works too: step 0 showed it on macOS 15.8.3 and 27.3.1, for an administrator and for the account `nobody`, with a small driver that uses libASPL as ours does. Two open source drivers also do it: [Background Music](https://github.com/kyleneideck/BackgroundMusic/blob/8c25450e9b0d3867417c4872018b03fb30c0c85c/BGMDriver/BGMDriver/BGM_Device.cpp#L1166) takes app volumes from its app this way, and [eqMac](https://github.com/bitgapp/eqMac/blob/04e5a3a9bd3a65f2b5105cf54a76d2c72a1d00d7/native/driver/Source/EQMDevice.swift#L98-L100) has three properties that can be written. libASPL calls property code on a thread that isn't real-time ([`Object.hpp`](https://github.com/gavv/libASPL/blob/v3.1.2/include/aspl/Object.hpp)).

**Limits.**

- A write has no answer. The header says a value counts as set only once the notification arrives. libASPL returns an error for an unknown or read-only property and for a value of the wrong size, but our setter function has no return value, so it can't report one of its own ([`Object.cpp`](https://github.com/gavv/libASPL/blob/v3.1.2/src/Object.cpp)). Overriding `SetPropertyData` allows that, and step 0 showed on macOS 15.8.3 and 27.3.1 that the error reaches the client. The result of a change has to be read separately in any case.
- The driver gets the client's process ID ([`SetPropertyData`](https://developer.apple.com/documentation/coreaudio/audioserverplugindriverinterface/setpropertydata)), which the header says is often 0. libASPL's setter doesn't pass it on, but the `SetPropertyData` override gets it. In step 0 it was the client's own each time, on macOS 15.8.3 and 27.3.1. For clients of the device, [`AudioServerPlugInClientInfo`](https://developer.apple.com/documentation/coreaudio/audioserverpluginclientinfo) links the process ID to a bundle ID. Both are weak proof: macOS uses process IDs again, and any program can be built with any bundle ID.
- The header describes no access control. Any process that can use Core Audio must be assumed able to write.
- Apple gives no size limit. Step 0 showed on macOS 15.8.3 and 27.3.1 that 1 MB passes, read and written. With 256 streams, the status is at most about 205 KB. The stream list is about 220 KB with names of 64 characters, and at most about 960 KB with every text at its [limit](#properties). Only a `streams.json` edited by hand, with fields or entries that the driver doesn't use, can make it larger.
- **A getter and a setter must return at once.** A slow one holds up other calls to its device, but not a running app's calls to other devices. Step 0 also showed two worse effects, on macOS 27.3.1 in a virtual machine, with [a second test driver](Spikes/S5-Control-Channel.md#sound-during-a-slow-call):
  - **The device's sound can stop.** If any app that uses Core Audio quits during the slow call, playing and recording on that device stop until the call returns. That app doesn't have to use the device. Calls of 0.1 seconds had this effect too. Other devices played on. Without an app that quit, there was one gap of 13 ms on the slow device in all runs, and it may come from the virtual machine.
  - **An app that starts has to wait.** Its first Core Audio calls wait for the end of the slow call, even if it wants another device.
- A developer [reported a memory leak](https://developer.apple.com/forums/thread/714936) in the driver host when property lists were written on macOS 12.5.1. We found no answer from Apple. Text values avoid the property list parsing named there. Step 0 showed on macOS 15.8.3 that they don't leak in the driver host: it didn't grow in 10,000 reads and 10,000 writes of 4 KB. `coreaudiod` stayed at 6.4 MB over the reads and grew from 6.4 to 6.9 MB over the writes. On macOS 27.3.1 the driver host didn't grow either. The probe doesn't judge `coreaudiod`, because other apps use `coreaudiod` too.
- libASPL's tracer writes several lines to the system log for each property call ([`Tracer.hpp`](https://github.com/gavv/libASPL/blob/v3.1.2/include/aspl/Tracer.hpp)). The driver's tracer writes nothing ([#595](https://github.com/soundsofthesir/AES67_macos_Driver/issues/595)), so an app that reads status once a second doesn't fill the log.

### XPC with a Mach service

**How it works.** The key in the driver's Info.plist lets the driver *connect to* a service. It doesn't let the driver *offer* one. A listener must be [advertised in its own process's launchd plist](https://developer.apple.com/documentation/xpc/xpc_connection_mach_service_listener), and the driver host's plist belongs to Apple. So this needs a LaunchDaemon of ours. The driver and the apps both connect to it, and it passes messages on.

**For it.** It has the best caller check. The daemon gets the caller's [user ID](https://developer.apple.com/documentation/xpc/xpc_connection_get_euid(_:)), and from macOS 12 it can [require a code signature](https://developer.apple.com/documentation/xpc/xpc_connection_set_peer_code_signing_requirement(_:_:)). Messages have answers.

**Against it.** It adds a process that must be installed, updated, removed and running, and a second connection that can break. A useful signature rule names a signing team ([TN3127](https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements)). Builds from source are signed ad hoc and have no team, so the rule would shut them out. The plain user ID check needs no team. No paid entitlement is needed. The driver host reached our service in step 0, also with SIP on.

This is the fallback if properties can't carry writes. On macOS 15.8.3 and 27.3.1 they can. Nobody has tested macOS 26.

### Unix socket

**How it works.** The driver listens on a socket file, and apps connect to it. [`getpeereid`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/getpeereid.3.html) gives the caller's user ID, which the caller can't fake.

**Against it.** Apple's text names Mach services as the way to other processes, and doesn't mention sockets. S4 tested files, not `bind` on a socket path, so it is **[not confirmed]** that the sandbox allows it, and a later macOS could stop it. We would also write our own message framing, time limits, client limits and cleanup of old socket files, all inside the audio host.

### A file that the driver watches

**How it works.** The driver watches its directory with [`kqueue`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/kqueue.2.html) and reads `streams.json` when it changes. It must watch the directory, because a save replaces the file.

**For it.** File permissions decide who may change streams, as today.

**Against it.** The writer gets no answer: it can't tell whether the driver saw the change or refused it. A hand edit takes effect at every save in the editor, finished or not. The driver would also see its own saves. Live status would mean writing a file about once a second, whether or not anyone reads it.

The good part, trust in the file's permissions, is kept in the recommendation: a property tells the driver to read the file again.

### Shared memory

**How it works.** The driver creates a block with [`shm_open`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/shm_open.2.html), and apps map it.

**Against it.** It gives no messages, no notifications and no caller identity beyond permissions. App and driver must agree on the exact memory layout, which is hard when their versions differ. If apps may write, the driver has to treat every value as able to change while it reads it. Whether the sandbox allows it is **[not confirmed]**.

It suits data that changes many times a second, such as level meters. Nothing in #27 does.

## Design

### Properties

All are on the device, global scope, main element, type `CFString`, holding JSON. The driver has a JSON parser with limits (`NetworkEngine/Json.h`), Linux CI can test it, and Swift reads JSON directly.

| Selector | Access | Content |
|---|---|---|
| `aesv` | read | Exists: the version text |
| `aesi` | read | Protocol version, the commands this driver knows, a random ID made at each load |
| `aess` | read | Live status: PTP, clock, and the counters and state of each stream |
| `aesl` | read | The stream list with a revision: entries as in `streams.json` but with long texts cut, and for each one not running, why (step 1 added what was missing for that). A receive stream that only waits for an app to use the device shows that in `aess`, not here, so starting audio doesn't change the list |
| `aesd` | read | The SDP of each send stream that is announced, by stream ID, for an app that offers to copy it |
| `aesq` | read, write | Write: one request with the key. Read: the results of the last 32 requests that had the right key |

`NetworkEngine/Control/ControlMessages.h` has the fields of all but `aesv` and `aesq`, and `Tests/ControlMessages` a sample of each. [Add, remove and remap](#add-remove-and-remap) has those of `aesq`.

Names and other texts can come from the network, and a SAP announcement has room for a name of almost 4 KB. So a text in a message has at most 128 bytes. A reason, and each of the three PTP sentences in `aess`, has at most 512. A longer one is cut between two characters and ends in an ellipsis, which the app shows as it is. The entries in `aesl` leave out `customAttributes` and `otherRefClocks`, two lists that a sender fills. This is safe because an app must tell streams apart by ID, never by name, and must never write an entry from `aesl` back to `streams.json`. No command here needs the full name. An app that wants it, or the fields left out, can read `streams.json`.

Status and list are separate because the list changes seldom. The driver notifies on `aesl` and `aesq`. It doesn't notify on `aess` or `aesd`. The app reads `aess` once a second while its window is open, and `aesd` with it while the advanced view shows a send stream, whose SDP can be copied there.

The SDP texts have a message of their own because of their size. An announced one has up to 1,448 bytes, and `aess` is read every second. In `aesl`, whose largest text is already about 960 KB, they could pass the 1 MB that step 0 tested. In `aesd` they are at most about 530 KB, and an SDP is whole or left out, never cut.

### Reading status

No getter may wait for `streamsMutex_`, which is held while streams start and stop. The one for the available sample rates reads an atomic instead. A getter that waits can stop the device's sound ([Limits](#custom-device-properties)). So a control thread builds the text and the getter returns a copy of the last one, under a lock held only for that copy. The control thread never holds that lock while it builds a text or waits.

The control thread sleeps unless someone reads. A read wakes it, and it refreshes the text once a second until 10 seconds after the last read. Every status has the time it was made, so an app can tell that the first one after a pause is old and read again. The driver makes the first texts while it loads, so there is a text from the first read on.

The thread also wakes for one pass when the list may have changed: a stream was added, removed or edited, a saved one was loaded or not, or the reason why one doesn't run changed. It wakes too when a send stream is announced with another SDP, so that the first read of `aesd` after a long time isn't of an old one. Otherwise an app that waits for the notice on `aesl`, without reading, would never get one. `StreamManager` has a callback for the reason, `setStreamReasonCallback()`. The thread notifies only if the new list differs from the last one.

Status holds what any user can read in `streams.json` today, counters, clock state and the names of the network interfaces in use, which any user can list too. It never holds the key described below.

Status doesn't say which apps use the device, because the driver can't know. On macOS 27.3.1, Core Audio calls the driver's `StartIO` once, for the first app that starts, and `StopIO` once, after the last one has stopped. It adds a client for each program that only reads the device's properties too. The Manager app can ask Core Audio itself, also as a standard user. This was right in each case tried on 27.3.1. The macOS 13.3 SDK doesn't have it and the 14.5 SDK does. Apple names no version, so the app asks whether the property is there, and shows no apps without it. It reads the list once a second while its window or menu is open: `kAudioHardwarePropertyProcessObjectList`, and for each process `kAudioProcessPropertyDevices`, `kAudioProcessPropertyIsRunningInput` and `kAudioProcessPropertyIsRunningOutput`. These don't say which of its devices a process records from, so the app compares what the other ones can do. An app that also uses another device of both directions counts as recording and playing.

### Changing streams

1. The app writes a request to `aesq`: the [key](#who-may-change-streams) on the first line, its own random ID on the second, then JSON with the command, the revision it saw and the data. The ID has its own line so that the setter can answer a request for a full queue without reading JSON.
2. The setter checks the size and then the key, before it reads anything else. Without the right key it returns an error and keeps nothing. So a program without the key can't fill the queue or push out anyone's results.
3. With the right key, the setter puts the request in a queue of at most 16 and returns. If the queue is full, it adds a refused result. It doesn't parse the JSON, read a file or wait for `streamsMutex_`, because a slow setter can stop the device's sound.
4. The control thread checks the request, applies it through `StreamManager`, waits for the save, stores the result and notifies.
5. The app finds its ID in the results. Without one after 10 seconds, it reads the key and the list again, as the key is new after a restart of Core Audio. It doesn't repeat the request blindly. A repeated ID gets the old result and isn't applied twice.

Every command needs the key. In the order they are added: `reload`, then `add` and `remove`, then `remap`.

A request with the right key is refused, with a reason a user can read, if:

- the list has changed since the revision it names, so two apps can't overwrite each other,
- the stream runs at another rate than the device. The app offers the rate change, as it does now. The driver doesn't change the rate on its own.

#### Add, remove and remap

`NetworkEngine/Control/ChangeRequests.h` has the fields of the requests. `Tests/ControlMessages` has a sample of each, `aesq-add-receive`, `aesq-add-replace`, `aesq-add-send`, `aesq-remove` and `aesq-remap`, and `aesq-results`, `aesq-add-replace-results` and `aesq-remap-results` with each kind of result. The names and numbers are those of `aesl`, so channels count from 0.

| Request | Fields |
|---|---|
| `add`, receive | `revision`, `direction` `"receive"`, `networkInterface`, `sdp`. Can have `deviceChannelStart`, and `replacesStreamID`: the receive stream whose place it takes. With that, `networkInterface` can be left out |
| `add`, send | `revision`, `direction` `"send"`, `networkInterface`, `sessionName`, `numChannels` (1 to 128). Can have `deviceChannelStart`, `connectionAddress`, `port` (5004 without it), `ptime` in ms, `sampleRate` and `ttl` (32) |
| `remove` | `revision`, `streamIDs` with 1 to 256 IDs from `aesl`. All of them go, or none |
| `remap` | `revision`, `streamID`, and `deviceChannelStart`: its new first channel, 0 to 127. It keeps its number of channels |

- **The SDP.** The driver's `SDPParser` decides, so only one parser counts. The app's own parser is then only for showing a preview. The stream can be unicast.
- **Interface.** `networkInterface` is a name such as `en0`, or `auto` if the user chose none. `auto` means the same as in `streams.json`: the interface that the routing table gives for the stream's address, and the stream moves when that route does. The driver saves it as `auto`. An address as the name is refused.
- **Channels.** Without `deviceChannelStart` the driver takes the first free ones in a row.
- **Address.** Without `connectionAddress` the driver takes a free one from 239.69.0.0/16. The third number is the last number of the interface's address, so Macs on one network start in different places. Free means that no stream of this driver has the address, on any port, sent or received. The driver doesn't know what other devices send. The app can look at the announcements and choose an address itself.
- **More than 8 channels to send** make one stream for each 8, on addresses in a row, as with `aes67ctl setup`. If one of them can't be added or doesn't start, none is.
- **Packet time and rate.** Without them the driver takes the device's rate and the standard packet time for it, 1 ms at 48 kHz.
- **Nothing is replaced unasked.** A stream that is there already, with the same address, port and direction, refuses the request, unless `replacesStreamID` names it.
- **A stream that isn't loaded** (off, failed, or with an entry that can't be read) keeps its channels, address and port. `remove` takes it out of `streams.json` and frees them. An entry without an ID that can be read can only be removed by hand.
- **A new stream that doesn't start** is refused and leaves nothing, so the user hears of it at once. A saved one is tried again, as before.

For `add` with `replacesStreamID`, which is for a corrected description:

- **One step.** The driver checks all it can first, then stops the old stream, starts the new one and saves once. If the new one doesn't start, the driver starts the old one again and refuses with `notStarted`. After any other refusal the old one has played on.
- **What can be replaced.** Only a receive stream, by one with the same address and port. Anything else is refused with `stream`.
- **What stays.** The ID, because after a `reload` an entry with another format keeps its ID too, and an app can keep the stream selected. Also the trim, the description, whether it is turned on, the creation time and the fields that this driver doesn't know. The interface stays unless the request names one. A source filter stays by the same rule as in `aes67ctl add`: not if the new SDP has one or comes from another sender, or the interface is another.
- **Inputs.** Without `deviceChannelStart` it stays on its first input if its new channels fit there. Otherwise it goes to the first free ones in a row. Its own old ones count as free. `added` in the result has the place.
- **The counts.** A stream that ran counts in `stopped` and in `started`, as after a `reload`. One that is turned off stays off, and counts in neither.

For `remap`:

- **No gap.** The stream that moves plays on too. The driver changes the channel number of its route, which the IO thread reads for each buffer, and restarts nothing. The sound of one buffer is all on the old channels or all on the new. An output buffer of more than 4096 frames is the exception: the driver takes it in chunks, and the change can fall between two of them. No packet is lost, and the counters go on. Until step 8b a move inside `StreamManager` stopped the stream and started it again, but nothing outside the driver could ask for one.
- **The new channels** can overlap the stream's own old ones. If another stream has one of them, or they go past the last one, the driver refuses with `channels`, and the stream plays on where it was. The reason names the other stream and all its channels. A stream that isn't loaded keeps its channels here too.
- **A part of a wide send stream moves alone.** The list has each part as a stream of its own, and `aes67ctl add send` with the address of a later part changes only that part too. To move a whole one, move its parts one by one, and to a higher channel the last one first if they would overlap.
- **A stream that isn't loaded** can move too. If it is turned off, only its entry changes. If it is turned on, the driver then tries to load it, as its old channels can be why it wasn't. A send stream that starts this way counts as [adding one](#no-work-on-audio-threads): the app warns first if its packets are longer than the output latency. If it can't be loaded, it stays on the new channels, and `aesl` says why. An entry that can't be read is refused with `stream`.
- **The counts.** `kept` has every stream that plays on, with the one that moved. `started` is 1 if the driver could load the stream, else 0.

The driver refuses a request with a field that it doesn't know, or that is there twice. Ignoring one could add another stream than the user asked for. The other limits: a name of 64 bytes, an SDP of 8 KB, an interface name of 15 letters and digits, and valid UTF-8 in all of it. The name of a send stream must not have control characters, line separators (U+2028, U+2029) or marks for the text direction (U+202A to U+202E, U+2066 to U+2069). A receive stream's name comes from its SDP, and the driver keeps it as the sender wrote it. So an app must make names from `aesl` safe before it shows them.

A result has these fields:

| Field | Content |
|---|---|
| `id`, `applied` | The request's ID, and whether the driver did it |
| `code`, `reason` | Why not. `reason` is for the user. `code` is for the app and stays the same when the words change. Without a `code`, the driver could not take the request at all, for example because of a full queue |
| `saved`, `saveProblem` | After `add`, `remove` and `remap`: whether `streams.json` has the change, and why not |
| `added` | The new streams, with `streamID`, `sessionName`, `connectionAddress`, `port`, `deviceChannelStart` and `numChannels` |
| `streams`, `needsRestart` | As after a `reload`: how many streams were kept, stopped, started and not loaded, and the settings that wait for a restart |

| `code` | Meaning |
|---|---|
| `request` | A field is missing, unknown or out of range |
| `listChanged` | The list has another revision. Read it again. A stream that fails to start changes the list too |
| `fileChanged` | Someone edited `streams.json`. A `reload` takes the edit |
| `fileBusy` | Another program is changing `streams.json`. Try again |
| `fileNotReplaceable` | `streams.json` is damaged, from a newer version, or can't be read |
| `interface` | The interface isn't there or has no IPv4 address |
| `rate` | The stream has another sample rate than the device |
| `channels` | The channels are in use, go past the last one, or too few are free in a row |
| `exists` | A stream has the address and port already |
| `stream` | The driver can't send or receive such a stream, can't read the entry of the one to move or replace, or can't replace that one with this |
| `notStarted` | The stream didn't start |
| `notFound` | No stream has the ID |

### Who may change streams

A send stream can put the Mac's sound on the network. macOS asks the user before an app may [capture system audio](https://developer.apple.com/documentation/bundleresources/information-property-list/nsaudiocaptureusagedescription). If any process could add a send stream, it could get the sound that goes to the AES67 device without that question. So changes need a check.

**The check.** At each load the driver writes a new random key to `/Library/Application Support/AES67Driver/control/key`. The driver compares the key in each request with its own. The installer makes the `control` directory, owned by `_coreaudiod`:

- Until step 6 only root could read the key (directory mode 0700, file mode 0600). That was enough for `sudo aes67ctl`.
- Since step 8a administrators can read it too, as [decided](#decisions). The directory has group `admin` and mode 0750. The key file gets the directory's group ([`open`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/open.2.html)) and mode 0640. Guests and standard users can't read it.

What this does and doesn't give:

- It works for builds from source, and needs no signing, entitlement or password prompt.
- If the directory is missing or isn't exactly as the installer made it, the driver refuses changes and status still works. [The checks](#checks-before-the-driver-writes-the-key) are below.
- It proves that the *user* is an administrator, not that the *app* is ours. Any program that an administrator runs can read the key. That is weaker than today, when a change needs `sudo` and a password.
- Other driver plug-ins run as `_coreaudiod` too, so they can read the key, with either mode. They can already write `streams.json` today.
- Listeners are told only [which property changed](https://developer.apple.com/documentation/coreaudio/audioobjectpropertylistenerproc), not its value, and the driver never returns a request. Step 0 showed on macOS 15.8.3 and 27.3.1 that another client can't see a written value, by reading or through a listener.

**Asking for a password each time** was the safer choice, and the owner [decided](#decisions) against it. It would use the same key, readable by root only: the app would run `aes67ctl` as root, which writes the file, reads the key and sends `reload`. [Authorization Services](https://developer.apple.com/documentation/security/authorization-services) could check a password inside the driver, but that needs a system service that the sandbox may block **[not confirmed]**.

**`reload` needs the key too**, though it only makes the driver read a file that root or the driver wrote. Otherwise any program could load a hand edit before the editor is ready.

**Anyone may read status.** Stream names and addresses are readable by every user in `streams.json` already.

#### Checks before the driver writes the key

Step 0 tried a wrong directory in several ways ([results](Spikes/S5-Control-Channel.md#the-key-file)). Owner and mode alone are not enough: an access control list (ACL) on the directory let a standard user read a key with mode 0600. So the driver does this at each load:

1. It opens the directory without following a link, and makes all later calls relative to that open directory.
2. It refuses the directory unless the owner is its own account, the mode is exactly the planned one, the group is the planned one (`wheel` in step 6, `admin` in step 8a), and there is no ACL. With mode 0750 and the group `staff`, every standard user could read the key.
3. It deletes the old key and creates a new file that must not exist yet (`O_EXCL` and `O_NOFOLLOW`). This replaces a link, a hard link or a file of another owner without touching what it pointed to. Opening the existing name instead wrote through a link.
4. It creates that file with mode 0600, clears its ACL and sets the final mode with `fchmod`. Then it checks the file's owner, group and mode, and only after that writes the key.
5. If any of this fails, it has no key and refuses every change.

**The installer repairs the directory on every install**, not only when it is missing. It replaces a link at `control` with a directory, sets owner, group and mode, removes the ACL (`chmod -N`), and then checks all four. Otherwise the driver would refuse a directory with an ACL for good. The same goes for a change of build: step 8a needs another group and mode than step 6, and going back to a step 6 build needs the old ones again.

### No work on audio threads

- Property calls and the control thread are not audio threads. The control thread runs at utility priority.
- The IO thread keeps reading `RxRouting` and `TxRouting` without locks. A removed stream's buffer is freed only after `unpublish()` has seen the last read end. A stream that moves keeps its buffer and its route, and `move()` waits in the same way before another stream may have the old channels. The control thread does that waiting.
- Counters are atomics that are read, never reset.
- The control thread stops first in `~AES67Device`, before PTP and the streams.
- A send stream with packets longer than the output latency that the device reports raises that latency (`UpdateOutputLatency`). The header puts latency among the changes that need [`RequestDeviceConfigurationChange`](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/requestdeviceconfigurationchange), and Core Audio may stop and restart IO for it. All apps on the device then have a short gap, of 39 to 48 ms in a virtual machine with macOS 27.3.1. The call must be made without `streamsMutex_`, because Core Audio may call `StopIO` meanwhile.
- The owner [allows that gap](#decisions) only for a new send stream with longer packets, with a warning first. The app gives the warning before it sends `add`, and `aes67ctl` before a `reload` that adds such a stream. A `reload` that gives an existing send stream longer packets counts as adding one.
- To know whether to warn, the app and `aes67ctl` compare the new packet length, in samples, with the output latency that the device reports now. They don't compare it with the streams in the list. Core Audio gives that latency as the output stream's latency ([`kAudioStreamPropertyLatency`](https://developer.apple.com/documentation/coreaudio/kaudiostreampropertylatency)), which `aes67ctl` reads. `aess` has the same number as `outputLatencySamples`. The packet length is `ptime` times the sample rate, divided by 1000 and rounded.
- Removing a stream must not cause a gap. So when the send stream with the longest packets goes, the driver keeps reporting the longer latency until Core Audio restarts or the sample rate changes. The cost: until then, apps are told a delay that is too long by the difference in packet length. So a `reload` only ever raises the latency.

### `streams.json` stays the saved state

- A change made in an app lasts after a restart. The driver saves each change it accepts, as `StreamManager` does now. A result says whether the change was applied and whether it was saved.
- If the file can't be saved over (damaged, or from a newer version), the driver refuses the change before it applies it. If the write itself fails, the stream runs, and the result says that it isn't saved. The next change that can be saved saves it too. A `reload` or a restart before that goes back to what the file has.
- The driver remembers what the file held when it last read or wrote it. If someone has edited it since, a change is refused until a `reload`, so no hand edit is lost.
- A hand edit of `streams.json` takes effect only after `aes67ctl reload`, which step 6 adds, or a restart. The driver doesn't watch the file.
- `reload` compares the file with the running streams. It stops only streams that are gone or different, then starts the new ones. The others play on. A file that can't be read changes nothing. An entry that can't be read stops its stream, and the result counts it.
- `reload` lets go of `streamsMutex_` for a moment between two streams, so `StartIO` and `StopIO` wait for one stream at most ([#71](https://github.com/soundsofthesir/AES67_macos_Driver/issues/71)). Until it is done, nothing saves the file, and the device keeps the sample rate that its streams had.
- `latencyMs`, `rtcp`, `clockSource`, `deviceName` and `ptp.json` still need a restart at first. The result of `reload` names the changed settings that wait for one.
- Since step 4 the app no longer reads or saves its `config.json`. Once it can change streams, it reads the file to offer the streams in it once, one by one, and leaves it where it is ([decision 3](#decisions)). A file from an older app doesn't say whether a stream sends or receives, so the app has to ask.

### Different versions of app and driver

- An update replaces the driver's files, but the old driver runs until Core Audio restarts. The app must go by what the running driver says.
- `aesi` has a major and a minor protocol number. Added fields and commands raise the minor number. Both sides ignore fields they don't know in a message or a result. The driver refuses an `add`, a `remove` or a `remap` with one. Minor number 1 added `smallestMarginMs` to a receive stream in `aess`: how long before its playout time the latest packet of the last second arrived. Minor number 2 added `aesd`, and these fields in `aess`: the network interface that each stream and PTP use now, whether `ptp.json` names PTP's, how long a stream has run, when a failed one is tried again, the format of the last packet refused for it, and the number of the other PTP domain that has a clock. It also has `add`, `remove` and `remap`, and `outputLatencySamples` in `aess`. Release 0.1.0-alpha.7 has minor number 2. Minor number 3 added two fields to `ptp` in `aess`. `timeConfirmed` says whether the last packets confirm the time, and only then do the app and `aes67ctl` say [`locked`](StreamConfig.md#locked-and-unlocked). `largestPossibleErrorNs` is the largest possible error while they do. `state` is still the servo's own, as before, so `locked` there doesn't say that the time is confirmed.
- The app offers only the commands in the driver's list. The driver refuses a command it doesn't know.
- With another major number, the app shows both versions and what to update, and nothing else.
- A driver without `aesi` is older than this plan. The app shows its `aesv` version and asks for an update. `aes67ctl` uses the log and a restart, as now.

### When the app isn't running

Nothing depends on the app. The driver loads `streams.json` at start, and streams, PTP and saving run as today. Without readers the control thread sleeps.

The keepalive service looks at `streams.json` only every 5 seconds. After the first send stream is added without a restart, it can take that long until the service runs IO. If no app uses the device meanwhile, that stream can skip packets ([#201](https://github.com/soundsofthesir/AES67_macos_Driver/issues/201)). The same delay applies when the last send stream is removed, which does no harm.

When Core Audio restarts, clients lose their listeners. The app listens for [`kAudioHardwarePropertyServiceRestarted`](https://developer.apple.com/documentation/coreaudio/kaudiohardwarepropertyservicerestarted), then finds the device by its UID again and reads everything. The new load ID in `aesi` tells it that counters started from 0.

## Steps

Each step is one PR unless it says otherwise. CI doesn't install the driver, but the tests already create a real `AES67Device` in the test process. They can call `GetPropertyData` and `SetPropertyData` on it, which covers everything except Core Audio and the sandbox. Those two get a check in the [hardware test guide](HardwareTesting.md). The check for step 2 comes with step 3, which has the first command that reads the messages.

| Step | Content | Needs first | Test in CI |
|---|---|---|---|
| 0 | [Probe](#step-0-probe) | nothing | It builds |
| 1 | Messages: `aesi`, `aess` and `aesl` as JSON, as plain functions. In a second PR, a small `StreamManager` change that stores why a start failed | nothing | A stream whose start fails reports the reason, and none once it runs. Linux and macOS: exact text for fixed input, text from the network escaped, the largest list, sample files kept for step 4 |
| 2 | The driver publishes them, with the control thread | 0 (items 1 (reading), 5, 7 (calls) and 8), 1 | Read them from a device in the test. A read returns while `streamsMutex_` is held. The thread sleeps without readers. ThreadSanitizer with reads during adds and removes |
| 3 | `aes67ctl status` shows driver status, and uses the log with an older driver | 2 | Printed text for the sample files, for no `aesi` and for another major number |
| 4 | The Manager app shows driver status and its stream list, read only | 2 | `ManagerApp/Tests` decodes the same sample files as step 1 |
| 5 | #141 part 1 (saved file), then #141 part 3 (start, stop, retry): two PRs | [#464](https://github.com/soundsofthesir/AES67_macos_Driver/pull/464) | Existing tests pass unchanged, and each part gets its own |
| 6 | The key, readable by root only, and the `control` directory from the installer. `aesq` with `reload`, and `aes67ctl reload`. `aes67ctl` uses it in place of a restart where it can, and warns before a `reload` that adds a send stream with longer packets | 0, 2, 5 | Requests with a wrong key or none leave the queue and the results as they were. A write returns while `streamsMutex_` is held. Installer tests check owner, group, mode and that there is no ACL, on a new install and over a link, an ACL and the directory of a step 8a build. A directory with a wrong owner, group or mode, with an ACL, or that is a link gives no key, and a link in place of the key file is replaced. Change the file under a running device: untouched streams lose no packet, a damaged file changes nothing, a repeated ID runs once, a full queue refuses. The reported latency stays when the send stream with the longest packets goes. `aes67ctl` warns when a new or changed send stream has longer packets than the reported latency, and not when they are equal or shorter |
| 7 | #141 part 2 (channels) | 5 | As step 5 |
| 8a | `add` and `remove`. The key readable by administrators | 6, 7 | Old revision, file edited meanwhile, failed save, no free channels, wrong rate. ThreadSanitizer with changes during IO. Installer tests for the new mode |
| 8b | `remap` | 8a | Move a stream during IO, to free channels and to taken ones. A failed move leaves it on its old channels |
| 8c | `replacesStreamID` in `add` | 8a, 8b | Each refusal with the old stream still playing. A new one that doesn't start. A replacement during IO, with ThreadSanitizer |
| 9 | The Manager app changes streams, warns before a send stream with longer packets, and offers the streams in `config.json` once | 4, 8b | Request text and each kind of result, against sample files. When the warning comes. The offer comes once, adds only what the user picks and leaves the file as it was |
| 10 | PTP and clock source changes without a restart ([#170](https://github.com/soundsofthesir/AES67_macos_Driver/issues/170)) | 6, [#438](https://github.com/soundsofthesir/AES67_macos_Driver/pull/438) | A PTP master on loopback: turn PTP on, change its domain and turn it off during IO |

Where the steps stand on 23 December 2026:

- **Built:** steps 1 to 7 and 8a to 8c. Step 2 is in `NetworkEngine/Control/ControlChannel.h`, and step 3 in `Tools/aes67ctl/LiveStatus.h` and `StatusReport.h`. Two facts of `status` are in no message, so it still looks for them in the log, and only when they matter: why PTP can't start, and that this Mac fails to send as the grandmaster. In step 4, `ManagerApp/Models/DriverMonitor.swift` reads the driver and `ManagerModel.swift` has what the window shows. With the window or the menu open, the app reads the status once a second. For the symbol in the menu bar alone it reads every 30 seconds, so the driver's control thread can sleep about two thirds of the time. Step 6 is in `NetworkEngine/Control/ControlKey.h` and `ControlRequests.h`, `NetworkEngine/StreamManagerReload.cpp` and `Tools/aes67ctl/Reload.h`. It ran in Core Audio in the virtual machine with SIP on: 328 reloads of 32 other streams caused no gap in a stream that didn't change. The slowest reload of such a set took 1.0 s. Nobody has tried it on a real Mac. Items 1, 5 and 8 passed, and so did the part of item 7 about calls. The sound part of item 7 is open, but step 2 doesn't depend on it, because its getters return a ready text at once.
- **Step 8a** is in `NetworkEngine/Control/ChangeRequests.h`, `NetworkEngine/NewStreams.h`, `NetworkEngine/StreamManagerChange.cpp` and `Tools/aes67ctl/DriverChange.h`. `aes67ctl add` and `remove` have the driver make the change if it can do exactly that. If a stream is replaced, or the driver refuses or can't save, they write the file and use `reload`, as in step 6. It ran in Core Audio in virtual machines with macOS 27.3.1, where the Manager app added and removed streams through the installed driver ([test status](TestStatus.md#known-limitations)). The layout of its key file passed in step 0 with SIP on (item 6).
- **Step 8b** is in `StreamManager::moveStream()`, `whyNotMove()` in `NetworkEngine/NewStreams.h` and `AudioRouting::move()` in `NetworkEngine/RTP/RxRouting.h`. `aes67ctl` has no command that moves a stream, so only the Manager app sends `remap`. It ran in Core Audio in a virtual machine: 2,949 moves while sound played lost no frame.
- **Step 8c** is in `StreamManager::replaceStream()` and `planReceive()` in `NetworkEngine/NewStreams.cpp`. `aes67ctl` still replaces a stream through the file and `reload`, as it can also replace a send stream. It ran in Core Audio in a virtual machine: 1,330 replacements while an app recorded, and the old and the new stream never sounded together. After each of 7 kills of Core Audio or the driver while replacements ran, `streams.json` had the stream exactly once.
- **Step 9, first part,** adds receive streams and removes streams in the Manager app. `ManagerApp/Models/StreamChanges.swift` has the steps of the window, `DriverChanger.swift` sends the requests, and `DriverRequests.swift` has their text. It reads the key for each change and never keeps it. A user without access to the key sees the streams and no buttons.
  - **Streams on the network** come from `aes67ctl browse --json`, which the app runs while its window shows the list. So the app has no second set of parsers, the app ends the search when it quits, and macOS counts the search as the app's for Local Network privacy. It ran with the installed app in a virtual machine with macOS 27.3.1, where Bonjour reports no error after "Don't Allow". So `aes67ctl browse` also tries to send to a multicast group, and says after a second of refusals that macOS denies it.
  - **Without an answer within 10 seconds** the app looks in the list that it reads after the change, and says whether the change is there. It never sends one twice.
  - **"Use 2 ch"** is on a receive stream with the wrong format if its sender announces another number of channels. It is one `add` with `replacesStreamID` and without an interface or a channel, so the stream keeps what the user has set, and the driver chooses the inputs. Of an unknown sender, two announcements for the same address that differ give no button.
- **Step 9, second part,** adds send streams, gives a stream other channels, and offers the streams that an earlier Manager app kept in `config.json`. `ManagerApp/Models/SendChoices.swift` has the choices, `OldStreams.swift` reads the old file and never writes it, and `MacSound.swift` sets the Mac's sound output.
  - **The address** is in 239.69.0.0/16, as the driver chooses it. The app also leaves out what the search has found, so the search runs while the form is open. It can't leave out an address before its sender has announced it. An address that the user types is compared with the same streams.
  - **"All Mac sound"** makes AES67 Device the Mac's sound output once, after the driver has added the stream. The choice is there only if the new stream gets outputs 1 and 2.
  - **The earlier output** stays in the app's settings until it has been set again. The app sets it by itself only when the user removes or moves the stream on outputs 1 and 2 in the app, and says so before. If that stream goes any other way, nothing starts to play by itself, as a sudden loud signal is worse than silence. The window then says "No stream carries the Mac's sound", with a button for the earlier output while that is plugged in.
  - **The earlier output is the last one other than AES67 Device** since the user chose "All Mac sound". If the user or macOS goes to headphones and back to AES67 Device, the app offers the headphones. It forgets the earlier output when no stream has outputs 1 and 2 any more and the Mac's output is another device than AES67 Device. It remembers or forgets only a second after a change of the output or of the streams, because macOS chooses another output for a moment while Core Audio restarts. It can't know what happened while it was closed.
  - **"Sound stops for a moment."** shows before a change if a new stream's packets are longer than `outputLatencySamples`.
  - **The old streams** show once, each with its own button. The first versions didn't save a direction, so those have a button for each.
- **The app's settings for the network, the clock and the latency** go another way until step 10, as the driver reads them only when Core Audio loads it. The app runs `aes67ctl setup --keep` as root, after macOS has asked for an administrator's password, and Core Audio restarts. It runs only the copy in the driver's bundle, `Contents/Helpers/aes67ctl`, and only if that file and every folder above it belong to root and nobody else can change them. With Homebrew on an Intel Mac a user can own `/usr/local/bin`. A driver without the copy is too old for the app's settings. The command gets a small fixed environment, and `aes67ctl` ignores its `AES67_` variables as root. `ManagerApp/Models/SettingsChange.swift` makes the arguments from checked values, and `SetupCommand.swift` hands each one to `osascript` as an argument of its own, never as part of a script. `DriverSetup.swift` has the steps. The window shows the first start only to an administrator, while the driver has no stream, `ptp.json` and `streams.json` don't exist, and there are no streams of an earlier app. It ran with the installed driver in a virtual machine with macOS 27.3.1, not yet on a real Mac or with a signed app.
- **Can start now:** step 10. No step waits for a [decision](#decisions) any more.

macOS 26 was not tested, but the versions before and after it gave the same answers. If reads give old values there (item 8), step 2 changes. If writes fail there (items 1, 2 and 4) or other clients see them (item 9), step 6 changes.

### What each step needs from the StreamManager split

[#141](https://github.com/soundsofthesir/AES67_macos_Driver/issues/141) has four parts.

- **Status (steps 1 to 4): none.** The queries exist. Step 1 added why a stream isn't running: `startFailure()` of `RTPReceiver` and `RTPTransmitter` gives the reason, `NetworkEngine/StreamLifecycle.h` stores it with the stream, and `listStreams()` returns it. `SavedStreamInfo::reason` has one for every saved stream that isn't loaded.
- **Reload (step 6): part 1 and part 3.** Part 1 is `NetworkEngine/StreamsFile.h`, the one place that knows what the file held and whether a save worked. `StreamManager::lastSave()` returns the result of a change's save, once the change has returned. `StreamsFile::changedSinceUse()` says whether someone has edited the file since. Part 3 is `NetworkEngine/StreamLifecycle.h`, the one way to start, stop and restart a single loaded stream. A saved stream that isn't loaded has none: `StreamManager` keeps its entry and still loads it.
- **Changes (steps 8a and 8b): also part 2.** That is `NetworkEngine/ChannelAllocator.h`. It lets a request be checked against free channels before anything is touched, and moves a stream only if its new channels are free.
- **Part 4 (announcing): no step needs it.** It is built too, in `NetworkEngine/StreamAnnouncer.h`: what a send stream announces, and with which version.

[#159](https://github.com/soundsofthesir/AES67_macos_Driver/issues/159) was needed too, and is done: callbacks now run without the streams lock, so the control thread can query the manager from one.

Step 10 has work of its own. `StartPtp` counts on the PTP clock living until the device is destroyed. That has to change before PTP can be turned off or replaced.

Per-app routing ([#142](https://github.com/soundsofthesir/AES67_macos_Driver/issues/142)) can later be another command and another section of `streams.json`. The app overhaul ([#38](https://github.com/soundsofthesir/AES67_macos_Driver/issues/38)) is done and uses this channel, since 0.1.0-alpha.7.

### Step 0: probe

A small driver and client next to the other spikes in `Tools/`, to run once on a real Mac, at a time the owner chooses. The code is in `Tools/ControlProbe`, and [S5](Spikes/S5-Control-Channel.md) says how to run it and has the [results](Spikes/S5-Control-Channel.md#results). It has run on a GitHub runner with macOS 15.8.3 and in a virtual machine with macOS 27.3.1 and SIP on, and all ten items passed on both. It needs one Core Audio restart to load it and one to remove it. Items 1 (reading), 5, 7 (calls) and 8 must be known before step 2, and the rest before step 6.

1. Text of 1 KB, 64 KB and 1 MB, read and written by a client, arrives whole.
2. A normal user and an administrator can both read and write.
3. Which process ID the driver sees, and whether an error from `SetPropertyData` reaches the client.
4. A change reaches a listener in another process.
5. The driver host's memory after 10,000 reads and 10,000 writes.
6. The driver can create the key file. With mode 0600 only root and `_coreaudiod` can read it, and with group `admin` and mode 0640 administrators can too.
7. A getter that takes 2 seconds: whether it holds up other apps' Core Audio calls or audio. The probe plays only to the default output. Sound on the slow device itself needed [another test](Spikes/S5-Control-Channel.md#sound-during-a-slow-call).
8. A value that changes once a second, without a notification from the driver: whether each read gets the new value, or Core Audio returns an old one it kept.
9. Whether another client can see a value that a client wrote, by reading the property or through a listener.
10. Whether the driver host reaches a Mach service of ours, listed in the probe's Info.plist and offered by a small LaunchDaemon that comes with the probe.

If item 8 shows old values, the driver has to notify on `aess` once a second too. It then no longer sees every read, so the control thread can't use reads to know when to sleep, and step 2 lets it run all the time. If writes fail (1, 2 or 4) or other clients see them (9), steps 1 to 4 still stand if reads pass, and steps 6, 8a and 8b use XPC with a daemon, if item 10 passes. The messages stay the same. On macOS 15.8.3 and 27.3.1 none of this happened.

`.github/workflows/control-probe.yml` runs the probe on a CI runner, and starts only by hand. The run showed that a driver can be installed, loaded and removed on a `macos-15` runner. So the AES67 driver could perhaps be tested there through Core Audio every night. Nobody has tried that yet. [S5](Spikes/S5-Control-Channel.md#on-a-github-runner) says which answers count for a real Mac.

## Decisions

The owner decided these four on 23 December 2026.

1. **Any administrator of the Mac may add, change and remove streams, without a password.** Guests and standard users can't. The cost: any program that an administrator runs can do it too. [Who may change streams](#who-may-change-streams) has the check.
2. **Adding a stream may interrupt the sound for a moment, with a warning first.** This is allowed only when a new send stream has longer packets than the output latency that the device reports now. Without a send stream since Core Audio started, that latency is 0, so the first one always gives the warning. [No work on audio threads](#no-work-on-audio-threads) says why it happens.
3. **The app offers once to add the streams saved in it, one by one.** They have never reached the driver. The old file stays where it is. The app never adds them on its own, because they could start sending.
4. **The probe may run on a real Mac, at a time the owner chooses.** It has not run there yet. No step needs that run any more. It would add sound on real hardware during a slow call (item 7), and macOS 26 if the Mac has it. It restarts Core Audio twice, a few minutes apart, and all sound stops for a moment each time.
