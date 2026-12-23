import AppKit
import CoreAudio

/// What the Driver menu does to the device
final class DeviceControl: ObservableObject {
    static let sampleRates: [Double] = [44100, 48000, 88200, 96000, 176_400, 192_000]

    @Published private(set) var isRestarting = false

    static var isDriverInstalled: Bool {
        FileManager.default.fileExists(atPath: "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver")
    }

    func restartCoreAudio() {
        guard !isRestarting else { return }
        isRestarting = true
        DispatchQueue.global(qos: .userInitiated).async {
            let outcome = restartCoreAudioDaemon()
            // launchd needs a moment to start coreaudiod again
            DispatchQueue.main.asyncAfter(deadline: .now() + (outcome == .restarted ? 1 : 0)) {
                self.isRestarting = false
                if case .failed(let message) = outcome {
                    showAlert(localized("Core Audio Not Restarted"), message)
                }
            }
        }
    }

    /// The driver refuses a rate while its streams run at another one
    func changeSampleRate(to rate: Double) {
        DispatchQueue.global(qos: .userInitiated).async {
            guard !setSampleRate(rate) else { return }
            DispatchQueue.main.async {
                showAlert(localized("The device can't be changed to %@ kHz", kilohertzText(rate)), "")
            }
        }
    }
}

func showAlert(_ title: String, _ message: String) {
    NSApp.activate(ignoringOtherApps: true)
    let alert = NSAlert()
    alert.messageText = title
    alert.informativeText = message
    alert.runModal()
}

private func setSampleRate(_ rate: Double) -> Bool {
    guard let device = findDriverDevice() else { return false }
    var address = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyNominalSampleRate,
                                             mScope: kAudioObjectPropertyScopeGlobal,
                                             mElement: kAudioObjectPropertyElementMain)
    var value = Float64(rate)
    return AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<Float64>.size), &value) == noErr
}
