import AppKit

/// What macOS says about a process that uses the device
struct ProcessFacts: Equatable {
    /// Of its program
    var path: String?
    /// As macOS names it in lists of apps. Nil for a process that isn't in them.
    var listedName: String?
    /// Has a place in the Dock
    var isInDock = false
    var bundleID: String?
}

/// The name of the app that a process belongs to, or nil if it is part of the
/// driver or of macOS. `openApps` has the names of the apps in the Dock, and
/// `bundleName` gives the name of the app at a path.
func appName(_ process: ProcessFacts, openApps: [String], bundleName: (String) -> String) -> String? {
    let parts = process.path?.split(separator: "/").map(String.init) ?? []
    // The keepalive service. No other command of this program plays or records.
    if parts.last == "aes67ctl" { return nil }
    if process.isInDock, let name = process.listedName { return name }
    // A helper is inside its app, as in Chrome
    if let end = parts.firstIndex(where: { $0.lowercased().hasSuffix(".app") }) {
        return bundleName("/" + parts[...end].joined(separator: "/"))
    }
    if let name = process.listedName {
        // WebKit's helpers are outside their app, and named "Safari Graphics and Media"
        guard process.bundleID?.hasPrefix("com.apple.WebKit.") == true else { return name }
        return openApps.filter { name.hasPrefix($0 + " ") }.max { $0.count < $1.count } ?? name
    }
    let systemFolders = ["/System/", "/usr/libexec/", "/usr/sbin/"]
    guard let path = process.path, !systemFolders.contains(where: path.hasPrefix) else { return nil }
    return parts.last
}

/// The names of the apps with these process IDs, each once. Not on the main
/// thread: it asks macOS and reads files.
func namesOfApps(_ processIDs: [Int32]) -> [String] {
    let openApps = NSWorkspace.shared.runningApplications
        .filter { $0.activationPolicy == .regular }.compactMap(\.localizedName)
    let names = processIDs.compactMap { appName(processFacts($0), openApps: openApps, bundleName: nameOfApp) }
    return sortedNames(names)
}

func sortedNames(_ names: [String]) -> [String] {
    Set(names.map(singleLine)).filter { !$0.isEmpty }
        .sorted { $0.localizedStandardCompare($1) == .orderedAscending }
}

/// Also of another user's process, which has only a path then
func processFacts(_ processID: Int32) -> ProcessFacts {
    var buffer = [UInt8](repeating: 0, count: 4 * Int(MAXPATHLEN))
    let length = Int(proc_pidpath(processID, &buffer, UInt32(buffer.count)))
    let app = NSRunningApplication(processIdentifier: processID)
    return ProcessFacts(path: length > 0 ? String(decoding: buffer.prefix(length), as: UTF8.self) : nil,
                        listedName: app?.localizedName, isInDock: app?.activationPolicy == .regular,
                        bundleID: app?.bundleIdentifier)
}

/// As the Finder has it, which can add ".app"
private func nameOfApp(at path: String) -> String {
    let url = URL(fileURLWithPath: path)
    let name = (try? url.resourceValues(forKeys: [.localizedNameKey]).localizedName) ?? url.lastPathComponent
    return name.lowercased().hasSuffix(".app") ? String(name.dropLast(4)) : name
}
