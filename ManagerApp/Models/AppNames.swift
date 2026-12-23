import AppKit

/// The names of the apps that use the device, each once
struct AppsInUse: Equatable {
    var recording: [String] = []
    var playing: [String] = []
}

/// What macOS says about a process that uses the device
struct ProcessFacts: Equatable {
    /// Of its program
    var path: String?
    var userID: UInt32?
    /// As macOS names it in lists of apps. Nil for a process that isn't in them.
    var listedName: String?
    /// Has a place in the Dock
    var isInDock = false
}

/// macOS's user "nobody", -2. Only root can start a process as this user.
let nobodyUserID = UInt32(bitPattern: -2)

/// The name of the app that a process belongs to, or nil if it is part of the
/// driver or of macOS. `bundleName` gives the name of the app at a path.
func appName(_ process: ProcessFacts, bundleName: (String) -> String) -> String? {
    // The keepalive service. Anyone can run the same program as themselves.
    if process.path == "/usr/local/bin/aes67ctl" && process.userID == nobodyUserID { return nil }
    if process.isInDock, let name = process.listedName { return name }
    let parts = process.path?.split(separator: "/").map(String.init) ?? []
    // A helper is inside its app, as in Chrome
    if let end = parts.firstIndex(where: { $0.lowercased().hasSuffix(".app") }) {
        return bundleName("/" + parts[...end].joined(separator: "/"))
    }
    // Such as "Safari Graphics and Media", a helper of macOS outside the app
    if let name = process.listedName { return name }
    let systemFolders = ["/System/", "/usr/libexec/", "/usr/sbin/"]
    guard let path = process.path, !systemFolders.contains(where: path.hasPrefix) else { return nil }
    return parts.last
}

/// The names of the apps behind these processes. Not on the main thread: it
/// asks macOS and reads files.
func namesOfApps(_ users: [DeviceUser]) -> AppsInUse {
    appsInUse(users) { appName(processFacts($0), bundleName: nameOfApp) }
}

func appsInUse(_ users: [DeviceUser], name: (Int32) -> String?) -> AppsInUse {
    let named = users.map { (user: $0, name: name($0.processID)) }
    return AppsInUse(recording: sortedNames(named.filter(\.user.isRecording).compactMap(\.name)),
                     playing: sortedNames(named.filter(\.user.isPlaying).compactMap(\.name)))
}

func sortedNames(_ names: [String]) -> [String] {
    Set(names.map(singleLine)).filter { !$0.isEmpty }
        .sorted { $0.localizedStandardCompare($1) == .orderedAscending }
}

/// Also of another user's process, which has only a path and a user then
func processFacts(_ processID: Int32) -> ProcessFacts {
    var buffer = [UInt8](repeating: 0, count: 4 * Int(MAXPATHLEN))
    let length = Int(proc_pidpath(processID, &buffer, UInt32(buffer.count)))
    var info = proc_bsdshortinfo()
    let size = Int32(MemoryLayout<proc_bsdshortinfo>.size)
    let hasInfo = proc_pidinfo(processID, PROC_PIDT_SHORTBSDINFO, 0, &info, size) == size
    let app = NSRunningApplication(processIdentifier: processID)
    return ProcessFacts(path: length > 0 ? String(decoding: buffer.prefix(length), as: UTF8.self) : nil,
                        userID: hasInfo ? info.pbsi_uid : nil,
                        listedName: app?.localizedName, isInDock: app?.activationPolicy == .regular)
}

/// As the Finder has it, which can add ".app"
private func nameOfApp(at path: String) -> String {
    let url = URL(fileURLWithPath: path)
    let name = (try? url.resourceValues(forKeys: [.localizedNameKey]).localizedName) ?? url.lastPathComponent
    return name.lowercased().hasSuffix(".app") ? String(name.dropLast(4)) : name
}
