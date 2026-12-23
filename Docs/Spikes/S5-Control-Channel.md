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

3. Test. Item 7 makes one Core Audio call take 2 seconds, which can hold up the sound of other apps for that time. It also plays silence to the default output for about 10 seconds. The program asks before it starts, and Return skips item 7. So does `--skip-slow`.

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
