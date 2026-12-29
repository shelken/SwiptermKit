import Foundation
import LibSwiptermDarwin
import SwiptermSupport

public struct DarwinAccount: Hashable, Sendable {
    public let name: String
    public let home: String
    public let shell: String
}

public enum DarwinFileType: Hashable, Sendable {
    case regular
    case directory
    case symbolicLink
    case other

    init(mode: mode_t) {
        switch mode & S_IFMT {
        case S_IFREG: self = .regular
        case S_IFDIR: self = .directory
        case S_IFLNK: self = .symbolicLink
        default: self = .other
        }
    }

    init(direntType: UInt8) {
        switch Int32(direntType) {
        case DT_REG: self = .regular
        case DT_DIR: self = .directory
        case DT_LNK: self = .symbolicLink
        default: self = .other
        }
    }
}

public struct DarwinDirectoryEntry: Hashable, Sendable {
    public let name: String
    public let type: DarwinFileType
}

/// The files that the programs of a running container see.
public struct DarwinFileSystem: Sendable {
    private let runtime: DarwinRuntime

    init(runtime: DarwinRuntime) {
        self.runtime = runtime
    }

    /// The host file that `path` names, which need not exist as long as its directory does. Throws `EROFS` for a
    /// `writable` file where the container cannot write, and `ENOTSUP` when `path` resides in an APFS disk image.
    public func hostURL(for path: String, writable: Bool = false, followingLast: Bool = true) async throws -> URL {
        try await runtime.withContainer { container in
            var host = [CChar](repeating: 0, count: Int(PATH_MAX))
            try checkDarwin(swipterm_darwin_host_path(container, path, followingLast, writable, &host))
            return URL(fileURLWithPath: string(host), isDirectory: false)
        }
    }

    public func stat(_ path: String, followingLast: Bool = true) async throws -> Darwin.stat? {
        try await runtime.withContainer { container in
            var info = Darwin.stat()
            let code = swipterm_darwin_stat(container, path, followingLast, &info)
            if code == ENOENT {
                return nil
            }
            try checkDarwin(code)
            return info
        }
    }

    public func fileType(at path: String, followingLast: Bool = false) async throws -> DarwinFileType? {
        guard let info = try await stat(path, followingLast: followingLast) else {
            return nil
        }
        return DarwinFileType(mode: info.st_mode)
    }

    public func contents(of path: String) async throws -> Data {
        try await runtime.withContainer { container in
            var pointer: UnsafeMutableRawPointer?
            var size = 0
            try checkDarwin(swipterm_darwin_read_file(container, path, &pointer, &size))
            guard let pointer else {
                return Data()
            }
            return Data(bytesNoCopy: pointer, count: size, deallocator: .free)
        }
    }

    public func readRange(of path: String, offset: UInt64 = 0, length: Int) async throws -> Data {
        try await runtime.withContainer { container in
            var data = Data(count: max(length, 0))
            var readCount = 0
            try data.withUnsafeMutableBytes { buffer in
                try checkDarwin(swipterm_darwin_read_range(
                    container, path, offset, buffer.baseAddress, buffer.count, &readCount
                ))
            }
            data.count = readCount
            return data
        }
    }

    /// Replaces the file at `path` with one that belongs to the owner of its directory.
    public func writeFile(_ path: String, contents: Data, permissions: mode_t = 0o644) async throws {
        try await runtime.withContainer { container in
            try checkDarwin(contents.withUnsafeBytes {
                swipterm_darwin_write_file(container, path, $0.baseAddress, $0.count, permissions)
            })
        }
    }

    /// Makes a directory that belongs to the owner of the directory that contains it.
    public func createDirectory(
        _ path: String,
        permissions: mode_t = 0o755,
        withIntermediateDirectories: Bool
    ) async throws {
        try await runtime.withContainer { container in
            try checkDarwin(swipterm_darwin_make_directory(container, path, permissions, withIntermediateDirectories))
        }
    }

    public func rename(_ path: String, to target: String, flags: UInt32 = 0) async throws {
        try await runtime.withContainer { container in
            try checkDarwin(swipterm_darwin_rename(container, path, target, flags))
        }
    }

    public func remove(_ path: String, recursive: Bool = false) async throws {
        try await runtime.withContainer { container in
            try checkDarwin(swipterm_darwin_unlink(container, path, recursive))
        }
    }

    public func removeIfPresent(_ path: String, recursive: Bool = false) async throws {
        do {
            try await remove(path, recursive: recursive)
        } catch let error as POSIXError where error.code == .ENOENT {
            return
        }
    }

    public func contentsOfDirectory(at path: String) async throws -> [DarwinDirectoryEntry] {
        try await runtime.withContainer { container in
            var entries: [DarwinDirectoryEntry] = []
            try withUnsafeMutablePointer(to: &entries) { pointer in
                let code = swipterm_darwin_list_directory(container, path, pointer) { context, name, type in
                    context!.assumingMemoryBound(to: [DarwinDirectoryEntry].self).pointee.append(
                        DarwinDirectoryEntry(name: String(cString: name!), type: DarwinFileType(direntType: type))
                    )
                    return true
                }
                try checkDarwin(code)
            }
            return entries
        }
    }

    public func resolvedPath(for path: String, followingLast: Bool = true) async throws -> String {
        try await runtime.withContainer { container in
            var guest = [CChar](repeating: 0, count: Int(PATH_MAX))
            try checkDarwin(swipterm_darwin_resolve_path(container, path, followingLast, &guest))
            return string(guest)
        }
    }

    public func copyToHost(_ guestPath: String, to hostURL: URL) async throws {
        let hostPath = hostURL.path
        try await runtime.withContainer { container in
            try checkDarwin(swipterm_darwin_copy_to_host(container, guestPath, hostPath))
        }
    }

    public func copyFromHost(_ hostURL: URL, to guestPath: String, permissions: mode_t = 0o644) async throws {
        let hostPath = hostURL.path
        try await runtime.withContainer { container in
            try checkDarwin(swipterm_darwin_copy_from_host(container, hostPath, guestPath, permissions))
        }
    }

    public func account(named name: String) async throws -> DarwinAccount? {
        try await runtime.withContainer { container in
            var home = [CChar](repeating: 0, count: Int(PATH_MAX))
            var shell = [CChar](repeating: 0, count: Int(PATH_MAX))
            let code = swipterm_darwin_find_user(container, name, &home, &shell)
            if code == ENOENT {
                return nil
            }
            try checkDarwin(code)
            return DarwinAccount(name: name, home: string(home), shell: string(shell))
        }
    }
}

private func string(_ buffer: [CChar]) -> String {
    buffer.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
}
