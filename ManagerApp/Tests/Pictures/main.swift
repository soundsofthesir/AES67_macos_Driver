// Draws the window, the menu and the settings to PNG files, from the fixed
// data in Situations.swift. It shows nothing on the screen, reads no driver
// and keeps no settings. Run it with Tests/pictures.sh.

import AppKit
import CoreAudio
import SwiftUI

guard #available(macOS 14, *), CommandLine.arguments.count >= 3,
      let resources = Bundle(path: CommandLine.arguments[1] + "/en.lproj") else {
    print("Usage: Pictures <ManagerApp/Resources> <folder for the pictures> (macOS 14 or newer)")
    exit(2)
}
textBundle = resources
textLocale = Locale(identifier: "en_US")
textTimeZone = TimeZone(identifier: "UTC")
NSApplication.shared.setActivationPolicy(.prohibited)
let folder = URL(fileURLWithPath: CommandLine.arguments[2])

func model(_ connection: DriverConnection, tab: ManagerTab = .streams, selected: String? = nil,
           isAdvanced: Bool = false) -> ManagerModel {
    let names = ["en0": "Ethernet", "en7": "USB 10/100/1000 LAN"]
    let model = ManagerModel(monitor: nil, settings: AppSettings(defaults: nil),
                             interfaceNames: { names },
                             appNames: { appsInUse($0) { appNamesInUse[$0] } }, appVersion: "0.1.0")
    model.isAdvanced = isAdvanced
    model.take(connection, at: situationTime)
    model.select(selected)
    model.tab = tab
    return model
}

/// What a driver with protocol 1.2 says
func now(_ streams: [StreamReading], ptp clock: DriverMessage.Ptp? = ptp(), at time: Date = situationTime,
         users: [DeviceUser] = [reaper, browser]) -> DriverData {
    var clock = clock
    if clock?.receiving == true { clock?.networkInterface = "en0" }
    var data = driverData(streams, ptp: clock, at: time, protocolMinor: 2, users: users, ptpInterface: "en0",
                          commands: ["add", "remove", "remap"])
    data.descriptions = Dictionary(uniqueKeysWithValues: streams
        .filter { $0.entry.direction == .send && $0.activity == .playing }
        .compactMap { stream in stream.status.map { ($0.id, "v=0") } })
    return data
}

/// Ten minutes of readings that end in `streams`
func history(_ streams: [StreamReading], isAdvanced: Bool = true, tab: ManagerTab = .stats,
             selected: String? = nil) -> ManagerModel {
    let model = model(.notReadYet, isAdvanced: isAdvanced)
    for second in stride(from: -600, through: 0, by: 1) {
        let time = situationTime.addingTimeInterval(Double(second))
        let offset = (sin(Double(second) / 9) + sin(Double(second) / 2.3)) * 0.06
        var streamsNow = Situation.runningNow
        if (-340 ..< -332).contains(second) {
            streamsNow[1] = silent("FOH Mix", seconds: UInt64(second + 341), first: 9, count: 2, sender: "10.46.70.31")
        }
        if second == 0 { streamsNow = streams }
        let isLocked = !(-420 ..< -417).contains(second)
        model.take(.connected(now(streamsNow, ptp: isLocked ? ptp(offset: offset) : noClock, at: time)), at: time)
    }
    model.select(selected)
    model.tab = tab
    return model
}

/// Lets SwiftUI finish its layout
func settle() { RunLoop.main.run(until: Date().addingTimeInterval(0.4)) }

func subviews<View: NSView>(_ type: View.Type, of view: NSView) -> [View] {
    (view as? View).map { [$0] } ?? view.subviews.flatMap { subviews(type, of: $0) }
}

/// Only the window server draws materials and glass, so a picture has a black
/// or an empty place there. This draws the two places that matter once more:
/// the sidebar's rows and the selected tab, each on a plain colour.
func drawSelections(of frame: NSView, to bitmap: NSBitmapImageRep) {
    func fill(_ rect: NSRect, radius: CGFloat) {
        NSColor.unemphasizedSelectedContentBackgroundColor.setFill()
        NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
    }
    NSGraphicsContext.saveGraphicsState()
    defer { NSGraphicsContext.restoreGraphicsState() }
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: bitmap)
    for list in subviews(NSTableView.self, of: frame) {
        let seen = list.visibleRect
        let materials = subviews(NSVisualEffectView.self, of: list)
        materials.forEach { $0.isHidden = true }
        guard !seen.isEmpty, let rows = list.bitmapImageRepForCachingDisplay(in: seen) else { continue }
        list.cacheDisplay(in: seen, to: rows)
        for material in materials { fill(frame.convert(material.bounds, from: material), radius: 8) }
        rows.draw(in: frame.convert(seen, from: list), from: .zero, operation: .sourceOver, fraction: 1,
                  respectFlipped: false, hints: nil)
    }
    for control in subviews(NSSegmentedControl.self, of: frame) where control.selectedSegment >= 0 {
        let place = frame.convert(control.bounds, from: control)
        let width = place.width / CGFloat(control.segmentCount)
        let segment = NSRect(x: place.minX + width * CGFloat(control.selectedSegment), y: place.minY,
                             width: width, height: place.height).insetBy(dx: 4, dy: 4)
        fill(segment, radius: segment.height / 2)
        let text = NSAttributedString(string: control.label(forSegment: control.selectedSegment) ?? "", attributes: [
            .font: NSFont.systemFont(ofSize: 13, weight: .medium), .foregroundColor: NSColor.labelColor
        ])
        text.draw(at: NSPoint(x: segment.midX - text.size().width / 2, y: segment.midY - text.size().height / 2))
    }
}

/// Draws as the window that has the keyboard, without being it
final class ActiveWindow: NSWindow {
    override var isKeyWindow: Bool { true }
    override var isMainWindow: Bool { true }
}

@available(macOS 14, *)
func draw(_ name: String, _ view: some View, size: CGSize? = nil, hasToolbar: Bool = false) {
    for (suffix, appearance) in [("light", NSAppearance.Name.aqua), ("dark", .darkAqua)] {
        let controller = NSHostingController(rootView: view.environment(\.controlActiveState,
            .key).environment(\.displayScale, 2))
        if hasToolbar { controller.sceneBridgingOptions = [.toolbars, .title] }
        let window = ActiveWindow(contentViewController: controller)
        window.isReleasedWhenClosed = false
        window.appearance = NSAppearance(named: appearance)
        if hasToolbar {
            window.styleMask = [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView]
            window.toolbarStyle = .unified
            window.titleVisibility = .hidden
        } else {
            window.styleMask = [.borderless]
        }
        window.setContentSize(size ?? controller.view.fittingSize)
        settle()
        // SwiftUI can have set it back
        if hasToolbar { window.titleVisibility = .hidden }
        guard let frame = window.contentView?.superview ?? window.contentView,
              let bitmap = NSBitmapImageRep(
                bitmapDataPlanes: nil, pixelsWide: Int(frame.bounds.width * 2), pixelsHigh: Int(frame.bounds.height * 2),
                bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0) else { continue }
        bitmap.size = frame.bounds.size
        frame.cacheDisplay(in: frame.bounds, to: bitmap)
        // The window server draws the window's background, so it goes under the picture
        window.appearance?.performAsCurrentDrawingAppearance {
            drawSelections(of: frame, to: bitmap)
            NSGraphicsContext.saveGraphicsState()
            NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: bitmap)
            NSColor.windowBackgroundColor.setFill()
            frame.bounds.fill(using: .destinationOver)
            NSGraphicsContext.restoreGraphicsState()
        }
        do {
            guard let data = bitmap.representation(using: .png, properties: [:]) else { continue }
            try data.write(to: folder.appendingPathComponent("\(name)-\(suffix).png"))
        } catch {
            print("\(name): \(error)")
            exit(1)
        }
    }
}

@available(macOS 14, *)
func drawWindow(_ name: String, _ model: ManagerModel, _ changes: StreamChanges? = nil, _ setup: DriverSetup? = nil,
                size: CGSize = CGSize(width: 900, height: 560)) {
    draw(name, MainWindow(model: model, device: DeviceControl(), changes: changes ?? changing(model),
                          setup: setup ?? settingUp(model)), size: size, hasToolbar: true)
}

let pictureNetworks = NetworkReading(choices: [
    NetworkChoice(id: "en0", name: "Ethernet", state: .connected),
    NetworkChoice(id: "en7", name: "USB 10/100/1000 LAN", state: .noCable),
    NetworkChoice(id: "en1", name: "Wi-Fi", state: .wireless)
], names: ["en0": "Ethernet", "en7": "USB 10/100/1000 LAN", "en1": "Wi-Fi"])

/// Without this Mac's networks and files, and without the password
func settingUp(_ model: ManagerModel, _ networks: NetworkReading = pictureNetworks,
               settings: DriverSettings = DriverSettings(hasFiles: true, networkInterface: "en0", clock: .network),
               outcome: RestartOutcome = .cancelled) -> DriverSetup {
    DriverSetup(model: model, networks: NetworkList(read: { networks }, watch: { _, _ in nil }), run: { _ in outcome },
                read: { settings }, localAddresses: { [] })
}

/// The Settings, the first start and the bar about a clock
@available(macOS 14, *)
func drawSetup() {
    let running = now(Situation.runningNow)
    func settings(_ name: String, isAdvanced: Bool, outcome: RestartOutcome = .cancelled,
                  steps: (DriverSetup) -> Void = { _ in }) {
        let model = model(.connected(running), isAdvanced: isAdvanced)
        let setup = settingUp(model, outcome: outcome)
        setup.openSettings()
        settle()
        steps(setup)
        settle()
        draw(name + (isAdvanced ? "-advanced" : ""), SettingsView(model: model, setup: setup))
    }
    for isAdvanced in [false, true] {
        settings("70-settings", isAdvanced: isAdvanced)
        settings("71-settings-changed", isAdvanced: isAdvanced) {
            $0.draft.latencyMs = 4
            $0.draft.typedDomain = "3"
        }
        settings("72-settings-other-network", isAdvanced: isAdvanced) { $0.draft.networkInterface = "en7" }
        settings("73-settings-failed", isAdvanced: isAdvanced,
                 outcome: .failed(localized("Not only root can change %@", "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver"))) {
            $0.draft.clock = .thisMac
            $0.apply {}
        }
    }
    settings("74-settings-wrong-domain", isAdvanced: true) { $0.draft.typedDomain = "200" }
    let noDriver = model(.noDriver(isInstalled: true))
    draw("75-settings-no-driver", SettingsView(model: noDriver, setup: settingUp(noDriver)))

    for (suffix, isAdvanced, size) in [("", false, CGSize(width: 900, height: 560)),
                                       ("-advanced", true, CGSize(width: 900, height: 560)),
                                       ("-smallest", true, MainWindow.smallestSize)] {
        func first(_ name: String, _ networks: NetworkReading = pictureNetworks,
                   outcome: RestartOutcome = .cancelled, isChoosingClock: Bool = false,
                   steps: (DriverSetup) -> Void = { _ in }) {
            var data = now([], ptp: nil)
            data.settings = DriverSettings()
            let model = model(.connected(data), isAdvanced: isAdvanced)
            let setup = settingUp(model, networks, outcome: outcome)
            setup.networks.follow(true)
            settle()
            steps(setup)
            settle()
            guard !isChoosingClock else {
                // Without the window's toolbar
                draw(name + suffix, FirstStartView(setup: setup, networks: setup.networks, isChoosingClock: true),
                     size: size)
                return
            }
            drawWindow(name + suffix, model, nil, setup, size: size)
        }
        first("80-first-start")
        first("80-first-start-clock", isChoosingClock: true)
        first("81-first-start-no-network", NetworkReading())
        first("82-first-start-failed", outcome: .failed(localized("Driver too old"))) { $0.setUp() }
        drawWindow("83-use-domain" + suffix, model(.connected(now(Situation.runningNow, ptp: noClock)),
                                                   isAdvanced: isAdvanced), size: size)
        let failed = model(.connected(now(Situation.runningNow, ptp: noClock)), isAdvanced: isAdvanced)
        let setup = settingUp(failed, outcome: .failed("Core Audio didn't load the driver within 15 seconds"))
        setup.use(domain: 3)
        settle()
        drawWindow("84-use-domain-failed" + suffix, failed, nil, setup, size: size)
    }
    let away = model(.connected(running))
    let setup = settingUp(away, outcome: .restarted)
    setup.use(domain: 3)
    away.take(.noDriver(isInstalled: true), at: situationTime)
    drawWindow("85-restarting", away, nil, setup)
}

/// Gives every change the same result, without a driver
final class PictureTarget: ChangeTarget {
    let result: String
    private var id = ""
    init(result: String) { self.result = result }
    func readKey() -> String? { String(repeating: "0", count: driverKeyLength) }
    func write(_ request: String) -> RequestAnswer {
        id = String(request.split(separator: "\n")[1])
        return .taken
    }
    func readResults() -> String? { "{\"results\": [{\"id\": \"\(id)\", \(result)}]}" }
    func localInterfaces() -> [String] { ["en0"] }
}

/// A Mac that sends its sound to AES67 Device, and had this output before
final class PictureSound: SoundOutput {
    private let earlier: String?
    init(earlier: String?) { self.earlier = earlier }
    var current: AudioObjectID? { 9 }
    var driverDevice: AudioObjectID? { 9 }
    func uid(of device: AudioObjectID) -> String? { nil }
    func name(of device: AudioObjectID) -> String? { earlier }
    func device(withUID uid: String) -> AudioObjectID? { earlier == nil ? nil : 1 }
    func use(_ device: AudioObjectID) -> Bool { false }
    func listen(on queue: DispatchQueue, _ changed: @escaping () -> Void) {}
}

/// Settings that leave no file
final class PictureDefaults: UserDefaults {
    override func object(forKey name: String) -> Any? { nil }
    override func bool(forKey name: String) -> Bool { false }
    override func string(forKey name: String) -> String? { "earlier" }
    override func set(_ value: Any?, forKey name: String) {}
}

/// The window's steps, with a search that has found `lines`
func changing(_ model: ManagerModel, finds lines: [String] = [], ends: SearchEnd? = nil, old: [OldStream] = [],
              result: String = "\"applied\": false", sound: PictureSound? = nil,
              steps: (StreamChanges) -> Void = { _ in }) -> StreamChanges {
    let search = NetworkSearch(start: { _, line, ended in
        lines.forEach { line(Data($0.utf8)) }
        if let ends { DispatchQueue.main.async { ended(ends) } }
        return {}
    }, pause: 1000, retryPause: 1000)
    let settings = AppSettings(defaults: sound == nil ? nil : PictureDefaults())
    let changes = StreamChanges(model: model, changer: DriverChanger(target: PictureTarget(result: result)),
                                search: search, settings: settings,
                                macSound: sound.map { MacSound(output: $0, settings: settings) },
                                macName: { "Studio Mac" }, oldStreams: { old },
                                localAddresses: { [("en0", "10.46.70.1")] })
    model.setVisible(UUID(), true)
    settle()
    steps(changes)
    settle()
    return changes
}

func foundLine(_ name: String, _ address: String, _ channels: Int, _ sender: String, rate: Int = 48000) -> String {
    "{\"stream\": {\"name\": \"\(name)\", \"address\": \"\(address)\", \"port\": 5004, \"channels\": \(channels), "
        + "\"sampleRate\": \(rate), \"sender\": \"\(sender)\", \"sdp\": \"v=0\"}}"
}

/// As in the design, with one that is received already
let onTheNetwork = [
    foundLine("FOH Mix", "239.69.12.9", 2, "10.46.70.31"),
    foundLine("Stage Box 9-16", "239.69.12.17", 8, "10.46.70.20"),
    foundLine("Broadcast Return", "239.69.14.2", 2, "10.46.70.44"),
    foundLine("Video Wall", "239.69.15.1", 2, "10.46.70.52", rate: 96000),
    "{\"stream\": {\"name\": \"B\u{FFFD}hne links\", \"address\": \"239.69.16.1\", \"port\": 5004, \"channels\": 2, "
        + "\"sampleRate\": 48000, \"sender\": \"10.46.70.53\", \"problem\": \"its description isn't valid UTF-8 text\"}}",
    "{\"silent\": {\"name\": \"FOH-Console\", \"addresses\": [\"10.46.70.60\"]}}",
    "{\"unreadable\": {\"name\": \"Monitor desk, stage left, wedge 3 and side fill\", \"sender\": \"10.46.70.61\", "
        + "\"problem\": \"its description can't be read: its line a=ptime:fast\"}}"
]

let intercomSDP = "v=0\no=- 18446744073709551999 1 IN IP4 10.46.70.60\ns=Intercom 1-8\nc=IN IP4 239.69.20.1/32\nt=0 0\n"
    + "m=audio 5004 RTP/AVP 98\na=rtpmap:98 L24/48000/8\na=ptime:1"

/// The panes for new send streams, other channels and an earlier version's streams
@available(macOS 14, *)
func drawSending() {
    let streams = Situation.runningNow.map { listed($0) }
    for (suffix, isAdvanced, size) in [("", false, CGSize(width: 900, height: 560)),
                                       ("-advanced", true, CGSize(width: 900, height: 560)),
                                       ("-smallest", true, MainWindow.smallestSize)] {
        func window(_ name: String, _ streams: [StreamReading], selected: StreamReading? = nil, latency: Int = 48,
                    result: String = "\"applied\": false", old: [OldStream] = [], finds: [String] = [],
                    sound: PictureSound? = nil, _ steps: (StreamChanges) -> Void) {
            var data = now(streams)
            data.status?.outputLatencySamples = latency
            let shown = model(.connected(data), selected: selected?.id, isAdvanced: isAdvanced)
            drawWindow(name + suffix, shown, changing(shown, finds: finds, old: old, result: result, sound: sound, steps: steps), size: size)
        }
        window("50-new-stream", Array(streams[0...1]), latency: 0) { $0.show(.newStream) }
        window("51-new-stream-later", streams) {
            $0.show(.newStream)
            $0.form.channels = 16
            $0.typeAddress()
        }
        window("52-new-stream-problems", streams + [reading("Wall", .send, first: 11, count: 110)]) {
            $0.show(.newStream)
            $0.form.channels = 16
            $0.form.typedAddress = "10.46.70.1"
        }
        window("53-change-inputs", streams, selected: streams[1]) { $0.askWhere(toMove: streams[1]) }
        let refused = "\"applied\": false, \"reason\": \"Outputs 21 to 28 are in use by \\\"Wall\\\"\""
        window("54-change-outputs-refused", streams, selected: streams[3], result: refused) {
            $0.askWhere(toMove: streams[3])
            $0.typedChannel = "21"
            $0.move(streams[3], to: 21)
        }
        window("55-earlier-version", streams, latency: 0, old: earlierStreams) { _ in }
        let speakers = PictureSound(earlier: "MacBook Pro Speakers")
        window("56-sound-lost", Array(streams[0...1]), sound: speakers) { _ in }
        window("57-sound-lost-unplugged", Array(streams[0...1]), sound: PictureSound(earlier: nil)) { _ in }
        window("58-sound-lost-refused", Array(streams[0...1]), sound: speakers) { $0.sound.takeBack() }
        window("59-remove-mac-sound", streams, selected: streams[2], sound: speakers) {
            $0.ask(aboutRemoving: streams[2])
        }
        window("60-move-mac-sound", streams, selected: streams[2], sound: speakers) {
            $0.askWhere(toMove: streams[2])
            $0.typedChannel = "21"
        }
        window("62-mac-sound-too", Array(streams[0...1]), sound: speakers) {
            $0.show(.newStream)
            $0.form.sound = .apps
        }
        window("61-address-taken", streams, finds: [foundLine("FOH Mix", "239.69.20.2", 2, "10.46.70.31")]) {
            $0.show(.newStream)
            $0.form.channels = 16
            $0.form.typedAddress = "239.69.20.1"
        }
    }
}

/// One that can go either way, one to send, one that the driver has, and one with another rate
let earlierStreams = [
    earlier(0, "Monitor desk", nil, "239.69.30.1", 8), earlier(1, "Mac to desk", .send, "239.69.30.2", 2),
    earlier(2, "FOH Mix", .receive, "239.69.12.9", 2), earlier(3, "Video Wall", .receive, "239.69.30.4", 2, rate: 96000)
]

func earlier(_ id: Int, _ name: String, _ direction: StreamDirection?, _ address: String, _ channels: Int,
             rate: Double = 48000) -> OldStream {
    OldStream(id: id, entry: .init(name: name, direction: direction, address: address, port: 5004, payloadType: 97,
                                   encoding: "L24", sampleRate: rate, channels: channels))
}

/// The panes that add and remove streams, each at its usual size and at the smallest one
@available(macOS 14, *)
func drawChanges() {
    let streams = Situation.runningNow.map { listed($0) }
    let faulty = Situation.faultyNow.map { listed($0) }
    for (suffix, isAdvanced, size) in [("", false, CGSize(width: 900, height: 560)),
                                       ("-advanced", true, CGSize(width: 900, height: 560)),
                                       ("-smallest", true, MainWindow.smallestSize)] {
        func new(_ streams: [StreamReading], selected: StreamReading? = nil) -> ManagerModel {
            model(.connected(now(streams)), selected: selected?.id, isAdvanced: isAdvanced)
        }
        func window(_ name: String, _ model: ManagerModel, _ changes: StreamChanges) {
            drawWindow(name + suffix, model, changes, size: size)
        }
        var shown = new(streams)
        window("30-network", shown, changing(shown, finds: onTheNetwork, ends: .complete) { $0.show(.network) })
        shown = new([])
        window("31-network-searching", shown, changing(shown, finds: [onTheNetwork[1]]))
        shown = new(streams)
        window("32-network-denied", shown,
               changing(shown, finds: ["{\"denied\": true}"], ends: .failed("")) { $0.show(.network) })
        shown = new(streams)
        let refused = "\"applied\": false, \"reason\": \"The streams have changed meanwhile. Look at them again first\""
        window("33-network-refused", shown, changing(shown, finds: onTheNetwork, ends: .complete, result: refused) {
            $0.show(.network)
            settle()
            $0.add($0.foundStreams[2])
        })
        shown = new(streams)
        window("34-other-stream", shown, changing(shown) { $0.show(.other) })
        shown = new(streams, selected: streams[1])
        window("35-remove", shown, changing(shown) { $0.ask(aboutRemoving: streams[1]) })
        shown = new(faulty, selected: faulty[2])
        let announced = foundLine("Comms Program", "239.69.13.1", 2, "10.46.70.35")
        window("36-use-2-channels", shown, changing(shown, finds: [announced]))
        shown = new(faulty, selected: faulty[2])
        let taken = "\"applied\": false, \"reason\": \"The stream needs 2 inputs in a row, and the free ones aren't next to each other\""
        window("44-use-2-channels-refused", shown, changing(shown, finds: [announced], result: taken) {
            guard let found = $0.correction(of: faulty[2]) else { return }
            $0.use(found, for: faulty[2])
        })
        shown = new(faulty, selected: faulty[1])
        window("37-still-announced", shown, changing(shown, finds: [onTheNetwork[0]]))
        shown = new(streams)
        let unsaved = "\"applied\": true, \"saved\": false, "
            + "\"saveProblem\": \"Failed to replace streams.json: No space left on device\""
        window("38-not-saved", shown, changing(shown, finds: onTheNetwork, result: unsaved) {
            $0.show(.network)
            settle()
            $0.add($0.foundStreams[1])
        })
    }
    var data = now(streams)
    data.hasKey = false
    drawWindow("39-standard-user", model(.connected(data)))
    data.streams = []
    drawWindow("40-standard-user-no-streams", model(.connected(data)))
    let size = CGSize(width: 640, height: 400)
    let changes = changing(model(.connected(now(streams))))
    draw("41-other-stream-sdp", OtherStreamPane(changes: changes, sdp: intercomSDP), size: size)
    draw("42-other-stream-wrong-sdp", OtherStreamPane(changes: changes, sdp: "v=0"), size: size)
    draw("43-other-stream-address", OtherStreamPane(changes: changes, way: .address), size: size)
}

// Tests/pictures.sh starts the tool a second time for this one, as AppKit reads
// the setting only once
if #available(macOS 14, *), NSScroller.preferredScrollerStyle == .legacy, UserDefaults.standard
    .volatileDomain(forName: UserDefaults.argumentDomain)["AppleShowScrollBars"] != nil {
    drawWindow("28-smallest-stats-scroll-bars", history(Situation.faultyNow), size: MainWindow.smallestSize)
    exit(0)
}

if #available(macOS 14, *) {
    // Only these, if asked for
    if CommandLine.arguments.contains("changes") {
        drawChanges()
        drawSending()
        exit(0)
    }
    if CommandLine.arguments.contains("setup") {
        drawSetup()
        exit(0)
    }
    if CommandLine.arguments.contains("sending") {
        drawSending()
        exit(0)
    }
    let faulty = now(Situation.faultyNow)
    let running = now(Situation.runningNow)
    let long = Situation.many[2].name
    drawWindow("01-running", model(.connected(running)))
    drawWindow("02-fault", history(Situation.faultyNow, isAdvanced: false, tab: .streams, selected: "FOH Mix"))
    drawWindow("03-fault-advanced", model(.connected(faulty), selected: "Reaper stems", isAdvanced: true))
    drawWindow("04-no-clock", model(.connected(now(Situation.runningNow, ptp: noClock))))
    drawWindow("16-ptp-no-network", model(.connected(now(Situation.runningNow, ptp: noNetwork))))
    drawWindow("05-waiting-for-app", model(.connected(now(Situation.waiting, users: [browser]))))
    drawWindow("06-no-driver", model(.noDriver(isInstalled: true)))
    drawWindow("07-driver-too-old", model(.tooOld(version: "0.1.0 build 24 (abc1234)")))
    drawWindow("08-no-streams", model(.connected(now([]))))
    drawWindow("09-channels", model(.connected(running), tab: .channels))
    drawWindow("10-stats", history(Situation.faultyNow), size: CGSize(width: 900, height: 820))
    drawWindow("11-smallest", model(.connected(faulty), selected: "FOH Mix", isAdvanced: true),
        size: MainWindow.smallestSize)
    drawWindow("12-smallest-stats", history(Situation.faultyNow), size: MainWindow.smallestSize)
    drawWindow("13-long-list", model(.connected(now(Situation.many)), selected: long))
    drawWindow("14-long-list-channels", model(.connected(now(Situation.many)), tab: .channels))
    drawWindow("15-long-list-stats", model(.connected(now(Situation.many)), tab: .stats, isAdvanced: true))
    drawWindow("17-send-advanced", model(.connected(running), selected: "Playback", isAdvanced: true))
    drawWindow("18-wrong-format", model(.connected(faulty), selected: "Comms Program"))
    drawWindow("19-older-driver", model(.connected(driverData(Situation.faulty)), selected: "Comms Program",
                                        isAdvanced: true))
    drawWindow("29-unlocked", model(.connected(now(Situation.runningNow, ptp: unconfirmedClock)), tab: .stats))
    drawWindow("26-send-no-network", model(.connected(now(Situation.sendingNowhere)), selected: "Playback", isAdvanced: true))
    let twoNetworks = [Situation.faultyNow[0], Situation.faultyNow[1].with(interface: "en7", runningFor: 200_000)]
    drawWindow("27-smallest-two-networks", model(.connected(now(twoNetworks, ptp: noClock)), isAdvanced: true),
        size: MainWindow.smallestSize)
    draw("20-menu", MenuPanel(model: model(.connected(running))) {})
    draw("21-menu-fault", MenuPanel(model: history(Situation.faultyNow)) {})
    draw("22-menu-no-driver", MenuPanel(model: model(.noDriver(isInstalled: true))) {})
    draw("25-menu-ptp-no-network", MenuPanel(model: model(.connected(now(Situation.runningNow, ptp: noNetwork)))) {})
    draw("23-menu-symbol", HStack(spacing: 24) { MenuBarSymbol(faultCount: 0); MenuBarSymbol(faultCount: 2) }.padding(8))
    drawChanges()
    drawSending()
    drawSetup()
}
