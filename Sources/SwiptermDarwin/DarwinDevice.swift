import Foundation
import LibSwiptermDarwin

public extension DarwinRuntime {
    func openDeviceSocket() throws -> Int32 {
        try container.use { handle in
            let fd = swipterm_darwin_device_listen(handle)
            guard fd >= 0 else {
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
            return fd
        }
    }

    func connectUSBMux() throws -> Int32 {
        try container.use { handle in
            let fd = swipterm_darwin_usbmux_connect(handle)
            guard fd >= 0 else {
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
            return fd
        }
    }

    func developerDiskImageDirectory(for productType: String = "", stagingDirectory: URL) async throws -> URL? {
        let platform = Self.diskImagePlatform(for: productType)
        let guestDirectory = "/Library/Developer/DeveloperDiskImages/\(platform)_DDI/Restore"
        guard try await fileSystem.fileType(at: "\(guestDirectory)/BuildManifest.plist", followingLast: true) == .regular else {
            return nil
        }
        do {
            return try await fileSystem.hostURL(for: guestDirectory, writable: false, followingLast: true)
        } catch let error as POSIXError where error.code == .ENOTSUP {
            return try await stageDeveloperDiskImage(
                from: guestDirectory,
                to: stagingDirectory.appendingPathComponent(platform, isDirectory: true)
            )
        }
    }

    private static func diskImagePlatform(for productType: String) -> String {
        if productType.hasPrefix("AppleTV") {
            return "tvOS"
        }
        if productType.hasPrefix("Watch") {
            return "watchOS"
        }
        if productType.hasPrefix("RealityDevice") {
            return "xrOS"
        }
        if productType.hasPrefix("Mac") {
            return "macOS"
        }
        return "iOS"
    }

    private func stageDeveloperDiskImage(from guestDirectory: String, to stagingDirectory: URL) async throws -> URL {
        let manifestName = "BuildManifest.plist"
        let manifestData = try await fileSystem.contents(of: "\(guestDirectory)/\(manifestName)")
        let existingManifest = stagingDirectory.appendingPathComponent(manifestName)
        if let stagedData = try? Data(contentsOf: existingManifest), stagedData == manifestData {
            return stagingDirectory
        }
        let fm = FileManager.default
        let parent = stagingDirectory.deletingLastPathComponent()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let temporary = parent.appendingPathComponent(".ddi-staging-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: temporary, withIntermediateDirectories: true)
        do {
            try await copyGuestDirectory(from: guestDirectory, to: temporary)
            if fm.fileExists(atPath: stagingDirectory.path) {
                try fm.removeItem(at: stagingDirectory)
            }
            try fm.moveItem(at: temporary, to: stagingDirectory)
            return stagingDirectory
        } catch {
            try? fm.removeItem(at: temporary)
            throw error
        }
    }

    private func copyGuestDirectory(from guestDirectory: String, to hostDirectory: URL) async throws {
        let fm = FileManager.default
        let entries = try await fileSystem.contentsOfDirectory(at: guestDirectory)
        for entry in entries {
            let guestChild = "\(guestDirectory)/\(entry.name)"
            let hostChild = hostDirectory.appendingPathComponent(entry.name)
            switch entry.type {
            case .directory:
                try fm.createDirectory(at: hostChild, withIntermediateDirectories: true)
                try await copyGuestDirectory(from: guestChild, to: hostChild)
            case .regular:
                try await fileSystem.copyToHost(guestChild, to: hostChild)
            case .symbolicLink:
                let resolvedType = try await fileSystem.fileType(at: guestChild, followingLast: true)
                if resolvedType == .directory {
                    try fm.createDirectory(at: hostChild, withIntermediateDirectories: true)
                    try await copyGuestDirectory(from: guestChild, to: hostChild)
                } else if resolvedType == .regular {
                    try await fileSystem.copyToHost(guestChild, to: hostChild)
                }
            case .other:
                continue
            }
        }
    }
}
