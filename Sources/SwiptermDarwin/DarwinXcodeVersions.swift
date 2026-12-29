import Foundation
import SwiptermSupport

/// An Xcode in /Applications.
public struct DarwinXcode: Identifiable, Hashable, Sendable {
    public fileprivate(set) var path: String
    public let version: String
    public let build: String
    /// Whether the developer tools of the system are those of this Xcode.
    public let isSelected: Bool

    public var id: String { build }

    var developerDirectory: String { "\(path)/Contents/Developer" }

    fileprivate let isBeta: Bool

    fileprivate var versionedPath: String {
        "/Applications/Xcode-\(version)" + (isBeta ? "-beta" : "")
    }

    static func load(
        at path: String,
        fileSystem: DarwinFileSystem,
        selected: String? = nil
    ) async -> DarwinXcode? {
        guard let info = await Self.propertyList(at: "\(path)/Contents/Info.plist", in: fileSystem),
              info["CFBundleIdentifier"] as? String == "com.apple.dt.Xcode",
              let product = await Self.propertyList(at: "\(path)/Contents/version.plist", in: fileSystem),
              let version = product["CFBundleShortVersionString"] as? String,
              let build = product["ProductBuildVersion"] as? String
        else { return nil }
        let developer = "\(path)/Contents/Developer"
        let resolvedDeveloper = (try? await fileSystem.resolvedPath(for: developer)) ?? developer
        let isSelected = selected == resolvedDeveloper
        // licenseType is "GM" or "Beta" (Xcode 27.3 27C47, SharedFrameworks/DVTSystemPrerequisites.framework).
        let license = await Self.propertyList(at: "\(path)/Contents/Resources/LicenseInfo.plist", in: fileSystem)
        let isBeta = license?["licenseType"] as? String == "Beta"
        return DarwinXcode(
            path: path,
            version: version,
            build: build,
            isSelected: isSelected,
            isBeta: isBeta
        )
    }

    private static func propertyList(at path: String, in fileSystem: DarwinFileSystem) async -> [String: Any]? {
        guard let data = try? await fileSystem.contents(of: path) else { return nil }
        return try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any]
    }

    fileprivate static func newer(_ lhs: Self, _ rhs: Self) -> Bool {
        let order = lhs.version.compare(rhs.version, options: .numeric)
        return (order == .orderedSame ? lhs.build.compare(rhs.build, options: .numeric) : order) == .orderedDescending
    }
}

enum XcodeChange {
    case install(DarwinXcode)
    case remove(String)
}

private struct XcodeMoves {
    let fileSystem: DarwinFileSystem
    var undo: [(from: String, to: String, flags: UInt32)] = []

    mutating func move(_ path: String, to target: String, swap: Bool = false) async throws {
        let flags = UInt32(swap ? RENAME_SWAP : RENAME_EXCL)
        try await fileSystem.rename(path, to: target, flags: flags)
        undo.append((from: target, to: path, flags: flags))
    }

    mutating func addVersion(to xcode: inout DarwinXcode) async throws {
        var target = "\(xcode.versionedPath).app"
        do {
            try await move(xcode.path, to: target)
        } catch POSIXError.EEXIST {
            target = "\(xcode.versionedPath)-\(xcode.build).app"
            try await move(xcode.path, to: target)
        }
        xcode.path = target
    }
}

public extension DarwinRuntime {
    /// Returns the Xcodes in /Applications from the newest to the oldest.
    func installedXcodes() async throws -> [DarwinXcode] {
        let selected = try await selectedDeveloperDirectory()
        let entries = try await fileSystem.contentsOfDirectory(at: "/Applications")
        var xcodes: [DarwinXcode] = []
        for entry in entries where entry.type == .directory && entry.name.hasSuffix(".app") {
            if let xcode = await DarwinXcode.load(
                at: "/Applications/\(entry.name)",
                fileSystem: fileSystem,
                selected: selected
            ) {
                xcodes.append(xcode)
            }
        }
        return xcodes.sorted(by: DarwinXcode.newer)
    }

    /// Makes the developer tools of the system those of the Xcode at `path`.
    func selectXcode(at path: String) async throws {
        // The system records the license of only one Xcode, so preparing another one may have revoked this one's.
        try await prepareXcode(at: "\(path)/Contents/Developer")
        _ = try await run("/usr/bin/xcode-select", arguments: ["--switch", path], as: "root")
    }

    func usesAutomaticXcodeSelection() async throws -> Bool {
        for path in ["/var/select/developer_dir", "/var/db/xcode_select_link"] {
            if try await fileSystem.fileType(at: path, followingLast: false) != nil {
                return false
            }
        }
        return true
    }

    func selectXcodeAutomatically() async throws {
        try await updateDefaultXcode(installedXcodes())
        _ = try await run("/usr/bin/xcode-select", arguments: ["--reset"], as: "root")
    }

    private func updateDefaultXcode(
        _ installed: [DarwinXcode], manual: DarwinXcode? = nil, prepared: String? = nil
    ) async throws {
        let candidates = installed.filter { !$0.isBeta } + installed.filter(\.isBeta)
        var failure: DarwinCommandError?
        var selected = ""
        for candidate in candidates {
            do {
                if candidate.build != prepared {
                    try await prepareXcode(at: candidate.developerDirectory)
                }
                selected = candidate.developerDirectory
                break
            } catch let error as DarwinCommandError {
                if failure == nil { failure = error }
            }
        }
        if selected.isEmpty, let failure { throw failure }
        if let manual, manual.developerDirectory != selected {
            try await prepareXcode(at: manual.developerDirectory)
        }
        try await fileSystem.createDirectory("/var/select", withIntermediateDirectories: true)
        try await fileSystem.writeFile("/var/select/default_developer_dir", contents: Data(selected.utf8))
    }

    func removeXcode(at path: String) async throws {
        try await withXcodeInstallation {
            let trash = "/Applications/.Xcode.removing"
            try await fileSystem.removeIfPresent(trash, recursive: true)
            _ = try await updateXcodes(.remove(path))
            try await fileSystem.removeIfPresent(trash, recursive: true)
        }
    }

    internal func updateXcodes(_ change: XcodeChange) async throws -> String {
        var installed = try await installedXcodes()
        let manual = try await usesAutomaticXcodeSelection() ? nil : installed.first(where: \.isSelected)
        let standard = "/Applications/Xcode.app"
        var moves = XcodeMoves(fileSystem: fileSystem)
        var switched = false
        do {
            let changed: DarwinXcode
            var needsName: String?
            switch change {
            case .install(var xcode):
                if let index = installed.firstIndex(where: { $0.build == xcode.build }) {
                    let previous = installed.remove(at: index)
                    try await moves.move(xcode.path, to: previous.path, swap: true)
                    xcode.path = previous.path
                } else {
                    needsName = xcode.path
                }
                changed = xcode
                installed.append(xcode)
                installed.sort(by: DarwinXcode.newer)
            case let .remove(path):
                guard let index = installed.firstIndex(where: { $0.path == path }) else { throw POSIXError(.ENOENT) }
                changed = installed.remove(at: index)
                try await moves.move(path, to: "/Applications/.Xcode.removing")
            }

            let latest = installed.firstIndex { !$0.isBeta } ?? installed.indices.first
            for index in installed.indices where index != latest {
                let path = installed[index].path
                if path == standard || path == needsName {
                    try await moves.addVersion(to: &installed[index])
                }
            }
            if let latest, installed[latest].path != standard {
                try await moves.move(installed[latest].path, to: standard)
                installed[latest].path = standard
            }

            let current = manual.flatMap { old in installed.first { $0.build == old.build } }
            if let manual, manual.path != current?.path {
                switched = true
                let arguments = current.map { ["--switch", $0.path] } ?? ["--reset"]
                _ = try await run("/usr/bin/xcode-select", arguments: arguments, as: "root")
            }
            let incoming = installed.first { $0.build == changed.build }
            try await updateDefaultXcode(installed, manual: current, prepared: incoming?.build)
            return incoming?.path ?? changed.path
        } catch {
            for undo in moves.undo.reversed() {
                try await fileSystem.rename(undo.from, to: undo.to, flags: undo.flags)
            }
            if switched, let manual {
                _ = try await Task {
                    try await self.run("/usr/bin/xcode-select", arguments: ["--switch", manual.path], as: "root")
                }.value
            }
            throw error
        }
    }

    private func selectedDeveloperDirectory() async throws -> String? {
        let path: String
        do {
            path = try await run("/usr/bin/xcode-select", arguments: ["--print-path"], as: "root")
        } catch is DarwinCommandError {
            // Without any developer tools, there is no path to print.
            return nil
        }
        return try? await fileSystem.resolvedPath(for: path.trimmingCharacters(in: .newlines))
    }
}
