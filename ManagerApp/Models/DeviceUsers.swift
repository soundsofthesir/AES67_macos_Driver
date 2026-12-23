import CoreAudio

/// A process that plays or records through the driver's device
struct DeviceUser: Equatable {
    /// Core Audio's object for it. macOS can use a process ID again.
    let object: AudioObjectID
    let processID: Int32
    let isRecording: Bool
    let isPlaying: Bool
}

/// What Core Audio says about the processes that use audio. A process can end
/// between two calls, and the calls about it then fail.
protocol AudioProcessSource {
    /// Nil if this macOS has no such list
    func processes() -> [AudioObjectID]?
    func processID(of process: AudioObjectID) -> Int32?
    /// The devices it uses, also through an aggregate device. Core Audio has a
    /// device that can do both in both lists, also if the process only plays.
    func devices(of process: AudioObjectID, _ direction: StreamDirection) -> [AudioObjectID]
    /// Whether the device can be recorded from or played to
    func canUse(_ device: AudioObjectID, _ direction: StreamDirection) -> Bool
    func isRunning(_ process: AudioObjectID, _ direction: StreamDirection) -> Bool
}

/// The processes that have audio running on the device now. The driver can't
/// tell: Core Audio reports only the first start and the last stop to it.
func deviceUsers(of device: AudioObjectID, from source: AudioProcessSource) -> [DeviceUser]? {
    source.processes()?.compactMap { process in
        let input = source.devices(of: process, .receive), output = source.devices(of: process, .send)
        var isRecording = input.contains(device) && source.isRunning(process, .receive)
        var isPlaying = output.contains(device) && source.isRunning(process, .send)
        if isRecording && isPlaying {
            // Whether it does both on this device isn't said. With a microphone
            // of another device it may only play here.
            let others = Set(input + output).subtracting([device])
            let recordsElsewhere = others.contains { source.canUse($0, .receive) }
            let playsElsewhere = others.contains { source.canUse($0, .send) }
            if recordsElsewhere != playsElsewhere { (isRecording, isPlaying) = (!recordsElsewhere, !playsElsewhere) }
        }
        guard isRecording || isPlaying, let processID = source.processID(of: process) else { return nil }
        return DeviceUser(object: process, processID: processID, isRecording: isRecording, isPlaying: isPlaying)
    }
}

/// Core Audio's own list. The macOS 13.3 SDK doesn't have it, the 14.5 SDK does.
struct CoreAudioProcesses: AudioProcessSource {
    private static let system = AudioObjectID(kAudioObjectSystemObject)

    func processes() -> [AudioObjectID]? {
        var address = globalAddress(kAudioHardwarePropertyProcessObjectList)
        guard AudioObjectHasProperty(Self.system, &address) else { return nil }
        return readObjects(kAudioHardwarePropertyProcessObjectList, of: Self.system)
    }

    func processID(of process: AudioObjectID) -> Int32? { readNumber(kAudioProcessPropertyPID, of: process) }

    func devices(of process: AudioObjectID, _ direction: StreamDirection) -> [AudioObjectID] {
        readObjects(kAudioProcessPropertyDevices, of: process, scope: scope(direction)) ?? []
    }

    func canUse(_ device: AudioObjectID, _ direction: StreamDirection) -> Bool {
        readObjects(kAudioDevicePropertyStreams, of: device, scope: scope(direction))?.isEmpty == false
    }

    func isRunning(_ process: AudioObjectID, _ direction: StreamDirection) -> Bool {
        let selector = direction == .receive
            ? kAudioProcessPropertyIsRunningInput : kAudioProcessPropertyIsRunningOutput
        return readNumber(selector, of: process).map { $0 != 0 } ?? false
    }

    private func scope(_ direction: StreamDirection) -> AudioObjectPropertyScope {
        direction == .receive ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput
    }
}
