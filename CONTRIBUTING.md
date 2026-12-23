# Contributing

## Build

Follow [Building](README.md#building) in the README. It also says what to do on a Mac without Xcode.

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

Some tests need Local Network permission for your terminal app. [Testing tools](README.md#testing-tools) has that and the sanitizer options.

## Where a test is registered

A new `Tests/TestName.cpp` runs only if it is in two lists:

- `Tests/CMakeLists.txt`, with `add_executable` and `add_test`.
- `Tests/Linux/run-portable-tests.sh`, with a `run` line, or a `compile` line if it has nothing useful to run there. A test that can't run on Linux goes in the list in `.github/scripts/check-test-lists.sh` instead, with the reason.

The Lint job fails if one is missing. A test that uses multicast groups or fixed ports also needs a row in the table in `Tests/CMakeLists.txt`, its name in `AES67_NETWORK_TESTS` there, and a row for its ports in `kPortRows` in `Tests/TestPorts.h`.

Checks for the Manager app's models go in `ManagerApp/Tests/main.swift`, which `ctest` runs as `ManagerAppHelpers`.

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

## Licence

The project is under the [MIT License](LICENSE), and contributions come in under the same licence.
