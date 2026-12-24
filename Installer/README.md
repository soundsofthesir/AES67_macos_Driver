# Installer

Builds `output/AES67Driver-<version>-build.<number>-universal.pkg`. The package installs:

- `/Library/Audio/Plug-Ins/HAL/AES67Driver.driver`, with a copy of `aes67ctl` in `Contents/Helpers`, which AES67 Manager runs as root
- `/Applications/AES67Manager.app`
- `/usr/local/bin/aes67ctl`
- `/usr/local/bin/aes67driver-uninstall`, a copy of `uninstall.sh`
- `/usr/local/bin/aes67driver-report`, a copy of `Tools/hardware-report.sh`
- the `com.aes67driver.keepalive` LaunchDaemon, written and started by `scripts/configure-driver`

The packages up to 0.1.0-alpha.6 don't have the Manager app. A new package replaces an `AES67Manager.app` in `/Applications`, and going back to an older release leaves the newer app there.

## Build

```bash
Installer/build-installer.sh --build
```

`--build` rebuilds the driver, `aes67ctl` and the Manager app first. Without it the script packages whatever is in `build/` and `ManagerApp/`. The version comes from `VERSION.txt`: `0.1.0-build.25` gives the package version `0.1.0.25`. macOS counts that as newer than `0.1.0`, the package version of all releases up to 0.1.0-alpha.6. `cmake --build <dir> --target installer` packages the driver and `aes67ctl` from any build directory, and the app from `ManagerApp/`. It needs the app, so it doesn't work with `-DBUILD_MANAGER_APP=OFF`. The script stops if one of them, or the copy of `aes67ctl` in the driver, is not built for both arm64 and x86_64, or if its minimum macOS is not 13.0. It also stops if the two copies of `aes67ctl` have different versions, or if the app has another version than `VERSION.txt`.

The license the installer shows is the repository's `LICENSE` followed by `third-party-licenses.txt`, which holds the notices of libASPL. Update that file, and the commit in `.github/scripts/clone-libaspl.sh`, when `ASPL_VERSION` changes in the workflows.

## Signing and notarization

The script signs whatever it can with the certificates in the keychain:

| Certificate | Signs |
|---|---|
| Developer ID Application | the copy of `aes67ctl` in the driver, then the driver, the `aes67ctl` in `/usr/local/bin` and the Manager app, with the hardened runtime |
| Developer ID Installer | the `.pkg` |

It notarizes and staples the package when `NOTARY_PROFILE` names a stored notarytool profile. Store one once:

```bash
xcrun notarytool store-credentials aes67-notary \
  --apple-id <apple id> --team-id KBUT93GX9U --password <app-specific password>
```

A release build:

```bash
REQUIRE_SIGNING=1 NOTARY_PROFILE=aes67-notary Installer/build-installer.sh --build
```

`REQUIRE_SIGNING=1` stops the build if either certificate or the profile is missing. Set `DEVELOPER_ID_APP` or `DEVELOPER_ID_INSTALLER` to choose a certificate when the keychain has more than one.

## Releasing from CI

Raise the build number in `VERSION.txt`, then push the tag and let the workflow make the draft release. Don't create the release on GitHub first. The workflow stops at the start if the tag already has a release, also a draft, or if another `v*` tag has the same `VERSION.txt`.

Pushing a tag that matches `VERSION.txt` runs `.github/workflows/release.yml`. For `VERSION.txt` containing `0.1.0-build.19`, either `v0.1.0` or a prerelease such as `v0.1.0-alpha.2` is accepted. The workflow builds the universal driver, signs and notarizes it with the same script as above, verifies the signature with `pkgutil` and `spctl`, and attaches the `.pkg` and its SHA-256 to a draft GitHub Release, marked as a prerelease when the tag has a suffix. The driver and `aes67ctl` name the tag in their version, because the workflow builds them from the tagged commit. A build of a commit with no release tag, or with local changes, names only the commit. Publish the draft from the Releases page once its notes are written.

It needs these repository secrets:

| Secret | Value |
|---|---|
| `DEVELOPER_ID_APP_P12` | base64 of the Developer ID Application `.p12` |
| `DEVELOPER_ID_APP_PASSWORD` | password for that `.p12` |
| `DEVELOPER_ID_INSTALLER_P12` | base64 of the Developer ID Installer `.p12` |
| `DEVELOPER_ID_INSTALLER_PASSWORD` | password for that `.p12` |
| `KEYCHAIN_PASSWORD` | any password; used for the temporary keychain |
| `NOTARY_APPLE_ID` | Apple ID for notarization |
| `NOTARY_TEAM_ID` | team ID |
| `NOTARY_PASSWORD` | app-specific password for notarization |

Export a certificate for the first two secrets with:

```bash
base64 -i DeveloperIDApplication.p12 | pbcopy
```

Add a `release` environment in the repository settings with required reviewers if the signing secrets should not be usable without approval, and set the workflow's `environment:` to it.

## Install

```bash
sudo installer -pkg Installer/output/AES67Driver-<version>-build.<number>-universal.pkg -target /
```

The package is built to replace the installed driver and `aes67ctl`, also when they are newer. To go back to an earlier release, install its package. Nobody has tried going back on a Mac yet.

The packages of 0.1.0-alpha.5 and earlier are built to keep a newer driver. Before you install one of those:

1. Copy `/Library/Application Support/AES67Driver`, so you have your settings when you update again. If you use the Manager app, copy its own file too, `~/Library/Application Support/AES67Driver/config.json`. The older app drops each stream's direction, TTL and packet time when it saves.
2. Run `sudo aes67driver-uninstall`. The packages install that command since 0.1.0-alpha.6. If you have only used earlier ones, run `sudo Installer/uninstall.sh` from this repository. It asks before it removes the configuration.

These versions leave PTP off, with only a line in the log, if `ptp.json` has `expectedGrandmasters`, or `servo` before alpha.5, and their `aes67ctl setup` drops the newer settings from that file. They ignore `latencyMs`, `clockSource`, `deviceName` and `rtcp` in `streams.json` and delete them at the first save, and without `deviceName` you have to choose the device again in your apps.

They also ignore these settings, without a line in the log:

- `grandmaster` in `ptp.json`. If this Mac was the grandmaster, turn one on elsewhere, or the other devices have no PTP clock.
- `peerDelay` in `ptp.json`. The driver measures the delay end to end instead, which may get no answer on a network that uses peer-to-peer delay.
- `sourceAddress` in `streams.json`. A receive stream plays every sender on its group again.
- `trimDb` in `streams.json`. The stream plays or sends without the correction, so it can be louder than before, and the first save deletes the setting.

Streams at other rates than 48 kHz stay in the file but don't run.

Core Audio restarts at the end. The install log is `/var/log/aes67driver_install.log`. A log that can't be written doesn't stop the install. A failed check, or a file whose owner or permissions can't be set, does.

## Uninstall

```bash
sudo aes67driver-uninstall
```

It asks before it removes anything. `--yes` asks nothing and keeps the settings and the Manager app. `--yes --remove-settings` also removes the settings.

It is in `/usr/local/bin` and not in the config directory, because the driver's user can write there and this script runs as root.

## Scripts

| Script | Does |
|---|---|
| `scripts/preinstall` | Checks for macOS 13 or later and 50 MB free |
| `scripts/postinstall` | Runs `configure-driver` |
| `scripts/configure-driver` | Gives the driver its config directory and, in it, the `control` directory for the key to change its streams, which administrators can read, starts the keepalive service, restarts Core Audio. `cmake --install` runs it too. |
| `uninstall.sh` | Removes the driver, `aes67ctl`, `aes67driver-report`, the keepalive service, the documentation `cmake --install` copies, the driver's key, the logs, the package receipt and itself. Asks before removing the config, the Manager app and the settings and config backups the app keeps for the user who runs `sudo`. If something can't be removed it warns, carries on, and keeps itself so it can be run again. |
