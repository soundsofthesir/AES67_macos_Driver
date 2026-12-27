# Stability test: 8 hours, two virtual Macs

On 26 December 2026 two virtual Macs sent each other sound through the driver for 8 hours. A program checked every sample.

**The driver passed.** It ran for the whole time without a crash or a restart, and no packet was lost on the way. Each Mac heard one short silence, 1 ms and 8 ms, at the same moment.

**One of the seven checks failed: the memory of the app.** AES67 Manager on one Mac used more and more memory for four and a half hours. The sound wasn't affected.

This was a build from shortly before 0.1.0-alpha.7, not the published package. [Which build ran what](#which-build-ran-what) has the difference.

| Check | Result | Seen |
|---|---|---|
| No crash report of the driver, Core Audio or the app | pass | none |
| The driver and Core Audio weren't restarted | pass | one process of each on both Macs |
| Every stream still ran at the end, and none was started again | pass | |
| Every stream still sounded right in the last minute | pass | |
| PTP locked throughout | pass | 0 of 57,100 answers without a lock |
| Memory, threads and open files level after the first 30 minutes | **fail** | Manager app on B: 39.9 MB in the first tenth, 52.6 MB in the last, 176 MB at most |
| Every wrong or silent sample is listed | pass | 2 faults, below |

## What ran

- Build 25 of version 0.1.0, commit `d6111fad`, from a signed package that wasn't published. SHA-256 `8b3d269b1599845c2928c186fa7d427f06e5a99cc2920149f7ea02b704a175e7`.
- Two virtual machines, A and B, with macOS 27.3.1 on one Apple silicon Mac, connected by a virtual network.
- One stream with 2 channels and one with 16 channels each way, 48 kHz, 1 ms packets. The 16 channels go out as two streams of 8.
- A was the PTP grandmaster and B followed it.
- A comparison stream ran beside them without the driver. It shows when the Mac or the virtual network was late, not the driver.
- AES67 Manager, the app in the tables below, ran on both. Its window was open on B and closed on A.

## Sound

| Stream | Channels | Checked | Samples checked | Exact | Silent | Wrong or moved in time |
|---|---|---|---|---|---|---|
| B to A | 16 | 7.996 h | 22,107,881,472 | 99.9999965% | 1.0 ms | 0 |
| B to A | 2 | 7.996 h | 2,763,485,184 | 99.9999965% | 1.0 ms | 0 |
| A to B | 16 | 7.997 h | 22,109,306,880 | 99.9999722% | 8.0 ms | 0 |
| A to B | 2 | 7.997 h | 2,763,663,360 | 99.9999722% | 8.0 ms | 0 |

![Faults of the sound](StabilityTest/faults.svg)

**Both faults** came at the same moment, after 2 h 41 min 42 s, and hit all streams. At that moment the comparison stream, which doesn't use the driver, had gaps of 9 ms and 8 ms, and the virtual machines woke up 4 and 6 ms late. So the computer that ran both was late. We don't know why.

In the same 10 seconds, the driver on A skipped 8 packets of each stream that it sends, which fits the 8 ms of silence on B. One packet of each stream reached A too late to be played, which fits the 1 ms there.

All six wraps of the 32-bit RTP timestamp passed with exact sound.

![Longest gap between packets in each 10 s](StabilityTest/comparison.svg)

![How early packets reached the driver](StabilityTest/margin.svg)

## Packets

| Mac | Received per stream | Lost | Late | Out of order | Failed to send | Skipped when sending |
|---|---|---|---|---|---|---|
| A | 28,795,541 | 0 | 1 | 0 | 0 | 8 |
| B | 28,796,575 | 0 | 0 | 0 | 0 | 0 |

The comparison stream lost none of its 57,578,958 packets either.

## Memory and load

| Mac | Process | Memory, first tenth | Memory, last tenth | Highest | CPU of one core, average |
|---|---|---|---|---|---|
| A | driver | 7.9 MB | 7.9 MB | 7.9 MB | 15.5% |
| A | Core Audio | 79.0 MB | 79.0 MB | 79.1 MB | 2.6% |
| A | Manager app, window closed | 39.9 MB | 39.9 MB | 39.9 MB | 0.0% |
| B | driver | 8.1 MB | 8.2 MB | 8.2 MB | 15.5% |
| B | Core Audio | 81.9 MB | 81.9 MB | 81.9 MB | 3.1% |
| B | Manager app, window open | 39.9 MB | 52.6 MB | 175.7 MB | 0.8% |

The first tenth begins after 30 minutes.

![Memory](StabilityTest/memory.svg)

**The Manager app on B.** From about 55 minutes to 5 h 32 min after the start, its memory grew by 30 MB an hour, from 40 to 176 MB. In that time it used about a seventh of its usual CPU. Then its usual load came back and most of the memory was free again, in steps, until it stayed at 53 MB. The sound wasn't affected. In the same period the driver and Core Audio used about a fifth more CPU on both Macs, also on A, where the app's window was closed. We don't know why. [What we did about it](#the-apps-memory-after-the-run) is below.

![CPU](StabilityTest/cpu.svg)

![Threads and open files of the driver's process](StabilityTest/threads.svg)

## PTP

B followed A with an offset of -2.8 to 1.2 samples and a path delay of 59 to 95 microseconds. Both virtual Macs count on the same clock, so this says nothing about accuracy. The chart draws only the highest offset of each 10 seconds, so the -2.8 isn't in it.

![PTP on B, which follows A](StabilityTest/ptp.svg)

## Faults on purpose, after the 8 hours

| Step | All sound exact again | Last fault after |
|---|---|---|
| B's network off for 8 s | yes | 21.7 s |
| A stream added on both | yes | no fault |
| That stream moved on B | yes | no fault |
| That stream removed | yes | no fault |
| A program that opens and quits the device 20 times on each | yes | no fault |
| Core Audio restarted on B | yes | 14.9 s |

## Which build ran what

| Build | What ran with it |
|---|---|
| `2bb11615` | the earlier runs of 24 December, one side of the comparison with `jackd`, and the app in the two hours of 27 December |
| `d6111fad` | the 8 hours, and the old app in the tests of the app's memory and CPU time |
| a build of the app with the change of [#686](https://github.com/soundsofthesir/AES67_macos_Driver/pull/686), made before it was merged | the new app in the tests of the app's memory and CPU time |
| `b06a5218`, the commit of 0.1.0-alpha.7 | the other side of the comparison with `jackd`. The published package installs the same files |
| the driver of `2bb11615` with a log added for the test | [programs that go silent](#programs-that-go-silent), without #685 |
| the same driver with #685. Apart from the log, its code is that of 0.1.0-alpha.7 | programs that go silent, with #685: the starts under load, the two hours and the new starts of the driver's time |

The driver's source is the same in `d6111fad` and in 0.1.0-alpha.7. Between them, only the app's memory and the way the package is built changed. The 8 hours were not run again with 0.1.0-alpha.7.

## The app's memory, after the run

These two tests ran on 26 December too, each in a new virtual machine with both apps side by side.

**With the main thread frozen on purpose,** the old app grew by 9.2 KB a second and the new one by 0.7 KB, over about five minutes. The main thread is the part of the app that draws the window. The old app kept every reading of the driver until the main thread went on. The new one keeps only the newest. Both apps were copies with another signature, because macOS doesn't let a test change the original ones.

**Without any input for 100 minutes,** neither app grew. Both windows were drawn all the time, so the state of the 8 hours didn't come back. This test shows nothing about the cause.

**The cause isn't proven.** In the 8 hours the app went on reading the driver, used little CPU and grew by about 8 KB a second. A frozen main thread fits that, but nothing recorded what the main thread did. It doesn't explain why the driver and Core Audio used more CPU in the same period, also on the Mac where the app's window was closed. So something outside the app may have played a part. We don't know what would have stopped the main thread, or why it went on later.

**A small cost in CPU time is likely, but not proven.** On 27 December both apps ran side by side in another new virtual machine, with both windows drawn. We launched them four times and measured each launch twice, for about 3 minutes each. Share of one processor core:

| Launch | Old app | New app | Difference in percentage points |
|---|---|---|---|
| 1 | 2.6% | 3.0% | +0.4 |
| 2 | 3.2% | 2.9% | -0.3 |
| 3 | 2.8% | 3.3% | +0.5 |
| 4 | 2.7% | 3.2% | +0.5 |
| mean | 2.8% | 3.1% | +0.3 |

The old app alone varied by 0.6 points from launch to launch, more than the mean difference. Both apps used more here than the app did in the 8 hours. We don't know why, so only the difference between them counts.

## Programs that go silent

Before [#685](https://github.com/soundsofthesir/AES67_macos_Driver/pull/685), Core Audio could give programs a wrong time for their sound after a moment in which the Mac was too busy. The time was often hours ahead, and the programs stayed silent. These tests ran in virtual machines with macOS 27.3.1, not on a real Mac.

### Starts under load

We paused a virtual machine for 8 to 50 ms again and again, and kept its processor busy for two of every four minutes. Two programs stayed on the device and a third started anew every 4 seconds. A program counts as wrong if its time was more than 0.1 s off.

| Date | Driver | Length | Wrong programs |
|---|---|---|---|
| 25 December | without #685 | 45 min | 581 of 671 (86.6%) |
| 25 December | with #685 | 43 min | 2 of 353 (0.6%) |
| 27 December | without #685 | 12 min | 99 of 133 (74.4%) |

So the fault came back when we took the fix out. The 2 programs with the fix were 0.1 s off for a moment, together with programs on test devices that have none of this driver's code.

### Two hours of sound with the fix

This run of 27 December had the same streams as the 8 hours. Of the samples that were checked, at least 99.985% of each of the 4 streams were exact. In each stream about 1 second was silent, up to 39 ms were wrong and up to 39 ms were moved in time. Another 255 to 268 ms of each stream weren't checked, because Core Audio skipped them for the checking program. All of this belongs to 196 faults, 99 heard on A and 97 on B. The longest silence was 51 ms. The comparison stream had a gap at the same moment each time, so the computer that ran both virtual machines was late. No program went silent for good.

The programs started before the measuring, and we made no pauses on purpose. So this run says nothing about starts under load.

Two of the seven checks failed:

- **Crash reports.** The driver's process ended once in each virtual machine, about 4 minutes before the measuring, when the test script replaced the driver's file while it ran. Both reports are lost, so the reason is an inference: the same step in the next test left a report too, and there macOS had ended the process for an invalid code signature.
- **The app's memory.** On B, where its window was open, it grew from 40 to 73.5 MB and was highest at the end. This build of the app is from before [#686](https://github.com/soundsofthesir/AES67_macos_Driver/pull/686), which limits that growth.

### New starts of the driver's time

The driver counts its time from 0 again after some changes. In a test of 7.5 minutes on 27 December, without pauses, three steps led to that: the sample rate to 44.1 kHz, back to 48 kHz, and the first send stream. Each time Core Audio stopped the sound of the two programs that stayed on the device and started it again, and then they had the right position. Of the 100 programs that started during the test, none was wrong.

### What these tests don't show

- **The sound of a program that starts under load with the fix.** We measured its time, not its sound.
- **The fix under pauses together with the keepalive service.**
- **A real Mac under load, or another version of macOS.**
- **The whole cause.** Test devices that repeat a time as the old driver did stayed right, and we don't know why. On two other test devices, also without this driver's code, most programs got a wrong time: 138 of 158 and 140 of 156 under the pauses of 27 December, and 127 of 133 and 110 of 130 without pauses. Those two start their time at 0 again every 20 seconds while the sound runs on. The driver starts at 0 again too, but in the test above 0 of 100 programs were wrong. The reason may be that Core Audio stops the sound first, but we haven't tested that.

## Breaks with small buffers

On 26 December we also compared the driver with and without [#685](https://github.com/soundsofthesir/AES67_macos_Driver/pull/685), the fix for programs that go silent. `jackd` recorded received sound through each driver in turn, in 12 rounds, in one virtual machine without PTP. In each round, each driver ran twice with a buffer of 64 frames and once each with 128 and 256, for 20 seconds each time. The program that sent the sound ran in the same virtual machine. In half of the runs we strained it on purpose, with three busy programs and pauses of 1 to 12 ms every 3 to 5 seconds.

Seconds with at least one break:

| Load | Buffer | Without #685, `2bb11615` | With #685, `b06a5218` |
|---|---|---|---|
| none added | 64 frames | 15 of 238 (6.3%) | 19 of 235 (8.1%) |
| none added | 128 frames | 1 of 118 (0.8%) | 5 of 114 (4.4%) |
| none added | 256 frames | 3 of 116 (2.6%) | 5 of 115 (4.3%) |
| strained | 64 frames | 60 of 236 (25.4%) | 60 of 238 (25.2%) |
| strained | 128 frames | 29 of 116 (25.0%) | 24 of 117 (20.5%) |
| strained | 256 frames | 16 of 115 (13.9%) | 16 of 117 (13.7%) |
| all | all | 124 of 939 (13.2%) | 129 of 936 (13.8%) |

So there were about as many with the fix as without it. A small difference can still be there: with 95% certainty, the fix adds at most 5.2 percentage points at 64 frames, 4.2 at 128 and 3.5 at 256.

At 215 of the 253 seconds with a break, the virtual machine had woken an audio thread late. How small buffers do on a real Mac isn't known.

## Earlier runs

Two runs on 24 December, with build `2bb11615`, ended early.

- **The first** measured for just under 2 hours. Another job overloaded the Mac that ran the test, a program that protects it from overload paused one virtual machine, and macOS then ended that machine.
- **The second** measured for 2.9 of 8 hours. A program that played on B went silent after 2 h 44 min and stayed silent, so we ended the run to look for the cause. The build of the 8 hours has #685, the fix for programs that go silent. During this run we added the check that every stream still sounds right in the last minute.

Two more starts never got as far as measuring, because a test program heard nothing.

Before the 8-hour run, we ended some background programs on the Mac that ran the test.

## What this test doesn't show

- **Real networks and devices.** Both Macs were virtual, on one computer. No switch, cable, Dante device or other AES67 device took part.
- **Clock accuracy.** Both virtual Macs count on the same clock, so the PTP figures say nothing about it.
- **Sound at the output.** A program read the samples from the driver. No sound card or loudspeaker was involved.
- **Other settings.** Only 48 kHz, 1 ms packets and at most 16 channels per stream ran. Intel Macs and older versions of macOS didn't.
- **More than 8 hours.** A slower change can still be there.
- **That programs can never go silent.** This run had no such fault, but only four programs used the device, and they ran without a break. The tests of [programs that go silent](#programs-that-go-silent) had many starts under load. With the fix, 2 of 353 programs got a wrong time, and only for a moment. Those tests have limits of their own, and we don't fully understand the cause.

## Figures

The charts and tables use one line every 10 seconds. The CSV files have one line a minute for each stream or Mac, except `faults.csv`, which has one line for each fault. `seconds` counts from the start of the 8 hours. Counters go on between the lines, so nothing is missing from them. The highest and lowest values of the lines left out are only in the charts and tables. `coreaudiod` is the process of Core Audio.

- [sound.csv](StabilityTest/sound.csv): the checked samples
- [faults.csv](StabilityTest/faults.csv): each fault of the sound
- [compare.csv](StabilityTest/compare.csv): the comparison stream
- [wire.csv](StabilityTest/wire.csv): the driver's packets at the network card
- [streams.csv](StabilityTest/streams.csv): the driver's own counters
- [system.csv](StabilityTest/system.csv): PTP, memory, CPU, threads and open files
