import Foundation

private let toolPath = "/usr/local/bin/aes67ctl"

/// Changes the driver's settings with aes67ctl, as root. macOS asks for the
/// password, and aes67ctl restarts Core Audio. Waits for both, so call it off
/// the main thread.
func runSetup(_ arguments: [String]) -> RestartOutcome {
    do {
        let command = scriptArguments(running: [toolPath] + arguments, asAdministrator: true)
        return setupOutcome(try runCommand("/usr/bin/osascript", command))
    } catch {
        return .failed(singleLine(error.localizedDescription))
    }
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
