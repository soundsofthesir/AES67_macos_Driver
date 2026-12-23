import Foundation

/// What the window shows in place of the streams while it can't read the driver
struct DriverProblem: Equatable {
    enum Action: Equatable { case restartCoreAudio }

    let title: String
    var facts: [Fact] = []
    var action: Action?

    /// Nil while there is none, and until the first answer
    init?(_ connection: DriverConnection, appVersion: String) {
        func version(_ version: String?) -> [Fact] {
            version.map { [Fact(label: localized("Version"), value: singleLine($0))] } ?? []
        }
        switch connection {
        case .notReadYet, .connected:
            return nil
        case .noDriver(isInstalled: true):
            title = localized("Driver not loaded")
            action = .restartCoreAudio
        case .noDriver(isInstalled: false):
            title = localized("Driver not installed")
        case .tooOld(let driver):
            title = localized("Driver too old")
            facts = version(driver)
        case .otherProtocol(let major, _, let driver) where major < DriverMessage.protocolMajor:
            title = localized("Driver too old")
            facts = version(driver)
        case .otherProtocol(_, _, let driver):
            title = localized("AES67 Manager too old")
            facts = version(appVersion)
            if let driver { facts.append(Fact(label: localized("Driver"), value: singleLine(driver))) }
        case .noValidAnswer(let driver):
            title = localized("No answer from the driver")
            facts = version(driver)
        }
    }
}
