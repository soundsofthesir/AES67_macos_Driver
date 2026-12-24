import CoreAudio
import Foundation

/// Whether a device is the driver's, by its UID, as streams.json can rename
/// the device: see Shared/DeviceIdentity.h
func isDriverDeviceUID(_ uid: String) -> Bool {
    let driverUID = "com.aes67.driver.device"
    // As UTF-8: hasPrefix fails if the name starts with a combining mark
    return uid == driverUID || uid.utf8.starts(with: (driverUID + ".").utf8)
}

func globalAddress(_ selector: AudioObjectPropertySelector) -> AudioObjectPropertyAddress {
    AudioObjectPropertyAddress(mSelector: selector, mScope: kAudioObjectPropertyScopeGlobal,
                               mElement: kAudioObjectPropertyElementMain)
}

private let systemObject = AudioObjectID(kAudioObjectSystemObject)

/// Finds the driver's device, with or without a name of its own
func findDriverDevice() -> AudioObjectID? {
    readObjects(kAudioHardwarePropertyDevices, of: systemObject)?.first {
        deviceUID($0).map(isDriverDeviceUID) ?? false
    }
}

func deviceUID(_ device: AudioObjectID) -> String? { readText(kAudioDevicePropertyDeviceUID, of: device) }

/// Reads a list of Core Audio's objects
func readObjects(_ selector: AudioObjectPropertySelector, of object: AudioObjectID,
                 scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal) -> [AudioObjectID]? {
    var address = globalAddress(selector)
    address.mScope = scope
    var size: UInt32 = 0
    guard AudioObjectGetPropertyDataSize(object, &address, 0, nil, &size) == noErr else { return nil }
    guard size > 0 else { return [] }
    var objects = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.size)
    guard AudioObjectGetPropertyData(object, &address, 0, nil, &size, &objects) == noErr else { return nil }
    // Fewer than before, if one has gone in between
    return Array(objects.prefix(Int(size) / MemoryLayout<AudioObjectID>.size))
}

/// Reads a property of 32 bits
func readNumber(_ selector: AudioObjectPropertySelector, of object: AudioObjectID) -> Int32? {
    var address = globalAddress(selector)
    var value: Int32 = 0
    var size = UInt32(MemoryLayout<Int32>.size)
    guard AudioObjectGetPropertyData(object, &address, 0, nil, &size, &value) == noErr else { return nil }
    return value
}

/// Reads one of the driver's own properties
func driverText(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer {
    var address = globalAddress(property.rawValue)
    guard AudioObjectHasProperty(device, &address) else { return .missing }
    guard let text = readText(property.rawValue, of: device), !text.isEmpty else { return .failed }
    return .text(text)
}

func readText(_ selector: AudioObjectPropertySelector, of object: AudioObjectID) -> String? {
    var address = globalAddress(selector)
    var value: Unmanaged<CFString>?
    var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
    guard AudioObjectGetPropertyData(object, &address, 0, nil, &size, &value) == noErr else { return nil }
    return value?.takeRetainedValue() as String?
}

/// Core Audio calls this on a thread of its own
private let listener: AudioObjectPropertyListenerProc = { _, count, addresses, context in
    guard let context else { return noErr }
    let target = Unmanaged<ListenerTarget>.fromOpaque(context).takeUnretainedValue()
    for address in UnsafeBufferPointer(start: addresses, count: Int(count)) {
        switch address.mSelector {
        case kAudioHardwarePropertyServiceRestarted: target.handler(.coreAudioRestarted)
        case kAudioHardwarePropertyDevices: target.handler(.devicesChanged)
        case DriverProperty.streams.rawValue: target.handler(.streamListChanged)
        default: break
        }
    }
    return noErr
}

private final class ListenerTarget {
    let handler: (DriverEvent) -> Void
    init(handler: @escaping (DriverEvent) -> Void) { self.handler = handler }
}

/// Reads the driver through Core Audio
final class CoreAudioDriverSource: DriverSource {
    /// Never freed: Core Audio can still be calling the listener after its
    /// removal. There is one for each source, and the app has one source.
    private var target: UnsafeMutableRawPointer?
    private var listDevice: AudioObjectID?

    deinit {
        for selector in [kAudioHardwarePropertyServiceRestarted, kAudioHardwarePropertyDevices] {
            stopListening(to: selector, of: systemObject)
        }
        if let listDevice { stopListening(to: DriverProperty.streams.rawValue, of: listDevice) }
    }

    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void) {
        target = Unmanaged.passRetained(ListenerTarget(handler: handler)).toOpaque()
    }

    func listenToCoreAudio() {
        listen(to: kAudioHardwarePropertyServiceRestarted, of: systemObject)
        listen(to: kAudioHardwarePropertyDevices, of: systemObject)
    }

    func listenToStreamList(of device: AudioObjectID) {
        if let listDevice, listDevice != device {
            stopListening(to: DriverProperty.streams.rawValue, of: listDevice)
        }
        listDevice = device
        listen(to: DriverProperty.streams.rawValue, of: device)
    }

    func findDevice() -> AudioObjectID? { findDriverDevice() }

    func isInstalled() -> Bool {
        FileManager.default.fileExists(atPath: "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver")
    }

    func canReadKey() -> Bool { canReadDriverKey() }

    func readSettings() -> DriverSettings? { readDriverSettings() }

    func read(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer { driverText(property, of: device) }

    func users(of device: AudioObjectID) -> [DeviceUser]? { deviceUsers(of: device, from: CoreAudioProcesses()) }

    /// Removes the listener first, so that it is never there twice
    private func listen(to selector: AudioObjectPropertySelector, of object: AudioObjectID) {
        stopListening(to: selector, of: object)
        var address = globalAddress(selector)
        let status = AudioObjectAddPropertyListener(object, &address, listener, target)
        if status != noErr { NSLog("AES67 Manager: no notices of property %u: error %d", selector, status) }
    }

    private func stopListening(to selector: AudioObjectPropertySelector, of object: AudioObjectID) {
        var address = globalAddress(selector)
        AudioObjectRemovePropertyListener(object, &address, listener, target)
    }
}
