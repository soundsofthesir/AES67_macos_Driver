import SwiftUI

struct MainWindow: View {
    @ObservedObject var model: ManagerModel
    @ObservedObject var device: DeviceControl
    @ObservedObject var changes: StreamChanges
    @ObservedObject var setup: DriverSetup

    /// Wide enough for a stream and for the tables of Stats
    static let smallestSize = CGSize(width: 760, height: 400)

    @State private var width = Self.smallestSize.width

    var body: some View {
        VStack(spacing: 0) {
            if let fault = model.networkFault, !model.showsFirstStart {
                FaultBar(text: fault.text, detail: fault.detail, hint: localized("Sound stops for a moment"),
                         button: setup.domainWithClock.map { localized("Use domain %@", "\($0)") },
                         isProminent: true, action: { setup.domainWithClock.map(setup.use) })
                    .disabled(!setup.canChange)
            }
            if let reason = setup.reason(at: .bar) { FaultBar(text: reason, detail: nil) }
            if let problem = changes.saveProblem {
                FaultBar(text: localized("Not saved"), detail: problem)
            }
            if changes.isMacSoundLost {
                FaultBar(text: localized("No stream carries the Mac's sound"),
                         detail: changes.sound.isRefused ? localized("The Mac's sound output didn't change") : nil,
                         button: changes.sound.state.earlierName.map { localized("Use %@", $0) },
                         action: changes.sound.takeBack)
            }
            content.frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .frame(minWidth: Self.smallestSize.width, minHeight: Self.smallestSize.height)
        .background(WindowVisibility(changed: model.setVisible))
        .background(GeometryReader { Color.clear.preference(key: WindowWidth.self, value: $0.size.width) })
        .onPreferenceChange(WindowWidth.self) { width = $0 }
        .toolbar { MainToolbar(model: model, windowWidth: width) }
        .navigationTitle("AES67 Manager")
    }

    @ViewBuilder private var content: some View {
        if model.showsFirstStart {
            FirstStartView(setup: setup, networks: setup.networks)
        } else if setup.isRestarting {
            RestartingText().font(.title2)
        } else if let problem = model.problem {
            ProblemView(problem: problem, device: device)
        } else if let data = model.data {
            switch model.tab {
            case .streams where data.streams.isEmpty && !data.canChange: noStreams
            case .streams: StreamsView(model: model, changes: changes)
            case .channels: ChannelsView(streams: data.streams) { model.select($0) }
            case .stats: StatsView(model: model, data: data)
            }
        }
    }

    private var noStreams: some View {
        VStack(spacing: 12) {
            Text("No streams").font(.title2)
            if model.needsAdministrator { AdministratorsLine() }
        }
    }
}

private struct WindowWidth: PreferenceKey {
    static let defaultValue = MainWindow.smallestSize.width
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) { value = max(value, nextValue()) }
}

private struct StreamsView: View {
    @ObservedObject var model: ManagerModel
    @ObservedObject var changes: StreamChanges

    var body: some View {
        // Under the toolbar, as the switch in it must stay in its place in every
        // tab. A NavigationSplitView moves it to the right of the sidebar.
        HSplitView {
            Sidebar(groups: model.groups, apps: model.apps, selection: selection,
                    add: model.canChange ? { changes.show($0 == .receive ? .network : .newStream) } : nil,
                    needsAdministrator: model.needsAdministrator)
                .frame(minWidth: 216, maxWidth: 360, maxHeight: .infinity)
            pane
                .frame(minWidth: 400, maxWidth: .infinity, maxHeight: .infinity)
                .layoutPriority(1)
        }
    }

    private var selection: Binding<String?> {
        Binding(get: { model.shownPane == .stream ? model.selectedStream?.id : nil }, set: { id in
            guard let id, id != model.selectedStream?.id || model.shownPane != .stream else { return }
            changes.forgetQuestions()
            model.select(id)
        })
    }

    @ViewBuilder private var pane: some View {
        switch model.shownPane {
        case .network: NetworkPane(changes: changes, search: changes.search, isAdvanced: model.isAdvanced)
        case .other: OtherStreamPane(changes: changes)
        case .newStream: NewStreamPane(changes: changes, search: changes.search)
        case .oldStreams: OldStreamsPane(changes: changes, isAdvanced: model.isAdvanced)
        case .stream:
            if let stream = model.selectedStream {
                StreamPane(stream: stream, streams: model.data?.streams ?? [],
                           lastFault: model.faults.last(of: stream.id), isAdvanced: model.isAdvanced,
                           sdp: model.selectedSDP, canChange: model.canChange, canMove: model.canMove, changes: changes,
                           search: changes.search)
                    .id(stream.id)  // another stream starts at the top
            }
        }
    }
}

private struct MainToolbar: ToolbarContent {
    @ObservedObject var model: ManagerModel
    let windowWidth: CGFloat

    /// The window's buttons, the tabs and the settings button. If the facts are
    /// wider than the rest, macOS moves them and the button into a menu.
    private static let widthOfOthers: CGFloat = 410

    var body: some ToolbarContent {
        ToolbarItem(placement: .navigation) {
            if model.data != nil && !model.showsFirstStart {
                Picker("View", selection: $model.tab) {
                    ForEach(model.tabs, id: \.self) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            }
        }
        ToolbarItem(placement: .primaryAction) { Spacer() }
        if !model.showsFirstStart {
            facts
            ToolbarItem(placement: .primaryAction) { SettingsButton() }
        }
    }

    @ToolbarContentBuilder private var facts: some ToolbarContent {
        let item = ToolbarItem(placement: .primaryAction) {
            HStack(spacing: 16) {
                if !network.isEmpty { ToolbarFact(label: localized("Network"), value: network).help(network) }
                if let clock {
                    ToolbarFact(label: localized("Clock"), value: clock.text, detail: domain, isBad: clock.isBad)
                        .fixedSize()
                }
            }
            .padding(.horizontal, 8)
            .frame(maxWidth: windowWidth - Self.widthOfOthers)
        }
        // Not in a capsule, as a button is
        #if compiler(>=6.2)
        if #available(macOS 26, *) {
            item.sharedBackgroundVisibility(.hidden)
        } else {
            item
        }
        #else
        item
        #endif
    }

    private var network: String {
        model.interfaces.joined(separator: ", ")
    }

    private var clock: ClockState? { model.data?.clockState }

    private var domain: String {
        guard model.isAdvanced, let ptp = model.data?.status?.ptp else { return "" }
        return localized(", domain %@", "\(ptp.domain)")
    }
}

extension ManagerTab {
    var title: String {
        switch self {
        case .streams: return localized("Streams")
        case .channels: return localized("Channels")
        case .stats: return localized("Stats")
        }
    }
}

private struct ToolbarFact: View {
    let label: String
    let value: String
    var detail = ""
    var isBad = false

    var body: some View {
        HStack(spacing: 4) {
            Text(label).foregroundColor(.secondary).fixedSize()
            HStack(spacing: 0) {
                if isBad { FaultText(text: value) } else { Text(value) }
                Text(detail)
            }
        }
        .lineLimit(1)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(label)
        .accessibilityValue(value + detail)
    }
}

private struct SettingsButton: View {
    var body: some View {
        if #available(macOS 14, *) {
            SettingsLink { label }.help("Settings")
        } else {
            Button { NSApp.sendAction(Selector(("showSettingsWindow:")), to: nil, from: nil) } label: { label }
                .help("Settings")
        }
    }

    private var label: some View { Label("Settings", systemImage: "slider.horizontal.3") }
}

/// A fault that isn't one stream's, over the whole window
private struct FaultBar: View {
    let text: String
    let detail: String?
    /// What the button does besides
    var hint: String?
    var button: String?
    var isProminent = false
    var action: () -> Void = {}

    var body: some View {
        VStack(spacing: 0) {
            HStack(alignment: .firstTextBaseline, spacing: 12) {
                HStack(alignment: .firstTextBaseline, spacing: 6) {
                    FaultText(text: text).fontWeight(.semibold).fixedSize(horizontal: detail != nil, vertical: true)
                    if let detail { Text(detail).fixedSize(horizontal: false, vertical: true) }
                }
                .accessibilityElement(children: .combine)
                Spacer(minLength: 0)
                if let button {
                    if let hint { Text(hint).foregroundColor(.secondary).fixedSize() }
                    if isProminent {
                        Button(button, action: action).buttonStyle(.borderedProminent).fixedSize()
                    } else {
                        Button(button, action: action).lineLimit(1)
                    }
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, button == nil ? 10 : 6)
            Divider()
        }
        .onAppear { announce([text, detail].compactMap { $0 }.joined(separator: " ")) }
        .onChange(of: detail) { if let new = $0 { announce(new) } }
    }
}

private struct ProblemView: View {
    let problem: DriverProblem
    @ObservedObject var device: DeviceControl

    var body: some View {
        VStack(spacing: 12) {
            Text(problem.title).font(.title2)
            if !problem.facts.isEmpty { FactList(facts: problem.facts) }
            if problem.action == .restartCoreAudio {
                Button("Restart Core Audio") { device.restartCoreAudio() }
                    .disabled(device.isRestarting)
                Text("Sound stops for a moment").foregroundColor(.secondary)
            }
        }
        .padding(24)
    }
}
