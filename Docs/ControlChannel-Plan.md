# Plan: a control channel between the apps and the driver

Date: 22 December 2026, for main at b5034cb. Issue: [#27](https://github.com/soundsofthesir/AES67_macos_Driver/issues/27).

This is a design. None of it is built. Statements marked **[not confirmed]** need a run on a Mac with the driver installed. [Step 0](#step-0-probe) does those runs.

## The question

The Manager app and `aes67ctl` run as a user. The driver runs as `_coreaudiod` in Apple's sandboxed driver host. How can the apps read live status from the driver, and change its streams, without a restart of Core Audio?

Restarts are worth avoiding. They stop all audio on the Mac. On macOS 26.0.1, about 20 in one session left system audio daemons using all CPU until logout ([README](../README.md)).

## Recommendation

1. **Use custom Core Audio properties on the AES67 device.** The driver already has one, the version (`aesv`), and `aes67ctl version` reads it. This needs no helper process, no entitlement and no signing team.
2. **Send JSON text in them**, with stream entries in the form `streams.json` has.
3. **Start with status, which only reads.** Then add a reload of `streams.json` without a restart. Then add changes made directly by an app.
4. **Let only administrators change streams.** An app proves it by sending a key from a file that only administrators can read. This has to be checked by step 0. The owner decides this in [question 1](#questions-for-the-owner).

## What happens today

| Who | How it gets its data |
|---|---|
| Driver | Reads `streams.json` and `ptp.json` when Core Audio loads it (`AES67Device` constructor, `Initialize`, `StartPtp`). `StreamManager` can add, remove and move streams while it runs, but nothing outside the driver can call it. |
| `aes67ctl status` | PTP: runs `log show` and looks for the driver's last "PTP: locked" and similar lines (`lastPtpLog`). Streams: reads `streams.json`, joins each multicast group itself for 2 seconds and counts packets (`probe`). Default output: asks Core Audio. |
| `aes67ctl add`, `remove`, `setup` | Write the files as root, then stop `coreaudiod` so that launchd starts it again. |
| Manager app | Keeps its own list in the user's `config.json`, which the driver never reads. From the driver it gets only the device and its sample rate. |

So `aes67ctl status` shows what is on the network and in the file, not what the driver does with it. It can't show lost or late packets, a stream that failed to start, or the PTP offset now.

## Limits of the driver host

Apple's text is in the overview of `CoreAudio/AudioServerPlugIn.h`, repeated in [QA1811](https://developer.apple.com/library/archive/qa/qa1811/_index.html):

- The driver may not call the client side of Core Audio.
- The host is sandboxed. The driver may read files only in its own bundle and the system's libraries, and write only to the system's cache and temporary directories.
- It may talk to other processes, but must list the Mach services it uses under `AudioServerPlugIn_MachServices` in its Info.plist.
- The host offers [storage](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/writetostorage) that lasts across restarts.

The real sandbox was less strict on macOS 26.0.1. [Spike S4](Spikes/S4-Config-Storage.md) showed that the driver can read and write `/Library/Application Support/AES67Driver`. The driver depends on that already, against Apple's text. A new channel should not add a second dependency of that kind.

## Options

| | Custom properties | XPC | Unix socket | Watched file | Shared memory |
|---|---|---|---|---|---|
| Allowed by Apple's text | Yes | Yes, as a client of a listed service | Not mentioned | No, though it works today | Not mentioned |
| Extra process | None | A LaunchDaemon | None | None | None |
| Live status | Yes | Yes | Yes | By writing a file again and again | Yes |
| Changes, with an answer | Yes, the answer is a second read | Yes | Yes | Needs a second file for answers | Needs a protocol of its own |
| Caller's identity | Process ID only | User ID and code signature | User ID | File owner and permissions | Permissions only |
| Paid signing needed | No | No for the user ID, yes in practice for the signature | No | No | No |
| Test in CI without installing the driver | Yes, all but Core Audio itself | Partly | Yes, all but the sandbox | Yes, all but the sandbox | Yes, all but the sandbox |

### Custom device properties

**How it works.** The driver lists its properties, and Core Audio carries the values between the driver and its clients. Two types are allowed, text (`CFString`) and property lists ([`AudioServerPlugInCustomPropertyInfo`](https://developer.apple.com/documentation/coreaudio/audioserverplugincustompropertyinfo)). A client reads, writes ([`AudioObjectSetPropertyData`](https://developer.apple.com/documentation/coreaudio/audioobjectsetpropertydata(_:_:_:_:_:_:))) and listens for changes ([`AudioObjectAddPropertyListenerBlock`](https://developer.apple.com/documentation/coreaudio/audioobjectaddpropertylistenerblock(_:_:_:_:))). The driver reports a change with [`PropertiesChanged`](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/propertieschanged). The header allows that call for a device when the change doesn't affect IO or the device's structure, as is the case here.

**What we know.** Reading works: a comment in `AES67Device.cpp` says so, and `aesv` depends on it. libASPL calls property code on a thread that isn't real-time ([`Object.hpp`](https://github.com/gavv/libASPL/blob/v3.1.2/include/aspl/Object.hpp)).

**Limits.**

- A write has no answer. The header says a value counts as set only once the notification arrives. libASPL's setter also returns nothing, so the client always gets "no error" ([`Object.cpp`](https://github.com/gavv/libASPL/blob/v3.1.2/src/Object.cpp)). The result has to be read separately.
- The driver gets the client's process ID ([`SetPropertyData`](https://developer.apple.com/documentation/coreaudio/audioserverplugindriverinterface/setpropertydata)), which the header says is often 0. libASPL's setter doesn't pass it on, but `SetPropertyData` can be overridden. A process ID is weak proof in any case, because macOS uses the numbers again.
- The header describes no access control. Any process that can use Core Audio must be assumed able to write.
- Apple gives no size limit. The largest status could be some hundred kilobytes. **[not confirmed]**
- A slow getter or setter would hold up a Core Audio thread, and perhaps other apps' calls. Both must return at once.
- A developer [reported a memory leak](https://developer.apple.com/forums/thread/714936) in the driver host when property lists were written on macOS 12.5.1. We found no answer from Apple. Text values avoid the property list parsing named there. **[not confirmed]** that they don't leak.

### XPC with a Mach service

**How it works.** The key in the driver's Info.plist lets the driver *connect to* a service. It doesn't let the driver *offer* one. A listener must be [advertised in its own process's launchd plist](https://developer.apple.com/documentation/xpc/xpc_connection_mach_service_listener), and the driver host's plist belongs to Apple. So this needs a LaunchDaemon of ours. The driver and the apps both connect to it, and it passes messages on.

**For it.** It has the best caller check. The daemon gets the caller's [user ID](https://developer.apple.com/documentation/xpc/xpc_connection_get_euid(_:)), and from macOS 12 it can [require a code signature](https://developer.apple.com/documentation/xpc/xpc_connection_set_peer_code_signing_requirement(_:_:)). Messages have answers.

**Against it.** It adds a process that must be installed, updated, removed and running, and a second connection that can break. A useful signature rule names a signing team ([TN3127](https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements)). Builds from source are signed ad hoc and have no team, so the rule would shut them out. The plain user ID check needs no team. No paid entitlement is needed. Whether the driver host reaches our service on current macOS is **[not confirmed]**.

This is the fallback if step 0 shows that properties can't carry writes.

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
| `aesl` | read | The stream list with a revision: entries as in `streams.json`, and for each one not running, why |
| `aesq` | read, write | Write: one request. Read: the results of the last 32 requests |

Status and list are separate because the list changes seldom. The driver notifies on `aesl` and `aesq`. It doesn't notify on `aess`. The app reads that once a second while its window is open.

### Reading status

The getter must not wait for `streamsMutex_`, which is held while streams start and stop. So a control thread builds the text and the getter returns a copy of the last one, under a lock held only for that copy.

The control thread sleeps unless someone reads. A read wakes it, and it refreshes the text once a second until 10 seconds after the last read. Every status has the time it was made, so an app can tell that the first one after a pause is old and read again.

Status holds only what any user can read in `streams.json` today, plus counters and clock state. It never holds the key described below.

### Changing streams

1. The app writes a request to `aesq`: its own random ID, the command, the revision it saw, the key and the data.
2. The setter checks the size, puts the request in a queue of at most 16, and returns. If the queue is full, it adds a refused result.
3. The control thread checks the request, applies it through `StreamManager`, waits for the save, stores the result and notifies.
4. The app finds its ID in the results. Without one after 10 seconds, it reads the list again and doesn't repeat the request blindly. A repeated ID gets the old result and isn't applied twice.

Commands, in the order they are added: `reload`, then `add`, `remove` and `remap`. For a receive stream, `add` takes SDP text, and the driver's `SDPParser` decides. That leaves one parser that counts. The app's own parser is then only for showing a preview.

A request is refused, with a reason a user can read, if:

- the key is missing or wrong (not needed for `reload`),
- the list has changed since the revision it names, so two apps can't overwrite each other,
- the stream runs at another rate than the device. The app offers the rate change, as it does now. The driver doesn't change the rate on its own.

### Who may change streams

A send stream can put the Mac's sound on the network. macOS asks the user before an app may [capture system audio](https://developer.apple.com/documentation/bundleresources/information-property-list/nsaudiocaptureusagedescription). If any process could add a send stream, it could get the sound that goes to the AES67 device without that question. So changes need a check.

**The check.** At each load the driver writes a new random key to `/Library/Application Support/AES67Driver/control/key`. The installer makes the `control` directory: owner `_coreaudiod`, group `admin`, mode 0750. The key file gets the directory's group ([`open`](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/open.2.html)) and mode 0640. Administrators and root can read it, and other users can't. The driver compares the key in each request with its own.

- It works for builds from source, and needs no signing, entitlement or password prompt.
- If the directory is missing or has another owner or mode, the driver refuses changes and status still works.
- It proves that the *user* is an administrator, not that the *app* is ours. Any program that an administrator runs can read the key. That is weaker than today, when a change needs `sudo` and a password.
- Listeners are told only [which property changed](https://developer.apple.com/documentation/coreaudio/audioobjectpropertylistenerproc), not its value, and the driver never returns a request. That no other client can see a written value is **[not confirmed]**.

**Asking for a password each time** needs no key. The app runs `aes67ctl` as an administrator, which writes the file, and `reload` applies it. [Authorization Services](https://developer.apple.com/documentation/security/authorization-services) could check a password inside the driver, but that needs a system service that the sandbox may block **[not confirmed]**.

**`reload` needs no key.** It only makes the driver read a file that root or the driver wrote. If the file hasn't changed it does nothing, so calling it often does no harm.

### No work on audio threads

- Property calls and the control thread are not audio threads. The control thread runs at utility priority.
- The IO thread keeps reading `RxRouting` and `TxRouting` without locks. A removed stream's buffer is freed only after `unpublish()` has seen the last read end. The control thread does that waiting.
- Counters are atomics that are read, never reset.
- The control thread stops first in `~AES67Device`, before PTP and the streams.
- A send stream with a longer packet than any other changes the device's output latency (`UpdateOutputLatency`). The header puts latency among the changes that need [`RequestDeviceConfigurationChange`](https://developer.apple.com/documentation/coreaudio/audioserverpluginhostinterface/requestdeviceconfigurationchange), and Core Audio may stop and restart IO for it. All apps on the device could then have a short gap. The call must be made without `streamsMutex_`, because Core Audio may call `StopIO` meanwhile. See [question 3](#questions-for-the-owner).

### `streams.json` stays the saved state

- The driver saves each change it accepts, as `StreamManager` does now. A result says whether the change was applied and whether it was saved.
- If the file can't be saved over (damaged, or from a newer version), the driver refuses the change before it applies it. If the write itself fails, the stream runs, and the result says that it isn't saved.
- The driver remembers what the file held when it last read or wrote it. If someone has edited it since, a change is refused until a `reload`, so no hand edit is lost.
- `reload` compares the file with the running streams. It stops only streams that are gone or different, then starts the new ones. The others play on. A file that can't be read changes nothing.
- `latencyMs`, `rtcp` and `ptp.json` still need a restart at first. The result of `reload` names the changed settings that wait for one.
- The app's `config.json` is no longer used once the app can change streams. See [question 4](#questions-for-the-owner).

### Different versions of app and driver

- An update replaces the driver's files, but the old driver runs until Core Audio restarts. The app must go by what the running driver says.
- `aesi` has a major and a minor protocol number. Added fields and commands raise the minor number. Both sides ignore fields they don't know.
- The app offers only the commands in the driver's list. The driver refuses a command it doesn't know.
- With another major number, the app shows both versions and what to update, and nothing else.
- A driver without `aesi` is older than this plan. The app shows its `aesv` version and asks for an update. `aes67ctl` uses the log and a restart, as now.

### When the app isn't running

Nothing depends on the app. The driver loads `streams.json` at start, and streams, PTP and saving run as today. Without readers the control thread sleeps.

When Core Audio restarts, clients lose their listeners. The app listens for [`kAudioHardwarePropertyServiceRestarted`](https://developer.apple.com/documentation/coreaudio/kaudiohardwarepropertyservicerestarted), then finds the device by its UID again and reads everything. The new load ID in `aesi` tells it that counters started from 0.

## Steps

Each step is one PR unless it says otherwise. CI doesn't install the driver, but the tests already create a real `AES67Device` in the test process. They can call `GetPropertyData` and `SetPropertyData` on it, which covers everything except Core Audio and the sandbox. Those two get a check in the [hardware test guide](HardwareTesting.md).

| Step | Content | Needs first | Test in CI |
|---|---|---|---|
| 0 | [Probe](#step-0-probe) | nothing | It builds |
| 1 | Messages: `aesi`, `aess` and `aesl` as JSON, as plain functions | nothing | Linux and macOS: exact text for fixed input, text from the network escaped, the largest list, sample files kept for step 4 |
| 2 | The driver publishes them, with the control thread | 1 | Read them from a device in the test. A read returns while `streamsMutex_` is held. The thread sleeps without readers. ThreadSanitizer with reads during adds and removes |
| 3 | `aes67ctl status` shows driver status, and uses the log with an older driver | 2 | Printed text for the sample files, for no `aesi` and for another major number |
| 4 | The Manager app shows driver status and its stream list, read only | 2 | `ManagerApp/Tests` decodes the same sample files as step 1 |
| 5 | #141 part 1 (saved file), then #141 part 3 (start, stop, retry): two PRs | [#464](https://github.com/soundsofthesir/AES67_macos_Driver/pull/464) | Existing tests pass unchanged, and each part gets its own |
| 6 | `aesq` with `reload`. `aes67ctl` uses it in place of a restart where it can | 2, 5 | Change the file under a running device: untouched streams lose no packet, a damaged file changes nothing, a repeated ID runs once, a full queue refuses |
| 7 | #141 part 2 (channels) | 5 | As step 5 |
| 8 | The key, and `add`, `remove`, `remap`. The installer makes the `control` directory | 6, 7, question 1 | Wrong or no key, old revision, file edited meanwhile, failed save, no free channels, wrong rate. ThreadSanitizer with changes during IO. Installer tests check owner and mode |
| 9 | The Manager app changes streams, and `config.json` goes away | 4, 8, question 4 | Request text and each kind of result, against sample files |
| 10 | PTP and clock source changes without a restart ([#170](https://github.com/soundsofthesir/AES67_macos_Driver/issues/170)) | 6, [#438](https://github.com/soundsofthesir/AES67_macos_Driver/pull/438) | A PTP master on loopback: turn PTP on, change its domain and turn it off during IO |

### What each step needs from the StreamManager split

[#141](https://github.com/soundsofthesir/AES67_macos_Driver/issues/141) has four parts.

- **Status (steps 1 to 4): none.** The queries exist.
- **Reload (step 6): part 1 and part 3.** Part 1 gives one place that knows what the file held and whether a save worked. Today a save's result is lost in `StreamsEditLock`. Part 3 gives one way to stop and start single streams, also those that are saved but not running.
- **Changes (step 8): also part 2.** It lets a request be checked against free channels before anything is touched, and undone as a whole.
- **Part 4 (announcing) isn't needed.** It can wait for [#47](https://github.com/soundsofthesir/AES67_macos_Driver/issues/47).

[#159](https://github.com/soundsofthesir/AES67_macos_Driver/issues/159) was needed too, and is done: callbacks now run without the streams lock, so the control thread can query the manager from one.

Step 10 has work of its own. `StartPtp` counts on the PTP clock living until the device is destroyed. That has to change before PTP can be turned off or replaced.

Per-app routing ([#142](https://github.com/soundsofthesir/AES67_macos_Driver/issues/142)) can later be another command and another section of `streams.json`. The app overhaul ([#38](https://github.com/soundsofthesir/AES67_macos_Driver/issues/38)) can start once step 4 shows real data.

### Step 0: probe

A small driver and client next to the other spikes in `Tools/`, run once on a real Mac, with the results in `Docs/Spikes`. It needs one Core Audio restart to load it and one to remove it. Steps 1 to 4 need only the size check. The rest must be known before step 6.

1. Text of 1 KB, 64 KB and 1 MB, read and written by a client, arrives whole.
2. A normal user and an administrator can both read and write.
3. Which process ID the driver sees, and whether an error from `SetPropertyData` reaches the client.
4. A change reaches a listener in another process.
5. The driver host's memory after 10,000 reads and 10,000 writes.
6. The driver can create the key file, with group `admin`, and only administrators can read it.
7. A getter that takes 2 seconds: whether it holds up other apps' Core Audio calls or audio.

If writes fail (1, 2 or 4), steps 1 to 4 still stand if reads pass, and steps 6 and 8 use XPC with a daemon. The messages stay the same.

It's worth trying the probe on a CI runner as well. The runners have root, so the driver could perhaps be installed there and tested through Core Audio every night. **[not confirmed]**

## Questions for the owner

These are about behaviour and permissions. The work up to step 4 can start without answers.

1. **Who may add, change and remove streams?**
   - *Any administrator of the Mac, without a password.* Recommended. It makes the app pleasant to use, and guests and standard users can't send the Mac's sound anywhere. The cost: any program an administrator runs could do it too.
   - *An administrator who types the password for each change.* Safest, and the same as today. Steps 7 and 8 are then not needed, and step 9 uses `aes67ctl` and `reload`.
   - *Anyone who uses the Mac.* Simplest for shared studio Macs, but any program could send the sound out without anyone noticing.
2. **Who may see status?** Recommended: anyone who uses the Mac. Stream names and addresses are readable by everyone in `streams.json` already.
3. **May adding a stream interrupt the sound for a moment?** This can happen when a new send stream uses longer packets than the ones before. Recommended: yes, and the app says so before it adds that stream. The other choice is to report a slightly wrong delay to apps until the next restart.
4. **What happens to streams saved in the Manager app today?** They have never reached the driver. Recommended: the app offers once to add them, one by one, and then leaves the old file where it is. It never adds them on its own, because they could start sending.
5. **Should an edit of `streams.json` by hand take effect by itself?** Recommended: no, only after `aes67ctl reload` or a restart. A half-finished edit then never reaches the driver.
6. **Does a change made in the app last after a restart?** Recommended: yes, always. There is then no difference between "running" and "saved" to explain.
7. **May the probe run on your Mac?** It needs two restarts of Core Audio, a few minutes apart, and stops all sound for a moment each time. Recommended: yes, at a time you choose. A borrowed Mac does as well.
