import Foundation

/// Why the saved configuration can't be used, or why it must not be replaced.
enum ConfigurationProblem: Error, Equatable {
    case unreadable(String)
    case newerVersion(Int)
}

/// Reads and writes config.json. A file that can't be read, or that a newer
/// app wrote, is never replaced (#164).
struct ConfigurationStore {
    let url: URL
    /// Set when load() failed. The app never showed what that file holds, so
    /// saving stays refused even if someone repairs the file meanwhile.
    private var loadProblem: ConfigurationProblem?

    init(url: URL) {
        self.url = url
    }

    /// The file as it was before the last save
    var backupURL: URL { url.appendingPathExtension("bak") }

    /// The saved configuration, or nil when there is no file.
    mutating func load() throws -> DriverConfiguration? {
        loadProblem = nil
        do {
            return try read()?.config
        } catch {
            loadProblem = error as? ConfigurationProblem
            throw error
        }
    }

    /// Saves `config` and keeps the previous file as config.json.bak. Throws a
    /// ConfigurationProblem, and changes nothing, when the file on disk must stay.
    mutating func save(_ config: DriverConfiguration) throws {
        // Read it again: it may have changed since the app opened it
        let previous = try read()
        if previous != nil, let loadProblem { throw loadProblem }

        let encoder = JSONEncoder()
        encoder.outputFormatting = .prettyPrinted
        let data = try encoder.encode(config)
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                withIntermediateDirectories: true)
        try previous?.data.write(to: backupURL, options: .atomic)
        try data.write(to: url, options: .atomic)
        loadProblem = nil
    }

    /// Adds `stream` to `streams` once the longer list is saved. When the save
    /// is refused or fails it throws, and `streams` stays as it was.
    mutating func add(_ stream: StreamInfo, to streams: inout [StreamInfo]) throws {
        let longer = streams + [stream]
        try save(DriverConfiguration(longer))
        streams = longer
    }

    /// Renames the file to a free config.json.unreadable-N, so that save() can
    /// write a new one. Returns the new location.
    @discardableResult
    mutating func setAside() throws -> URL {
        var number = 1
        var target = url.appendingPathExtension("unreadable-\(number)")
        while FileManager.default.fileExists(atPath: target.path) {
            number += 1
            target = url.appendingPathExtension("unreadable-\(number)")
        }
        try FileManager.default.moveItem(at: url, to: target)
        loadProblem = nil
        return target
    }

    private struct Header: Decodable {
        var schemaVersion: Int?
    }

    private func read() throws -> (data: Data, config: DriverConfiguration)? {
        do {
            let data = try Data(contentsOf: url)
            // The version comes first: a newer file may not decode as this one
            let version = try JSONDecoder().decode(Header.self, from: data).schemaVersion ?? 1
            if version > DriverConfiguration.currentSchemaVersion {
                throw ConfigurationProblem.newerVersion(version)
            }
            return (data, try JSONDecoder().decode(DriverConfiguration.self, from: data))
        } catch CocoaError.fileReadNoSuchFile {
            return nil
        } catch let problem as ConfigurationProblem {
            throw problem
        } catch {
            throw ConfigurationProblem.unreadable("\(error)")
        }
    }
}
