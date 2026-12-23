# Spike S5: what Core Audio carries between an app and the driver (#27)

**Nothing here has run on a real Mac yet.** CI builds the probe, and tests its scripts with stand-ins for the commands that change the system.

This is step 0 of [the control channel plan](../ControlChannel-Plan.md#step-0-probe). That plan sends status and changes through custom Core Audio properties. The probe tests the ten things that this depends on.

## What it is

`Tools/ControlProbe` has a small driver, a test program and two scripts. The driver has one hidden audio device. Apps don't list it, it can't become the default device, and it refuses to play or record. Its names differ from the AES67 driver's, so both can be installed. The probe uses no network.

## How to run it

You need an administrator account, Xcode's command line tools, CMake and libASPL, as for [building the driver](../../README.md). Allow about 15 minutes, of which the test takes one to ten.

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

5. Paste `control-probe-result.txt` under [Results](#results), or into [#27](https://github.com/soundsofthesir/AES67_macos_Driver/issues/27). It has the date, the macOS version, the processor type and the results. It has no user name, computer name or serial number.

6. Delete the folder `build-probe`.

If the removal says that it isn't complete, run it again. If that doesn't help, restart the Mac and run it once more.

The scripts and the program take `--yes` for a run without a person. They then ask nothing, and item 7 runs.

## On a GitHub runner

The workflow [Control channel probe](../../.github/workflows/control-probe.yml) does steps 1 to 4 on a `macos-15` runner, a virtual machine that GitHub throws away afterwards. It starts only by hand, and only once it is on `main`:

```bash
gh workflow run control-probe.yml --ref main
```

The run's summary shows the result. The artifact `control-probe` has these files:

| File | What |
|---|---|
| `control-probe-result.txt` | The result. Missing or empty if Core Audio didn't load the probe |
| `messages.txt` | What the program said meanwhile, and why there is no result |
| `runner.txt` | The macOS version, whether System Integrity Protection (SIP) is on, the groups of the account, the sound devices, and the process ID of `coreaudiod` before the install, after it and after the removal |
| `driver-host.log` | The log lines of the driver host and about the probe, and the errors of `coreaudiod` |

The run is green when at least one item passed or failed and the probe is gone again. So a green run can have failed items and items that were not tested. Read the items.

What is different there, as far as we know before the first run:

- **Sound.** There is no real output. GitHub's images can have a virtual one, the "Null Audio Device", which is [sometimes missing](https://github.com/actions/runner-images/issues/13668). Without an output, item 7 can only fail or say "Not tested". With the virtual one the program plays to it, so item 7 can say "PASS", but that says nothing about a real sound device.
- **Account.** `sudo` comes from the account `runner` and asks for no password. The program stops if that account isn't an administrator.
- **Core Audio.** `sudo killall coreaudiod` [has loaded a new driver on a runner](https://github.com/actions/runner-images/issues/11746). The script fails if `coreaudiod` isn't running, so the workflow lists the sound devices first, which should start it.
- **Signing.** The build signs the driver ad hoc on the machine that runs it, the same as in step 1 above.
- **SIP.** It has been off on [some images](https://github.com/actions/runner-images/issues/8162). With SIP off, macOS may allow more than on a user's Mac.
- **macOS.** The answers are for macOS 15. Spikes S1, S2 and S4 ran on macOS 26, and nobody knows yet whether this part of Core Audio differs.

| Item | Does a runner's answer count for a real Mac with the same macOS? |
|---|---|
| 1 | Yes, but the times in milliseconds don't count. Run it again after a fail: a written text has 5 seconds to come back, and the machine is shared |
| 2, 3, 9 | Yes, with the limit [below](#how-each-item-is-judged) for `nobody` |
| 4 | As items 2, 3 and 9, but run it again after a fail: the listener waits only 5 seconds |
| 8 | Yes |
| 5 | Yes for a pass. Run it again after a fail, because the machine is shared. "Not tested" can mean that it was too slow for 10,000 calls in 2 minutes |
| 6 | Yes if SIP is on. If it is off, a fail counts, and a pass needs a real Mac |
| 7 | Only in part. If calls to other devices waited about 2 seconds, the slow read held them up, and that counts. The sound part never counts, so item 7 still needs a real Mac |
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

- `nobody` stands for a standard user. It isn't logged in, so a real standard account could behave differently.
- Item 7 tests sound only if there is a default output, and not if that is the AES67 device, or an aggregate or multi-output device that contains it: playing to it would make the real driver join its multicast groups. It turns the inputs of the default output off first, so it needs no microphone permission. If that fails, it doesn't play.
- Items 5 and 7 also depend on what else the Mac is doing. If one fails, run the test again before you believe it.

## Results

None yet.
