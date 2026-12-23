import CoreAudio
import Foundation
import SystemConfiguration

/// The Mac's sound output, as the Sound settings have it. The tests have one
/// without Core Audio.
protocol SoundOutput: AnyObject {
    var current: AudioObjectID? { get }
    var driverDevice: AudioObjectID? { get }
    func uid(of device: AudioObjectID) -> String?
    func name(of device: AudioObjectID) -> String?
    func device(withUID uid: String) -> AudioObjectID?
    func use(_ device: AudioObjectID) -> Bool
    /// Calls `changed` on `queue` when there is another output, or a device
    /// comes or goes
    func listen(on queue: DispatchQueue, _ changed: @escaping () -> Void)
}

/// Where the Mac's sound goes
struct SoundState: Equatable {
    /// AES67 Device is the sound output
    var isHere = false
    /// The app made it that, and the user has chosen no other output since
    var isFromApp = false
    /// The output before that. Nil while it isn't plugged in.
    var earlierName: String?
}

/// Sends the Mac's sound to AES67 Device, by making that the sound output. It
/// is set once, when the stream starts. The user can choose another output at
/// any time, and the app leaves that alone. Used on one queue.
final class MacSound {
    private let output: SoundOutput
    private let settings: AppSettings
    /// macOS chooses another output while Core Audio restarts, and this one
    /// again. The user didn't.
    private let settleTime: TimeInterval
    /// What the app has just set. For a moment macOS can still name the one before.
    private var newest: (device: AudioObjectID, until: Date)?

    init(output: SoundOutput = CoreAudioSoundOutput(), settings: AppSettings, settleTime: TimeInterval = 1) {
        self.output = output
        self.settings = settings
        self.settleTime = settleTime
    }

    func listen(on queue: DispatchQueue, _ changed: @escaping () -> Void) {
        output.listen(on: queue) { [settleTime] in queue.asyncAfter(deadline: .now() + settleTime, execute: changed) }
    }

    /// Forgets the earlier output once the user has chosen another one
    func look() -> SoundState {
        let (driver, current) = (output.driverDevice, self.current)
        let isHere = driver != nil && driver == current
        if driver != nil, current != nil, !isHere, settings.earlierSoundOutput != nil {
            settings.earlierSoundOutput = nil
        }
        let earlier = settings.earlierSoundOutput
        let name = earlier.flatMap(output.device).map { singleLine(output.name(of: $0) ?? "") }
        return SoundState(isHere: isHere, isFromApp: earlier != nil, earlierName: name)
    }

    /// False if macOS didn't take it
    func send() -> Bool {
        guard let device = output.driverDevice else { return false }
        guard device != current else { return true }
        // Before the change, as the app can end at any time
        settings.earlierSoundOutput = current.flatMap(output.uid)
        guard use(device) else {
            settings.earlierSoundOutput = nil
            return false
        }
        return true
    }

    /// Sets the earlier output, if the app had changed it and nobody has since.
    /// It stays saved until macOS has taken it. False if macOS didn't.
    func takeBack() -> Bool {
        guard look().isHere, let device = settings.earlierSoundOutput.flatMap(output.device) else { return true }
        guard use(device) else { return false }
        settings.earlierSoundOutput = nil
        return true
    }

    private var current: AudioObjectID? {
        if let newest, Date() < newest.until { return newest.device }
        return output.current
    }

    private func use(_ device: AudioObjectID) -> Bool {
        guard output.use(device) else { return false }
        newest = (device, Date().addingTimeInterval(settleTime))
        return true
    }
}

final class CoreAudioSoundOutput: SoundOutput {
    private let system = AudioObjectID(kAudioObjectSystemObject)

    var current: AudioObjectID? {
        readObjects(kAudioHardwarePropertyDefaultOutputDevice, of: system)?.first { $0 != kAudioObjectUnknown }
    }
    var driverDevice: AudioObjectID? { findDriverDevice() }
    func uid(of device: AudioObjectID) -> String? { deviceUID(device) }
    func name(of device: AudioObjectID) -> String? { readText(kAudioObjectPropertyName, of: device) }
    func device(withUID uid: String) -> AudioObjectID? {
        readObjects(kAudioHardwarePropertyDevices, of: system)?.first { deviceUID($0) == uid }
    }

    func use(_ device: AudioObjectID) -> Bool {
        var address = globalAddress(kAudioHardwarePropertyDefaultOutputDevice)
        var device = device
        return AudioObjectSetPropertyData(system, &address, 0, nil, UInt32(MemoryLayout<AudioObjectID>.size),
                                          &device) == noErr
    }

    /// For as long as the app runs
    func listen(on queue: DispatchQueue, _ changed: @escaping () -> Void) {
        func add(_ selector: AudioObjectPropertySelector, _ block: @escaping AudioObjectPropertyListenerBlock) {
            var address = globalAddress(selector)
            AudioObjectAddPropertyListenerBlock(system, &address, queue, block)
        }
        func addAll() {
            for selector in [kAudioHardwarePropertyDefaultOutputDevice, kAudioHardwarePropertyDevices] {
                add(selector) { _, _ in changed() }
            }
        }
        addAll()
        // Core Audio forgets the others then
        add(kAudioHardwarePropertyServiceRestarted) { _, _ in
            addAll()
            changed()
        }
    }
}

/// The Mac's sound output for the window. Used on the main thread.
final class SoundSteps: ObservableObject {
    @Published private(set) var state = SoundState()
    /// Until macOS has answered
    @Published private(set) var isTakingBack = false
    /// Whether macOS has refused the earlier output
    @Published private(set) var isRefused = false

    private let sound: MacSound?
    private static let queueName = "com.aes67.manager.sound"
    // Core Audio can take a while: only on this queue
    private let queue = DispatchQueue(label: SoundSteps.queueName, qos: .userInitiated)

    init(_ sound: MacSound?) {
        self.sound = sound
        sound?.listen(on: queue) { [weak self] in self?.look() }
        look()
    }

    func look() {
        guard let sound else { return }
        queue.async { [weak self] in
            let state = sound.look()
            DispatchQueue.main.async {
                guard let self, self.state != state else { return }
                self.state = state
                self.isRefused = false
            }
        }
    }

    /// Makes AES67 Device the Mac's sound output
    func send(refused: @escaping () -> Void) {
        guard let sound else { return }
        queue.async { [weak self] in
            if !sound.send() { DispatchQueue.main.async(execute: refused) }
            self?.look()
        }
    }

    /// Gives the Mac its earlier output again. Only when the user asks for it,
    /// or removes or moves the stream that carried the sound: anything else
    /// could start a loud signal that nobody expects.
    func takeBack() {
        guard let sound, !isTakingBack else { return }
        isTakingBack = true
        isRefused = false
        queue.async { [weak self] in
            let isTaken = sound.takeBack()
            let state = sound.look()
            DispatchQueue.main.async {
                guard let self else { return }
                self.state = state
                self.isRefused = !isTaken
                self.isTakingBack = false
            }
        }
    }
}

// MARK: - What the window says about it

private extension StreamReading {
    /// The Mac's sound plays on outputs 1 and 2
    var carriesMacSound: Bool { entry.direction == .send && (channels?.first ?? 3) <= 2 }
}

extension [StreamReading] {
    var carryMacSound: Bool { contains(where: \.carriesMacSound) }
}

extension StreamChanges {
    /// Whether the Mac is silent because its stream has gone
    var isMacSoundLost: Bool {
        guard sound.state.isHere, sound.state.isFromApp, !isChanging, !sound.isTakingBack,
              let streams = model.data?.streams else { return false }
        return !streams.carryMacSound
    }

    /// The output that the Mac's sound goes back to when `stream` is removed,
    /// or moved to `channels`
    func soundOutput(without stream: StreamReading, movedTo channels: DeviceChannels? = nil) -> String? {
        guard sound.state.isHere, sound.state.isFromApp, stream.carriesMacSound, (channels?.first ?? 3) > 2,
              let others = model.data?.streams.filter({ $0.id != stream.id }), !others.carryMacSound else { return nil }
        return sound.state.earlierName
    }

    func soundWarning(removing stream: StreamReading) -> String? { soundOutput(without: stream).map(Self.returnText) }

    func soundWarning(moving stream: StreamReading) -> String? {
        guard case .free(let channels) = moveState(of: stream) else { return nil }
        return soundOutput(without: stream, movedTo: channels).map(Self.returnText)
    }

    private static func returnText(_ output: String) -> String { localized("The Mac's sound goes back to %@.", output) }
}

/// The Mac's name, as the Sharing settings have it
func computerName() -> String { SCDynamicStoreCopyComputerName(nil, nil) as String? ?? "" }
