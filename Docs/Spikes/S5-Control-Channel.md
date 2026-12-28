# Spike S5: what Core Audio carries between an app and the driver (#27)

**The probe ran on a GitHub runner with macOS 15.8.3, and in a virtual machine with macOS 27.3.1 and System Integrity Protection (SIP) on. All ten items passed on both.** More tests in the virtual machine showed that a slow property call can stop the sound of its own device, and that the driver must check more than owner and mode of the key's directory. The probe hasn't run on a real Mac or on macOS 26. The owner [allowed a run on a real Mac](../ControlChannel-Plan.md#decisions) on 23 December 2026, at a time they choose. [Results](#results) says what is still open.

CI builds the probe, and tests its scripts with stand-ins for the commands that change the system.

This is step 0 of [the control channel plan](../ControlChannel-Plan.md#step-0-probe). That plan sends status and changes through custom Core Audio properties. The probe tests the ten things that this depends on.

## What it is

`Tools/ControlProbe` has a small driver, a test program and two scripts. The driver has one hidden audio device. Apps don't list it, it can't become the default device, and it refuses to play or record. Its names differ from the AES67 driver's, so both can be installed. The probe uses no network.

## How to run it

You need an administrator account, Xcode's command line tools, CMake and libASPL, as for [building the driver](../../CONTRIBUTING.md#build). Allow about 15 minutes, of which the test takes one to ten.

**The sound stops twice**, for a few seconds each time: at the end of step 2 and in step 4. Item 7 can hold it up once more. Choose a time without a recording, a call or a show, and close audio apps first.

Run these in the folder of the repository.

1. Build. This changes nothing outside the folder.

   ```bash
   cmake -S . -B build-probe -DBUILD_SPIKES=ON
   cmake --build build-probe --target AES67ControlProbe AES67ControlProbeClient
   ```

2. Install. The script lists what it will do and asks first. It restarts Core Audio once.

   ```bash
   sudo Tools/ControlProbe/install.sh
   ```

3. Test. Item 7 makes one Core Audio call take 2 seconds, which can hold up the sound of other apps for that time. It also plays silence to the default output for about 10 seconds. The program asks before it starts, and Return skips item 7. So does `--skip-slow`, without a question.

   ```bash
   sudo build-probe/Tools/AES67ControlProbeClient | tee control-probe-result.txt
   ```

4. Remove. The script asks first, and restarts Core Audio once. Do this even if step 2 or 3 failed.

   ```bash
   sudo Tools/ControlProbe/remove.sh
   ```

5. Paste `control-probe-result.txt` under [Results](#results), or into [#692](https://github.com/soundsofthesir/AES67_macos_Driver/issues/692). It has the date, the macOS version, the processor type and the results. It has no user name, computer name or serial number.

6. Delete the folder `build-probe`.

If the removal says that it isn't complete, run it again. If that doesn't help, restart the Mac and run it once more.

The scripts and the program take `--yes` for a run without a person. They then ask nothing, and item 7 runs.

## On a GitHub runner

The workflow [Control channel probe](../../.github/workflows/control-probe.yml) does steps 1 to 4 on a `macos-15` runner, a virtual machine that GitHub throws away afterwards. It starts only by hand:

```bash
gh workflow run control-probe.yml --ref main
```

The run's summary shows the result. The artifact `control-probe` has these files:

| File | What |
|---|---|
| `control-probe-result.txt` | The result. Missing or empty if Core Audio didn't load the probe |
| `messages.txt` | What the program said meanwhile, and why there is no result |
| `runner.txt` | The macOS version, whether SIP is on, the groups of the account, the sound devices, and the process ID of `coreaudiod` before the install, after it and after the removal |
| `driver-host.log` | The log lines of the driver host and about the probe, and the errors of `coreaudiod` |

The run is green when at least one item passed or failed and the probe is gone again. So a green run can have failed items and items that were not tested. Read the items.

What is different there, as the [first run](#results) showed. Another image can differ, so read `runner.txt`:

- **Sound.** There is no real output. The default output was the "Apple Virtual Sound Device". The "Null Audio Device" was there too, but it is [sometimes missing](https://github.com/actions/runner-images/issues/13668). The program plays to the default output, so item 7 can say "PASS", but that says nothing about a real sound device. Without an output, item 7 can only fail or say "Not tested".
- **Account.** `sudo` comes from the account `runner`, which is an administrator, and asks for no password.
- **Core Audio.** `coreaudiod` was running before the install. It restarted after the install, loaded the probe, and restarted again after the removal.
- **Signing.** The build signs the driver ad hoc on the machine that runs it, the same as in step 1 above.
- **SIP.** It was off. macOS may then allow more than on a user's Mac.
- **macOS.** The answers are for macOS 15. Spikes S1, S2 and S4 ran on macOS 26, and nobody knows yet whether this part of Core Audio differs.

| Item | Does a runner's answer count for a real Mac with the same macOS? |
|---|---|
| 1 | Yes, but the times in milliseconds don't count. Run it again after a fail: a written text has 5 seconds to come back, and the machine is shared |
| 2, 3, 9 | Yes, with the limit [below](#how-each-item-is-judged) for `nobody` |
| 4 | As items 2, 3 and 9, but run it again after a fail: the listener waits only 5 seconds |
| 8 | Yes |
| 5 | Yes for a pass. Run it again after a fail, because the machine is shared. "Not tested" can mean that it was too slow for 10,000 calls in 2 minutes |
| 6 | Yes if SIP is on. If it is off, a fail counts, and a pass needs a real Mac |
| 7 | Only in part. If calls to other devices waited about 2 seconds, the slow read held them up, and that counts. If they didn't wait, that counts too. The sound part never counts, so item 7 still needs a real Mac |
| 10 | As item 6 |

If the probe doesn't load on a runner, that says nothing about a real Mac.

## What is installed

| Path | What |
|---|---|
| `/Library/Audio/Plug-Ins/HAL/AES67ControlProbe.driver` | The driver |
| `/Library/Application Support/AES67ControlProbe` | The service's program and two test key files |
| `/Library/LaunchDaemons/com.aes67driver.controlprobe.service.plist` | The service for item 10. It runs as `nobody`, and only when called |

`remove.sh` deletes all three. One trace stays: macOS keeps settings for each audio device it has seen, in its own files in `/Library/Preferences/Audio`. On a Mac that ran spikes S2 and S4, their entries were still there after the probes had gone. The script leaves Apple's files alone. The entry does nothing.

## How each item is judged

The numbers follow the plan. The test program runs as root, but starts a new process for each check, in the account that the check is about: the administrator who ran `sudo`, `nobody` as the user without rights, or root.

| Item | Passes if |
|---|---|
| 1 | Text of 1 KB, 64 KB and 1 MB is the same after a read, and after a write and a read. The result also gives reading alone |
| 2 | The administrator and `nobody` can both read and write |
| 3 | The driver sees the writer's own process ID, and the driver's error code reaches the writer |
| 4 | A listener in another process is notified, and then reads the new value |
| 5 | The driver host grows by less than 4 MB in 10,000 reads, and again in 10,000 writes, of 4 KB each. A leak of every value would be 40 MB. The reads are of a text that the driver always has, so they count even if writing doesn't work. The result also gives each part alone |
| 6 | The driver writes both key files. Only root reads the one with mode 0600, administrators also read the one with mode 0640, and `nobody` reads neither. That the driver's own account can read them is tested when it writes them |
| 7 | While one read takes 2 seconds, no other process waits more than half a second for a call about another device, those calls give no errors, and silence plays to the default output without a gap, up to the end of the watch. The whole slow read must be inside the 5 seconds in which this is watched, and the result gives the times |
| 8 | In 12 seconds of reads, none gives an old value, and there are at least 10 different ones |
| 9 | Another process that listens and reads all the time never sees the written text. This is done twice: the driver sends a notification for the first text and none for the second. Each time, the other process must have read the driver's own text after the write arrived, and no read may fail or give any other text |
| 10 | The driver gets an answer from the service |

"Not tested" means that the item was skipped, or that something it needs didn't work, for example a check that couldn't switch to its account or gave no answer. An item with several parts still fails if one of them gave a wrong answer. The lines below the item say what happened.

Limits of the test:

- `nobody` stands for a standard user. It isn't logged in, so a real standard account could behave differently. It didn't in the [virtual machine](#23-december-2026-virtual-machine-with-sip-on).
- Item 7 says nothing about sound on the slow device itself, because the probe's device can't play. [Sound during a slow call](#sound-during-a-slow-call) tests that.
- Item 7 tests sound only if there is a default output, and not if that is the AES67 device, or an aggregate or multi-output device that contains it: playing to it would make the real driver join its multicast groups. It turns the inputs of the default output off first, so it needs no microphone permission. If that fails, it doesn't play.
- Items 5 and 7 also depend on what else the Mac is doing. If one fails, run the test again before you believe it.

## Results

### 23 December 2026, GitHub runner

All ten items passed in [this run](https://github.com/soundsofthesir/AES67_macos_Driver/actions/runs/51303083688), from `main` at e1007adf. The machine was a `macos-15` runner, a virtual machine with macOS 15.8.3 (24H241) and an Apple processor (arm64). SIP was **off**.

The last column follows the table [above](#on-a-github-runner). "Yes" means for a real Mac with macOS 15.

| Item | Result | Counts for a real Mac? |
|---|---|---|
| 1 | Pass. 1 KB, 64 KB and 1 MB arrived whole, read and written. Reading 1 MB took 13 ms | Yes, but not the time |
| 2 | Pass. The administrator and `nobody` could both read and write | Yes. `nobody` isn't a real standard account |
| 3 | Pass. The driver saw the client's own process ID on reads and writes, and its error code reached the client | Yes, as item 2 |
| 4 | Pass. The listener got one notification, then read the new value | Yes, as item 2 |
| 5 | Pass. The driver host had 4.2 MB before and after 10,000 reads, and again before and after 10,000 writes. `coreaudiod` went from 6.4 to 6.9 MB over the writes, which the probe doesn't judge because other apps use it too | Yes, for the driver host |
| 6 | Pass. Only root read the key file with mode 0600. Root and the administrator read the one with mode 0640, and `nobody` read neither | **Not yet**, because SIP was off |
| 7 | Pass. During a read of 2 seconds, no call to another device took longer than 0.8 ms. A call to the probe itself waited almost 2 seconds. The silence played without a gap | **Only in part.** The calls to other devices count. The sound doesn't, because the output was a virtual one |
| 8 | Pass. 50 reads in 12 seconds gave 13 different values, and none was old | Yes |
| 9 | Pass. The other client never saw a written value, with or without a notification | Yes, as item 2 |
| 10 | Pass. The driver host got an answer from the service | **Not yet**, because SIP was off |

### 23 December 2026, virtual machine with SIP on

All ten items passed, in two runs. The machine was a new virtual machine on a Mac with an Apple processor, with macOS 27.3.1 (26C91). `csrutil status` said that SIP was **on**. The probe was built from `main` at fbd8df5e and signed ad hoc. The machine had a virtual sound device that led nowhere.

The last column is about a real Mac with macOS 27.3.1.

The output of both runs was kept, and so was that of most tests below. Results marked **(not kept)** were seen during the session, but their output wasn't saved, so nobody can check them again without a new run.

| Item | Result | Counts for a real Mac? |
|---|---|---|
| 1 | Pass. 1 KB, 64 KB and 1 MB arrived whole, read and written. Reading 1 MB took 5 to 6 ms | Yes, but not the time |
| 2 | Pass. The administrator and `nobody` could both read and write. So could a real standard account (not kept) | Yes |
| 3 | Pass. The driver saw the client's own process ID, and its error code reached the client. The same for the standard account (not kept) | Yes |
| 4 | Pass. The listener got one notification, then read the new value | Yes |
| 5 | Pass. The driver host had 12.7 MB before and after 10,000 reads, and before and after 10,000 writes. `coreaudiod` grew by at most 0.1 MB | Yes |
| 6 | Pass, for both layouts. The [next section](#the-key-file) has more cases | Yes, because the driver's process [has the same rights](#the-sandbox-of-the-drivers-process) there |
| 7 | Pass. During a read of 2 seconds, no call to another device took longer than 13.4 ms, and the silence played without a gap | **Only in part.** The calls count. The sound went to a virtual device |
| 8 | Pass. 57 and 59 reads in 12 seconds, and none was old | Yes |
| 9 | Pass. The other client never saw a written value | Yes |
| 10 | Pass. The driver host got an answer from the service | Yes, as item 6 |

#### The sandbox of the driver's process

All answers in this section are **(not kept)**. On macOS 27.3.1 the process that runs a driver had no sandbox. The system call `sandbox_check` said so for the probe in the virtual machine. It said the same for the AES67 driver on a real Mac with the same macOS build and SIP on. `coreaudiod` had a sandbox on both. For the same list of files, services and network calls, the answers were the same on both, except for files that existed on only one of them. Apple's programs for the driver host were identical, byte for byte.

So account and file permissions decide what the driver can do there, and the virtual machine's answers for items 6 and 10 count for a real Mac with this macOS version. They don't count for other versions. Apple's text still says that the host is sandboxed.

#### The key file

These tests used a second test driver, which isn't in the repository. When it loads, it writes a random key into each of several directories, and it accepts a request only with the right key. The standard account was a real one, and the test ran as that account through `sudo -u`, without a login. A repeat with a login over SSH gave the same answers (not kept).

| Layout | Driver | root | Administrator | Standard account and `nobody` |
|---|---|---|---|---|
| Step 6: directory `_coreaudiod:wheel` 0700, file 0600 | Writes and reads it | Reads it, request accepted | Can't read it, request refused | Can't read it, request refused |
| Step 8a: directory `_coreaudiod:admin` 0750, file 0640 | Writes and reads it. The file gets the group `admin` | Reads it, request accepted | Reads it, request accepted. Can't change or delete it | Can't read it, request refused |

After a restart of Core Audio both keys were new, and the new ones worked (not kept).

The driver opened the directory without following a link, compared owner and mode, deleted the old key and created a new file. With that, these cases gave:

| Case | Result |
|---|---|
| Directory missing, or a link | Refused |
| Directory owned by root, with mode 0700 | Refused, because the driver couldn't open it. So this didn't test the driver's own check of the owner |
| Directory with mode 0755 or 0777 | Refused |
| A link or a hard link in place of the key | Replaced by a new file. The file it pointed to didn't change |
| A key file of root with mode 0644 | Replaced, with the right owner and mode |
| A directory in place of the key | Refused |
| Directory with mode 0750 and the group `staff` | **Accepted, and the standard account could read the key** (not kept) |
| Directory with mode 0700 and an access control list (ACL) that lets everyone read | **Accepted, and the standard account could read the key**, although its mode was 0600 |
| The same ACL, but the driver clears the new file's ACL | The standard account couldn't read the key (not kept) |

A driver that opened the existing name without these checks wrote through a link into another file.

So the driver must also check the group, and refuse an ACL. [The plan](../ControlChannel-Plan.md#checks-before-the-driver-writes-the-key) has the full list.

#### Sound during a slow call

The second test driver has a device that plays and records: what one app plays, another records. Its getters and setters take 0, 0.1 or 2 seconds. The signal had its position in every sample, so each gap could be counted and compared with the times of the calls. A second copy of the driver, in a process of its own, was the "other device".

Slow calls alone, 24 seconds for each run:

| Calls | Runs | Gaps |
|---|---|---|
| Fast ones, for comparison | 4 | 0 |
| Getter or setter of 2 s on the playing device | 4 | 0 |
| Getter or setter of 0.1 s on the playing device | 4 | 0 |
| Getter or setter of 2 s on the other device | 4 | 1, of 13 ms |

In two more runs of 21 seconds, a third program opened, started and stopped the playing device again and again. With fast calls there was no gap. With a getter of 2 s on the playing device (run `getA-2s+start`) there was one, of 13 ms, during a call.

So there were two gaps of 13 ms, both during slow calls, and one of them on the slow device itself. They can come from the virtual machine, but these runs are too few to rule out the slow calls.

The same with small programs that had only read the name of the default output, and then quit one after another. Each run had 15 seconds of recording:

| Calls | Runs | Gaps | Sound lost in a run |
|---|---|---|---|
| Fast ones, for comparison | 3 | 0 | none |
| Getter of 2 s on the playing device | 2 | 4 and 4 | 3.8 and 4.0 s |
| Setter of 2 s on the playing device | 2 | 4 and 5 | 3.9 and 3.9 s |
| Getter of 0.1 s on the playing device | 1 | 6 | 0.7 s |
| Setter of 0.1 s on the playing device | 1 | 5 | 0.6 s |
| Getter of 2 s on the other device | 1 | 0 | none |

The sound stopped when a program quit during a slow call, and came back when that call returned. The default output played on. It had one short jump in all these runs.

A program that started during a call of 2 seconds waited for the rest of it, about 1.8 seconds, before it could open any device. Without a slow call that took about 0.05 seconds. This also happened when it wanted the default output, and when the slow call was on the other device (both not kept).

The gaps when a program quit are far longer than 13 ms with calls of 2 s, and none came with fast calls. Real hardware wasn't tested.

### Still open

- Sound on real hardware during a slow call. The rule that getters and setters return at once doesn't depend on it.
- All ten items on macOS 26, and items 6 and 10 on macOS 13 to 15 with SIP on. On macOS 26.0.1, [spike S4](S4-Config-Storage.md) showed that the driver can write to a directory it owns in `/Library/Application Support`.
- Intel Macs.
