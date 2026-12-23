# Contributing

## Build

```bash
brew install cmake

git clone https://github.com/soundsofthesir/AES67_macos_Driver.git
cd AES67_macos_Driver

# libASPL is not in Homebrew: build it universal and install into /usr/local.
# The script checks that the tag is still the commit this driver was tested with.
.github/scripts/clone-libaspl.sh v3.1.2 ../libASPL
cmake -S ../libASPL -B ../libASPL/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
cmake --build ../libASPL/build -j4
sudo cmake --install ../libASPL/build

mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j4
ctest --output-on-failure
```

With the macOS 27 SDK the Manager app needs Xcode, not only the Command Line Tools. That is known from the SDK and hasn't been tried. If you have Xcode, select it with `sudo xcode-select -s /Applications/Xcode.app`. Without it, add `-DBUILD_MANAGER_APP=OFF` to the `cmake ..` line, which still builds the driver, `aes67ctl` and the tests.

Install from the build directory. This copies the driver, `aes67ctl` and the Manager app, gives the driver its config directory, starts the keepalive service (see [Restarts and the background service](Docs/StreamSetup.md#restarts-and-the-background-service)), and restarts Core Audio:

```bash
sudo cmake --install .
```

`Installer/build-installer.sh --build` builds the same install as a .pkg, without the Manager app. [Installer/README.md](Installer/README.md) covers signing and notarization.

Without a Mac you can still build and run the tests that don't need Core Audio, on Linux. `Tests/Linux/run-portable-tests.sh` names the packages it needs at the top.

## Before you open a PR

Write a test for new code, one that fails without your change. Then run what fits the change:

```bash
# On a Mac, in the build directory: all tests, or one by its name
ctest --output-on-failure
ctest --output-on-failure -R PcmCodes

# On Linux, from the top of the repository
Tests/Linux/run-portable-tests.sh

# On either: is every test in the lists, and is there stray whitespace
.github/scripts/check-test-lists.sh
git diff --check main
```

If you changed text in the Manager app, also run `python3 .github/scripts/check-localization.py`. If you changed a shell script, run `shellcheck --severity=warning` on it.

Some tests need Local Network permission for your terminal app. [Testing tools](#testing-tools) has that and the sanitizer options.

## Where a test is registered

A new `Tests/TestName.cpp` runs only if it is in two lists:

- `Tests/CMakeLists.txt`, with `add_executable` and `add_test`.
- `Tests/Linux/run-portable-tests.sh`, with a `run` line, or a `compile` line if it has nothing useful to run there. A test that can't run on Linux goes in the list in `.github/scripts/check-test-lists.sh` instead, with the reason.

The Lint job fails if one is missing. A test that uses multicast groups or fixed ports also needs a row in the table in `Tests/CMakeLists.txt`, its name in `AES67_NETWORK_TESTS` there, and a row for its ports in `kPortRows` in `Tests/TestPorts.h`.

Checks for the Manager app's models go in `ManagerApp/Tests`, which `ctest` runs as `ManagerAppHelpers`. After a change to a view, run `ManagerApp/Tests/pictures.sh <folder>` and look at the pictures: it draws the window in each situation, in light and dark, without opening the app.

## The audio thread

Core Audio calls the code in `Driver/AES67IOHandler.cpp` on its real-time thread. That code, and all it calls, must not:

- allocate or free memory
- take a lock
- block, or make a system call that can block
- send an Objective-C message

It must also finish in a bounded time.

## What CI does with a PR

- **PR from a fork.** Until a change of yours has been merged, CI runs start only after a maintainer approves them.
- **Draft.** Only the Linux jobs run, Lint among them. The macOS jobs start when you mark the PR ready for review. Until then their checks are missing, which is not a failure.
- **Ready for review.** The macOS jobs that can test your change run too. The others are reported as passed.
- **Only text changed.** Lint runs, and the macOS jobs and the Linux tests are reported as passed without running.

## Project layout

```
Driver/          Core Audio device and IO, a user-space AudioServerPlugIn built on libASPL
NetworkEngine/   RTP send/receive, media clock, SAP, stream management
Shared/          Common types
Tools/           aes67ctl, test sender, receiver and probes
Tests/           Test suites
Docs/            Design plan and investigation write-ups
Installer/       Installer package scripts
Examples/        Channel mapper and SDP parser examples
ManagerApp/      SwiftUI app (shows the driver's status, read only); Docs/Translation.md says how to translate it
```

## Testing tools

- CI (`.github/workflows/ci.yml`) builds and runs `ctest` on macOS in Release (universal), with AddressSanitizer + UndefinedBehaviorSanitizer (`-DAES67_SANITIZE=ON`) and with ThreadSanitizer (`-DAES67_SANITIZE_THREAD=ON`). On Linux it runs the tests that need no Apple frameworks with both sanitizers (`Tests/Linux/run-portable-tests.sh`) under both g++ and clang++.
- CI also checks that the driver bundle is universal with a macOS 13 minimum and that its version matches `VERSION.txt`, installs it into a temporary `DESTDIR` to check the layout, builds the unsigned `.pkg` and inspects its payload, and measures coverage of the portable suite. A lint job runs shellcheck, actionlint, whitespace checks and SwiftLint, and a separate job runs `clang-tidy` on changed lines; CodeQL and OpenSSF Scorecard run separately.
- A PR starts only the macOS jobs that can test its changes (`.github/scripts/ci-jobs.sh` has the rules, and a path without a rule runs everything), and a draft PR starts none until it is marked ready for review. When a PR that is ready changes only text, the Linux tests don't run either. CodeQL analyses the C++ code after a merge and weekly.
- CI sets `AES67_TEST_RELAXED_TIMING=1`, which widens the tests' limits on timing accuracy (PTP phase, packet departure times, and how many packets a sender gets out in a set time) for shared runners. Ordering and continuity checks don't change. Receive tests excuse only packets their own sender sent late, or that the driver counted as written after playout.
- `Tests/Fuzz/run-fuzzers.sh` fuzzes the parsers that read network packets and config files (RTP, RTCP, PTP, SAP, SDP, RTSP, NMOS, `streams.json`, `ptp.json`), and what a receive stream and the PTP receiver do with a series of packets, with libFuzzer on Linux. CI replays `Tests/Fuzz/corpus` on every PR that changes more than text, and fuzzes each target for 5 minutes on every core nightly (`.github/workflows/fuzz.yml`). The nightly run keeps the corpus it grows and opens an issue when it finds a crash.
- `ctest` runs the tests, one of which checks the driver bundle's signature. A test that can't make all its checks on this Mac prints `SKIPPED:` with the reason, and `ctest` lists it as skipped. Network tests take a resource lock, so `ctest -j` runs the rest of the suite in parallel. Tests that send audio, SAP or PTP packets stay on your machine and never reach the network. Multicast tests fail if the 224.0.0.0/4 route goes through a VPN interface (check `netstat -rn -f inet | grep 224`), or if the terminal app running them lacks Local Network permission (System Settings > Privacy & Security > Local Network).
- `LoadTest` runs up to 16 send and 16 receive streams of 8 channels (128 channels each way) on this Mac and reports CPU, packet loss, IO underruns and thread wake times. `.github/workflows/load-test.yml` runs it nightly; [Docs/LoadTest.md](Docs/LoadTest.md) says how to run it yourself.
- `AES67TestSender` sends a test tone **onto your network** (default 239.1.1.1:5004).
- `AES67ClockProbeClient` measures the device's clock and checks the audio is continuous. Build it with `-DBUILD_SPIKES=ON`.

## Licence

The project is under the [MIT License](LICENSE), and contributions come in under the same licence.
