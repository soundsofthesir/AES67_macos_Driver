# Setting up many Macs

This page is for administrators who install the driver with a device management system (MDM) or a script.

> **Not tried yet.** Nobody has reported an install with an MDM. This page follows from the scripts, the code and Apple's documentation. Try it on one Mac first, and [tell us](https://github.com/soundsofthesir/AES67_macos_Driver/issues) how it went.

## Steps

1. If your MDM can manage background items, send the [profile for the background service](#the-background-service).
2. Put `streams.json` and `ptp.json` in `/Library/Application Support/AES67Driver`. See [Settings files](#settings-files) for the permissions, and [What must differ](#what-must-differ-on-each-mac).
3. Install the package. It asks nothing and needs no user to be logged in. In a script run by root:

   ```bash
   installer -pkg AES67Driver-VERSION.pkg -target /
   ```

   If your MDM has an "install as managed" option, turn it off. It counts only apps in `/Applications`, which would be the Manager app and not the driver.
4. [Check the Mac](#checking-a-mac).
5. Ask each user to allow the microphone for the recording app. Without it the app records silence. A privacy profile can't allow it, only deny it.
6. If people use AES67 Manager, tell them to click Allow when macOS asks about devices on the local network. On macOS 15 and later it asks each user the first time that the app searches for streams. Only administrators of the Mac can add, move or remove streams in the app. Standard users can only look.

The package keeps settings files that are there, and restarts Core Audio at its end. With the files in place first, that one restart is enough. It stops all sound on the Mac for a moment, so choose a quiet time. An update works the same way, but read [Updating](../README.md#updating) first: the sound can be louder afterwards.

## Commands that run as root

An MDM runs scripts as root, so they should start the copy of `aes67ctl` in the driver's bundle, `/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl`: only root can change it, but on an Intel Mac with Homebrew a user can own `/usr/local/bin` and put another program there. The releases up to 0.1.0-alpha.6 don't have this copy.

## Settings files

[StreamConfig.md](StreamConfig.md) describes both files.

| Path | Owner and mode | Why |
|---|---|---|
| `/Library/Application Support/AES67Driver` | `_coreaudiod:wheel`, 755, a real folder | The driver saves by replacing the file in this folder. The package sets the owner and mode |
| `streams.json`, `ptp.json` in it | 644, regular files. Root can own them | The driver reads them as `_coreaudiod`, and the background service reads `streams.json` as `nobody`. `aes67ctl` refuses to change a link |

Add your files to the folder, and don't replace the folder. The driver can keep a file of its own there, `ptp-time`, and the `control` folder with the driver's key belongs there too.

The package makes `control` new each time, with owner `_coreaudiod`, group `admin` and mode 750. Any program that an administrator of the Mac runs can read the key in it, and can then add, remove and move streams without a password. Guests and standard users can't. Don't change the folder: with another owner, group or mode, or with an access control list, the driver takes no changes while it runs.

To change the files on a Mac that has the driver, put the new ones in place and then run this at once, as root:

```bash
chown _coreaudiod:wheel "/Library/Application Support/AES67Driver"
chmod 755 "/Library/Application Support/AES67Driver"
/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl restart
```

A package that holds the files can give the folder back to root, and the driver then can't save. If only the streams in `streams.json` changed, `aes67ctl reload` instead of `restart` doesn't interrupt the Mac's sound. The driver reads the files only at one of these commands. If it saves before that, it replaces your `streams.json`.

## What must differ on each Mac

One set of files can serve all Macs that only receive. Leave `networkInterface` in `streams.json` and `interface` in `ptp.json` empty, and each Mac uses the interface that its routing table gives. If the Macs use a VPN, name the interface instead, because the VPN can take over that route.

These must differ:

- **Send streams.** Two Macs with the same send stream send to one address, and receivers get both. Give each Mac its own `connectionAddress` and `sessionName`, and a `sessionID` of its own.
- **Unicast receive streams.** Their `connectionAddress` is the Mac's own address.
- **PTP grandmaster.** Turn `grandmaster` on for one Mac at most, and only if no other device can do it.

Or let `aes67ctl` write the stream on each Mac. It names the stream after the Mac and gives it a new ID. Run as root, with an address for each Mac:

```bash
ctl="/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl"
"$ctl" setup --interface en0 --send 239.69.1.2 --no-restart && "$ctl" restart
```

`setup` also turns PTP on for that interface, on domain 0 unless you add `--ptp-domain`. With `--no-ptp` it leaves `ptp.json` as it is. With `--no-restart` it doesn't change the Mac's sound output. The user chooses "AES67 Device" in System Settings > Sound.

## The background service

`com.aes67driver.keepalive` keeps send streams running while no app plays. A user can turn it off in System Settings > General > Login Items & Extensions, and send streams can then lose packets. A profile with the payload `com.apple.servicemanagement` is Apple's way to manage such services. Nobody has tried it with this one. Its rule:

```xml
<key>Rules</key>
<array>
    <dict>
        <key>RuleType</key>
        <string>Label</string>
        <key>RuleValue</key>
        <string>com.aes67driver.keepalive</string>
        <key>TeamIdentifier</key>
        <string>KBUT93GX9U</string>
    </dict>
</array>
```

Don't change `/Library/LaunchDaemons/com.aes67driver.keepalive.plist`. Each install writes it again.

## Checking a Mac

```bash
/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl doctor
plutil -extract CFBundleVersion raw /Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Info.plist
```

`doctor` names faults, and also warns if the folder has the wrong owner, if the background service isn't running while a send stream is on, if PTP is on and [unlocked](StreamConfig.md#locked-and-unlocked), if Core Audio still runs another version, or if `aes67ctl` and the driver have different builds. The second command prints the build number. The package version has it too, as in 0.1.0.25, and each release has a higher one. Only the releases up to 0.1.0-alpha.6, which is build 24, all have the package version 0.1.0.

`/var/log/aes67driver_install.log` has the last install. Look for `ERROR` and `WARNING`.

## Exit codes

An MDM shows any code but 0 as a failed script.

| Command | 0 | 1 | 2 |
|---|---|---|---|
| `aes67ctl doctor` | No fault. There can be lines that start with `warn` | A line starts with `FAIL` | Wrong option |
| `aes67ctl setup --no-restart` | The settings are saved | Nothing was set up, for example because the interface has no link or no address. If only `streams.json` couldn't be saved, it says that `ptp.json` was | Wrong option |
| `aes67ctl setup` | Set up, and `status` found no fault | As above, or everything is set up but Core Audio didn't restart or [`status` found a fault](StreamSetup.md#exit-codes-for-scripts) | Wrong option |
| `aes67ctl reload` | The driver has read `streams.json` again, and all streams that are turned on in it are loaded | The driver can't reload or can't use the file, a stream isn't loaded or an entry can't be read, which the message says, or not run as root | Wrong option |
| `aes67ctl restart` | The device is back | The device didn't come back within 15 seconds, or not run as root | Wrong option |
| `aes67driver-uninstall --yes` | Removed, or nothing was installed | Something couldn't be removed, or not run as root | Wrong option, and nothing was changed |

The package itself fails on macOS before 13, with less than 50 MB free, or if it can't set the owner of the settings folder, the `control` folder in it, the driver or the service's file. If only the service doesn't start or Core Audio doesn't come back, the install succeeds and the log has a `WARNING`.

## Removing the driver

As root:

```bash
/usr/local/bin/aes67driver-uninstall --yes
```

It asks nothing, removes the driver, its commands and the background service, and restarts Core Audio. The settings stay, and so does the Manager app, which you can delete from `/Applications`. To remove the settings too, add `--remove-settings`. That deletes the whole settings folder with everything in it. If a user runs it with `sudo`, it also deletes that user's Manager app settings.

The releases up to 0.1.0-alpha.6 don't have these options. Their uninstaller asks, and without anyone to answer it exits with 1 and removes nothing.
