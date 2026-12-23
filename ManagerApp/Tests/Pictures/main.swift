// Draws the window, the menu and the settings to PNG files, from the fixed
// data in Situations.swift. It shows nothing on the screen, reads no driver
// and keeps no settings. Run it with Tests/pictures.sh.

import AppKit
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
    var data = driverData(streams, ptp: clock, at: time, protocolMinor: 2, users: users, ptpInterface: "en0")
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
func drawWindow(_ name: String, _ model: ManagerModel, size: CGSize = CGSize(width: 900, height: 560)) {
    draw(name, MainWindow(model: model, device: DeviceControl()), size: size, hasToolbar: true)
}

// Tests/pictures.sh starts the tool a second time for this one, as AppKit reads
// the setting only once
if #available(macOS 14, *), NSScroller.preferredScrollerStyle == .legacy, UserDefaults.standard
    .volatileDomain(forName: UserDefaults.argumentDomain)["AppleShowScrollBars"] != nil {
    drawWindow("28-smallest-stats-scroll-bars", history(Situation.faultyNow), size: MainWindow.smallestSize)
    exit(0)
}

if #available(macOS 14, *) {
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
    drawWindow("26-send-no-network", model(.connected(now(Situation.sendingNowhere)), selected: "Playback", isAdvanced: true))
    let twoNetworks = [Situation.faultyNow[0], Situation.faultyNow[1].with(interface: "en7", runningFor: 200_000)]
    drawWindow("27-smallest-two-networks", model(.connected(now(twoNetworks, ptp: noClock)), isAdvanced: true),
        size: MainWindow.smallestSize)
    draw("20-menu", MenuPanel(model: model(.connected(running))) {})
    draw("21-menu-fault", MenuPanel(model: history(Situation.faultyNow)) {})
    draw("22-menu-no-driver", MenuPanel(model: model(.noDriver(isInstalled: true))) {})
    draw("25-menu-ptp-no-network", MenuPanel(model: model(.connected(now(Situation.runningNow, ptp: noNetwork)))) {})
    draw("23-menu-symbol", HStack(spacing: 24) { MenuBarSymbol(faultCount: 0); MenuBarSymbol(faultCount: 2) }.padding(8))
    draw("24-settings", SettingsView(model: model(.connected(running))))
}
