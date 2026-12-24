import Foundation

/// The driver's own copy of aes67ctl, the only one that the app runs as root.
/// Never the one in /usr/local/bin, which Homebrew gives to a user on Intel Macs.
private let toolPath = "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl"

/// Changes the driver's settings with aes67ctl, as root. macOS asks for the
/// password, and aes67ctl restarts Core Audio. Waits for both, so call it off
/// the main thread.
func runSetup(_ arguments: [String]) -> RestartOutcome {
    if let reason = whyNotAsRoot(toolPath) { return .failed(reason) }
    do {
        let command = scriptArguments(running: setupWords(arguments), asAdministrator: true)
        return setupOutcome(try runCommand("/usr/bin/osascript", command, environment: smallEnvironment))
    } catch {
        return .failed(singleLine(error.localizedDescription))
    }
}

/// aes67ctl gets no variable but these, whatever the shell in between adds
func setupWords(_ arguments: [String], tool: String = toolPath) -> [String] {
    ["/usr/bin/env", "-i"] + smallEnvironment.map { "\($0.key)=\($0.value)" } + [tool] + arguments
}

/// What osascript gets. The script is the same for every command: the words
/// come after it, each as an argument of its own, and it quotes each one for
/// the shell. So no word is ever part of a script or of a shell line.
func scriptArguments(running words: [String], asAdministrator: Bool) -> [String] {
    let script = """
        on run theWords
            set theCommand to ""
            repeat with theWord in theWords
                set theCommand to theCommand & quoted form of (theWord as text) & " "
            end repeat
            do shell script theCommand\(asAdministrator ? " with administrator privileges" : "")
        end run
        """
    return ["-e", script] + words
}

private let longestReason = 300

/// As restartOutcome(), with aes67ctl's own reason on one line. osascript adds
/// the exit code to it: "en7 not found (1)".
func setupOutcome(_ result: CommandResult) -> RestartOutcome {
    guard case .failed(let message) = restartOutcome(result) else { return restartOutcome(result) }
    let reason = singleLine(message).replacingOccurrences(of: #" \(-?[0-9]+\)$"#, with: "", options: .regularExpression)
    return .failed(reason.count > longestReason ? reason.prefix(longestReason) + "..." : reason)
}

// MARK: - What may run as root

/// Who can change a file or a folder
struct FileFacts: Equatable {
    var mode: mode_t
    var owner: uid_t = 0
    /// An access control list lets somebody change it
    var isOpenByList = false

    var onlyRootChanges: Bool { owner == 0 && mode & (S_IWGRP | S_IWOTH) == 0 && !isOpenByList }
    func isKind(_ kind: mode_t) -> Bool { mode & S_IFMT == kind }
}

enum FileLook: Equatable {
    case found(FileFacts)
    case missing
    case failed
}

/// Why the app doesn't run this program as root, or nil. The program and every
/// folder above it must belong to root, and nobody else may change them: who
/// can change a folder can put another file there. A link is refused too.
func whyNotAsRoot(_ path: String, look: (String) -> FileLook = lookAtFile) -> String? {
    var item = path
    var kind = S_IFREG
    while true {
        switch look(item) {
        // Older drivers have no copy
        case .missing: return localized("Driver too old")
        case .failed: return localized("%@ can't be used", item)
        case .found(let facts):
            guard facts.isKind(kind), kind == S_IFDIR || facts.mode & S_IXUSR != 0 else {
                return localized("%@ can't be used", item)
            }
            guard facts.onlyRootChanges else { return localized("Not only root can change %@", item) }
        }
        guard item != "/" else { return nil }
        item = (item as NSString).deletingLastPathComponent
        kind = S_IFDIR
        guard item.hasPrefix("/") else { return localized("%@ can't be used", path) }
    }
}

/// Of a link itself, not of what it leads to
func lookAtFile(_ path: String) -> FileLook {
    var facts = stat()
    guard lstat(path, &facts) == 0 else { return errno == ENOENT || errno == ENOTDIR ? .missing : .failed }
    guard let isOpen = isOpenByList(path) else { return .failed }
    return .found(FileFacts(mode: facts.st_mode, owner: facts.st_uid, isOpenByList: isOpen))
}

/// Nil if the list can't be read
private func isOpenByList(_ path: String) -> Bool? {
    guard let list = acl_get_link_np(path, ACL_TYPE_EXTENDED) else { return errno == ENOENT ? false : nil }
    defer { acl_free(UnsafeMutableRawPointer(list)) }
    let changes = [ACL_WRITE_DATA, ACL_APPEND_DATA, ACL_DELETE, ACL_DELETE_CHILD, ACL_WRITE_ATTRIBUTES,
                   ACL_WRITE_EXTATTRIBUTES, ACL_WRITE_SECURITY, ACL_CHANGE_OWNER]
    var entry: acl_entry_t?
    var next = ACL_FIRST_ENTRY.rawValue
    while acl_get_entry(list, next, &entry) == 0, let entry {
        next = ACL_NEXT_ENTRY.rawValue
        var tag = ACL_UNDEFINED_TAG
        var permissions: acl_permset_t?
        guard acl_get_tag_type(entry, &tag) == 0, acl_get_permset(entry, &permissions) == 0,
              let permissions else { return nil }
        // The others only forbid something
        if tag == ACL_EXTENDED_ALLOW, changes.contains(where: { acl_get_perm_np(permissions, $0) != 0 }) { return true }
    }
    return false
}
