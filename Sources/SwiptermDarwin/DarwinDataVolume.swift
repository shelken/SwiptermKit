import Foundation
import LibSwiptermDarwin
import SwiptermDarwinSystem
import SwiptermSupport

/// The writable volume of a container while no runtime uses it.
public struct DarwinDataVolume: Sendable {
    public enum Format: Sendable {
        /// A file system in a disk image, which grows with its files.
        case apfs
        /// A directory with a file for each file of the volume.
        case fakefs

        fileprivate var value: swipterm_darwin_data_format {
            switch self {
            case .apfs: SWIPTERM_DARWIN_DATA_APFS
            case .fakefs: SWIPTERM_DARWIN_DATA_FAKEFS
            }
        }
    }

    public let url: URL

    public init(url: URL) {
        self.url = url
    }

    /// Creates an empty volume at `url`.
    public static func create(at url: URL, format: Format) async throws -> DarwinDataVolume {
        try await withVolumeAccess {
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_data_create(url.path, format.value, &message)
            try checkDarwin(code, message: message)
            return DarwinDataVolume(url: url)
        }
    }

    /// Creates a volume at `url` from an archive that ``export(to:adding:progress:)`` wrote, without the added files at
    /// `excluded`. Nothing remains at `url` when it fails.
    public static func create(
        at url: URL,
        format: Format,
        importing archive: URL,
        excluding excluded: [String] = [],
        progress: @escaping @Sendable (Double) -> Void
    ) async throws -> DarwinDataVolume {
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        try await withProgress(progress, checkpoint: VolumeAccess.shared.pause) { context, report, message in
            withCStringArray(excluded) { excluded in
                swipterm_darwin_data_import(archive.path, url.path, format.value, excluded, report, context, message) == 0
            }
        }
        return DarwinDataVolume(url: url)
    }

    /// Writes the volume to a gzip-compressed tar archive that starts with `files`.
    public func export(
        to archive: URL,
        adding files: [String: Data] = [:],
        progress: @escaping @Sendable (Double) -> Void
    ) async throws {
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        try await withProgress(progress, checkpoint: VolumeAccess.shared.pause) { context, report, message in
            let contents = files.values.map { $0 as NSData }
            return withCStringArray(Array(files.keys)) { paths in
                let exported = contents.enumerated().map { index, content in
                    swipterm_darwin_export_file(path: paths[index], content: content.bytes, size: content.length)
                }
                return withExtendedLifetime(contents) {
                    swipterm_darwin_data_export(url.path, archive.path, exported, exported.count, report, context, message) == 0
                }
            }
        }
    }

    /// Converts this `fakefs` volume into a new APFS disk image at `destination`. Nothing remains at `destination` when
    /// it fails or is cancelled.
    public func convertToAPFS(
        to destination: URL,
        progress: @escaping @Sendable (Double) -> Void
    ) async throws {
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        try await withProgress(progress, checkpoint: VolumeAccess.shared.pause) { context, report, message in
            swipterm_darwin_data_convert_to_apfs(url.path, destination.path, report, context, message) == 0
        }
    }

    /// The size of all files of the volume.
    public var size: Int64 {
        get throws(POSIXError) {
            var size: Int64 = 0
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_data_size(url.path, &size, &message)
            try checkDarwin(code, message: message)
            return size
        }
    }

    func prepare(systemImage: URL) async throws {
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        try await withProgress({ _ in }, checkpoint: VolumeAccess.shared.pause) { context, report, message in
            swipterm_darwin_data_prepare(systemImage.path, url.path, report, context, message) == 0
        }
    }

    public func createUser(
        name: String,
        realName: String,
        userID: uid_t,
        groupID: gid_t,
        shell: String,
        password: String?,
        administrator: Bool,
        systemImage: URL? = nil
    ) async throws {
        guard let systemImage = systemImage ?? DarwinSystem.imageURL else {
            throw POSIXError(.ENOENT)
        }
        try await prepare(systemImage: systemImage)
        try await withVolumeAccess {
            var message: UnsafeMutablePointer<CChar>?
            let home = "Users/\(name)"
            let code = withOptionalCString(password) { password in
                swipterm_darwin_data_create_user(
                    url.path, name, realName, userID, groupID, "/" + home, shell, password, administrator, &message
                )
            }
            try checkDarwin(code, message: message)
            try checkDarwin(swipterm_darwin_data_create_home(url.path, home, userID, groupID, &message), message: message)
        }
    }
}
