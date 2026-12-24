import CoreAudio
import Foundation

/// The driver's own Core Audio properties, each with a text
enum DriverProperty: AudioObjectPropertySelector {
    case version = 0x61657376  // 'aesv', see Shared/Version.h.in
    case info = 0x61657369     // 'aesi', this and the next three in ControlMessages.h
    case status = 0x61657373   // 'aess'
    case streams = 0x6165736c  // 'aesl'
    case descriptions = 0x61657364  // 'aesd'
    case requests = 0x61657371  // 'aesq', see ControlRequests.h. Only DriverChanger uses it.
}

enum DriverAnswer: Equatable {
    case text(String)
    /// The device doesn't have the property
    case missing
    case failed

    var text: String? {
        if case .text(let text) = self { return text }
        return nil
    }
}

enum DriverEvent {
    case coreAudioRestarted
    case devicesChanged
    case streamListChanged
}

/// Where the driver's texts come from. The tests have one without a device.
/// All calls but the first are made on one queue, never the main one.
protocol DriverSource: AnyObject {
    /// `handler` gets the events, on any thread. Call it once, before the rest.
    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void)
    /// Asks Core Audio for its own events, again after each restart
    func listenToCoreAudio()
    /// Asks for the notices of the stream list, in place of an earlier device's
    func listenToStreamList(of device: AudioObjectID)
    func findDevice() -> AudioObjectID?
    /// Whether the driver's files are there, which Core Audio may not have loaded
    func isInstalled() -> Bool
    /// Whether this user has access to the driver's key, which changes need
    func canReadKey() -> Bool
    /// What the driver's files say, which it reads when it is loaded
    func readSettings() -> DriverSettings?
    func read(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer
    /// The processes that play or record through the device. Nil if this macOS can't tell.
    func users(of device: AudioObjectID) -> [DeviceUser]?
}

/// What the views can show
enum DriverConnection: Equatable {
    case notReadYet
    case noDriver(isInstalled: Bool)
    /// A driver from before "aesi", with its version if it tells one
    case tooOld(version: String?)
    /// A driver with another major protocol number
    case otherProtocol(major: Int, minor: Int?, version: String?)
    /// The device is there, but gives no answer or one that can't be read
    case noValidAnswer(version: String?)
    case connected(DriverData)
}

struct DriverData: Equatable {
    let version: String?
    let info: DriverMessage.Info
    /// Nil while nobody looks, and until there is one that isn't old
    var status: DriverMessage.Status?
    var streams: [StreamReading]
    /// When the app first read this load of the driver
    var loadSeenAt: Date?
    /// The SDP of each announced send stream, while somebody wants one
    var descriptions: [UUID: String] = [:]
    /// Who plays or records through the device, while somebody wants to know.
    /// Nil if it isn't known.
    var users: [DeviceUser]?
    /// The interface that PTP is set to, as the driver named it last in this
    /// load. It stays after the interface has gone, when the driver names
    /// none. Nil if PTP can choose: it could have moved to another one since.
    var ptpInterface: String?
    /// Of the stream list. A change names it, so that the driver refuses one
    /// for a list that the user hasn't seen.
    var revision: UInt64 = 0
    var hasKey = false
    /// As the files were when the app found this driver. Nil if not known.
    var settings: DriverSettings?

    /// Whether the driver has the commands for adding and removing streams. An
    /// older one hasn't.
    var takesChanges: Bool { info.commands.contains("add") && info.commands.contains("remove") }
    /// Whether it can give a stream other channels, and this user may have it do so
    var canMove: Bool { info.commands.contains("remap") && hasKey }
    /// Whether this user can have it make one
    var canChange: Bool { takesChanges && hasKey }

    /// Whether the driver says which interfaces are in use. If not, only the
    /// settings of the streams are known.
    var reportsInterfaces: Bool { info.protocolMinor >= 2 }
}

/// Reads the driver and keeps what it said. It waits for Core Audio, so use it
/// on one queue that isn't the main one. DriverMonitor does.
final class DriverSession {
    /// The driver makes a status only while someone reads, so the first one
    /// after a pause is from before it
    static let oldestStatus: TimeInterval = 2
    /// After so many old ones in a row the status counts as unknown
    static let mostOldReads = 5
    /// The driver also makes a status when its list may have changed. Two that
    /// are closer than this don't tell a silent stream from one that has just
    /// started.
    static let shortestChangeMs: UInt64 = 500
    /// A device can be there before its properties answer. After so many tries
    /// it counts as an old driver, until another one is loaded.
    static let mostTooOldReads = 5

    private(set) var connection = DriverConnection.notReadYet

    private let source: DriverSource
    private let now: () -> Date
    private var device: AudioObjectID?
    private var isWatched = false
    private var loadID: String?
    private var loadSeenAt: Date?
    private var list = DriverMessage.StreamList(revision: 0, streams: [])
    private var status: DriverMessage.Status?
    private var earlierStatus: DriverMessage.Status?
    private var oldReads = 0
    private var tooOldReads = 0
    private var wantsDescriptions = false
    private var descriptions: [UUID: String] = [:]
    private var wantsUsers = false
    private var users: [DeviceUser]?
    private var ptpInterface: String?

    init(source: DriverSource, now: @escaping () -> Date = Date.init) {
        self.source = source
        self.now = now
    }

    /// Whether to read the status again soon, not only at the next second
    var wantsStatusSoon: Bool { isWatched && oldReads > 0 && oldReads < Self.mostOldReads }

    func start() {
        source.listenToCoreAudio()
        readAll()
    }

    func handle(_ event: DriverEvent) {
        switch event {
        case .coreAudioRestarted:
            // Core Audio forgot the listeners. The device may come only later,
            // with .devicesChanged
            source.listenToCoreAudio()
            readAll()
        case .devicesChanged:
            if source.findDevice() != device || !isConnected { readAll() }
        case .streamListChanged:
            readStreamList()
        }
    }

    /// Without anyone looking, nothing reads the status
    func setWatched(_ watched: Bool) {
        guard watched != isWatched else { return }
        isWatched = watched
        forgetStatus()
        if watched { readAgain() } else { update() }
    }

    /// The SDPs are read with each status while this is on
    func setWantsDescriptions(_ wanted: Bool) {
        guard wanted != wantsDescriptions else { return }
        wantsDescriptions = wanted
        readDescriptions()
        update()
    }

    /// The processes that use the device are read with each status while this is on
    func setWantsUsers(_ wanted: Bool) {
        guard wanted != wantsUsers else { return }
        wantsUsers = wanted
        readUsers()
        update()
    }

    /// Call once a second while someone looks
    func readAgain() {
        guard isWatched else { return }
        switch connection {
        case .connected: readStatus()
        case .notReadYet, .noDriver, .noValidAnswer: readAll()
        case .tooOld where tooOldReads < Self.mostTooOldReads:
            let reads = tooOldReads + 1
            readAll()
            tooOldReads = reads
        case .tooOld, .otherProtocol: break  // until another driver is loaded
        }
    }

    // MARK: - Reading

    private var isConnected: Bool {
        if case .connected = connection { return true }
        return false
    }

    private func readAll() {
        tooOldReads = 0
        device = source.findDevice()
        guard let device else {
            forgetStatus()
            connection = .noDriver(isInstalled: source.isInstalled())
            return
        }
        let version = source.read(.version, of: device).text
        connection = connect(to: device, version: version)
        guard isConnected else {
            forgetStatus()
            return
        }
        readUsers()
        update()
    }

    private func connect(to device: AudioObjectID, version: String?) -> DriverConnection {
        let infoText: String
        switch source.read(.info, of: device) {
        case .text(let text): infoText = text
        case .failed: return .noValidAnswer(version: version)
        case .missing:
            // A device that has just gone has no properties either
            guard source.findDevice() == device else {
                self.device = nil
                return .noDriver(isInstalled: source.isInstalled())
            }
            return .tooOld(version: version)
        }
        guard let number = try? DriverMessage.decode(DriverMessage.ProtocolNumber.self, from: infoText) else {
            return .noValidAnswer(version: version)
        }
        guard number.protocolMajor == DriverMessage.protocolMajor else {
            return .otherProtocol(major: number.protocolMajor, minor: number.protocolMinor, version: version)
        }
        guard let info = try? DriverMessage.decode(DriverMessage.Info.self, from: infoText) else {
            return .noValidAnswer(version: version)
        }
        if info.loadID != loadID {
            // Another load: its counters began at 0
            loadID = info.loadID
            loadSeenAt = now()
            ptpInterface = nil
            forgetStatus()
        }

        // Before the list is read, so that no change is missed in between
        source.listenToStreamList(of: device)
        guard let newList: DriverMessage.StreamList = message(.streams, of: device),
              !isWatched || takeStatus(from: device) else { return .noValidAnswer(version: version) }
        list = newList
        return .connected(DriverData(version: version, info: info, status: status, streams: readings,
                                     loadSeenAt: loadSeenAt, ptpInterface: ptpInterface, revision: list.revision,
                                     hasKey: source.canReadKey(), settings: source.readSettings()))
    }

    private func readStreamList() {
        guard isConnected, let device, let newList: DriverMessage.StreamList = message(.streams, of: device) else {
            readAll()
            return
        }
        list = newList
        update()
    }

    private func readStatus() {
        // It fails if the driver has gone or was replaced: find it again. The
        // load ID comes second, so that it is also the status's.
        guard let device, takeStatus(from: device),
              let info: DriverMessage.Info = message(.info, of: device), info.loadID == loadID else {
            readAll()
            return
        }
        readDescriptions()
        readUsers()
        update()
    }

    /// Returns false without a valid answer. An old status isn't kept, but is one.
    private func takeStatus(from device: AudioObjectID) -> Bool {
        guard let new: DriverMessage.Status = message(.status, of: device) else { return false }
        // Either way: the clock of the Mac may have been set back meanwhile
        guard abs(now().timeIntervalSince1970 - Double(new.madeAtMs) / 1000) <= Self.oldestStatus else {
            oldReads += 1
            if oldReads >= Self.mostOldReads {
                status = nil
                earlierStatus = nil
            }
            return true
        }
        oldReads = 0
        // The driver makes one a second, so a read can get the same one again
        if let status, new.madeAtMs != status.madeAtMs,
           new.madeAtMs < status.madeAtMs || new.madeAtMs - status.madeAtMs >= Self.shortestChangeMs {
            earlierStatus = status
        }
        status = new
        ptpInterface = new.ptp?.fixedInterface == true ? new.ptp?.networkInterface ?? ptpInterface : nil
        return true
    }

    /// Without a status from now, the SDPs can be from before a pause too
    private func readDescriptions() {
        descriptions = [:]
        guard wantsDescriptions, status != nil, oldReads == 0, let device,
              case .connected(let data) = connection, data.info.protocolMinor >= 2,
              let new: DriverMessage.Descriptions = message(.descriptions, of: device) else { return }
        descriptions = Dictionary(new.descriptions.map { ($0.id, $0.sdp) }, uniquingKeysWith: { first, _ in first })
    }

    private func readUsers() {
        users = nil
        guard wantsUsers, isConnected, status != nil, let device else { return }
        users = source.users(of: device)
    }

    private func message<Message: Decodable>(_ property: DriverProperty, of device: AudioObjectID) -> Message? {
        source.read(property, of: device).text.flatMap { try? DriverMessage.decode(Message.self, from: $0) }
    }

    private var readings: [StreamReading] {
        streamReadings(list: list, status: status, earlier: earlierStatus)
    }

    private func update() {
        guard case .connected(var data) = connection else { return }
        data.status = status
        data.streams = readings
        data.descriptions = descriptions
        data.users = users
        data.ptpInterface = ptpInterface
        data.revision = list.revision
        connection = .connected(data)
    }

    private func forgetStatus() {
        status = nil
        earlierStatus = nil
        descriptions = [:]
        users = nil
        oldReads = 0
    }
}
