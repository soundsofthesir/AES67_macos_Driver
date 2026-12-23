import CoreAudio
import Foundation
import SystemConfiguration

/// The Mac's sound output, as the Sound settings have it. The tests have one
/// without Core Audio.
protocol SoundOutput: AnyObject {
    var current: AudioObjectID? { get }
    var driverDevice: AudioObjectID? { get }
    func uid(of device: AudioObjectID) -> String?
    func device(withUID uid: String) -> AudioObjectID?
    func use(_ device: AudioObjectID) -> Bool
}

/// Sends the Mac's sound to AES67 Device, by making that the sound output. It
/// is set once, when the stream starts. The user can choose another output at
/// any time, and the app leaves that alone. Used on one queue.
final class MacSound {
    private let output: SoundOutput
    private let settings: AppSettings

    init(output: SoundOutput = CoreAudioSoundOutput(), settings: AppSettings) {
        self.output = output
        self.settings = settings
    }

    var isSent: Bool { output.driverDevice.map { $0 == output.current } ?? false }

    /// False if macOS didn't take it
    func send() -> Bool {
        guard !isSent else { return true }
        guard let device = output.driverDevice else { return false }
        let earlier = output.current.flatMap(output.uid)
        guard output.use(device) else { return false }
        settings.earlierSoundOutput = earlier
        return true
    }

    /// After the stream that carried it has gone, as the Mac would be silent.
    /// Only if the app had sent it, and the user hasn't changed it since.
    func takeBack() {
        guard let earlier = settings.earlierSoundOutput else { return }
        settings.earlierSoundOutput = nil
        guard isSent, let device = output.device(withUID: earlier) else { return }
        _ = output.use(device)
    }
}

final class CoreAudioSoundOutput: SoundOutput {
    private let system = AudioObjectID(kAudioObjectSystemObject)

    var current: AudioObjectID? { readObjects(kAudioHardwarePropertyDefaultOutputDevice, of: system)?.first }
    var driverDevice: AudioObjectID? { findDriverDevice() }
    func uid(of device: AudioObjectID) -> String? { deviceUID(device) }
    func device(withUID uid: String) -> AudioObjectID? {
        readObjects(kAudioHardwarePropertyDevices, of: system)?.first { deviceUID($0) == uid }
    }

    func use(_ device: AudioObjectID) -> Bool {
        var address = globalAddress(kAudioHardwarePropertyDefaultOutputDevice)
        var device = device
        return AudioObjectSetPropertyData(system, &address, 0, nil, UInt32(MemoryLayout<AudioObjectID>.size),
                                          &device) == noErr
    }
}

/// The Mac's name, as the Sharing settings have it
func computerName() -> String { SCDynamicStoreCopyComputerName(nil, nil) as String? ?? "" }
