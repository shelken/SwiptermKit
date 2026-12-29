import Foundation
import SwiptermSupport

/// iOS terminates an app that it suspends while the app holds locks in the container of an App Group.
public enum DarwinSuspension {
    /// Stores the changes of all containers and releases their volumes. What programs changed through shared mappings
    /// may be stored after ``end()`` instead. What needs a volume waits until then.
    public static func begin() async {
        await VolumeAccess.shared.suspend()
    }

    /// A container whose volume was taken over in the meantime fails.
    public static func end() async {
        await VolumeAccess.shared.resume()
    }
}

final class VolumeAccess: @unchecked Sendable {
    private struct WeakRuntime {
        weak var value: DarwinRuntime?
    }

    static let shared = VolumeAccess()

    private let lock = NSLock()
    private var isSuspended = false
    private var uses = 0
    private var waitingUses: [@Sendable () -> Void] = []
    private var suspension: CheckedContinuation<Void, Never>?
    private var runtimes: [ObjectIdentifier: WeakRuntime] = [:]

    func begin() async {
        await withCheckedContinuation { continuation in
            request { continuation.resume() }
        }
    }

    func end() {
        let suspension = lock.withLock {
            uses -= 1
            guard uses == 0 else { return nil as CheckedContinuation<Void, Never>? }
            defer { self.suspension = nil }
            return self.suspension
        }
        suspension?.resume()
    }

    /// Lets a suspension take place during a use. Blocks the thread until it is over.
    func pause() {
        guard lock.withLock({ isSuspended }) else { return }
        end()
        let admission = DispatchSemaphore(value: 0)
        request { admission.signal() }
        admission.wait()
    }

    func add(_ runtime: DarwinRuntime) {
        lock.withLock { runtimes[ObjectIdentifier(runtime)] = WeakRuntime(value: runtime) }
    }

    func remove(_ runtime: DarwinRuntime) {
        _ = lock.withLock { runtimes.removeValue(forKey: ObjectIdentifier(runtime)) }
    }

    func suspend() async {
        await withCheckedContinuation { continuation in
            let isIdle = lock.withLock {
                isSuspended = true
                guard uses > 0 else { return true }
                suspension = continuation
                return false
            }
            if isIdle {
                continuation.resume()
            }
        }
        // Each one can take a second, and iOS doesn't wait for long.
        await withTaskGroup(of: Void.self) { group in
            for runtime in activeRuntimes {
                group.addTask {
                    do {
                        try await runtime.suspend()
                    } catch {
                        runtime.fail(error)
                    }
                }
            }
        }
    }

    func resume() async {
        for runtime in activeRuntimes {
            do {
                try await runtime.resume()
            } catch {
                runtime.fail(error)
            }
        }
        let admitted = lock.withLock {
            isSuspended = false
            uses += waitingUses.count
            defer { waitingUses = [] }
            return waitingUses
        }
        for admit in admitted {
            admit()
        }
    }

    private var activeRuntimes: [DarwinRuntime] {
        lock.withLock { runtimes.values.compactMap(\.value) }
    }

    private func request(_ admit: @escaping @Sendable () -> Void) {
        let isAdmitted = lock.withLock {
            guard !isSuspended else {
                waitingUses.append(admit)
                return false
            }
            uses += 1
            return true
        }
        if isAdmitted {
            admit()
        }
    }
}

/// Runs `body`, which uses a volume, while the app isn't suspended.
func withVolumeAccess<Result: Sendable>(_ body: @escaping @Sendable () throws -> Result) async throws -> Result {
    await VolumeAccess.shared.begin()
    defer { VolumeAccess.shared.end() }
    return try await blocking(body)
}
