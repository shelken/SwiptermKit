import Foundation
import LibSwipterm

public struct ManagedDevice: Identifiable, Hashable, Sendable {
    public enum ConnectionState: String, Hashable, Sendable {
        case unavailable
        case available
        case connected
    }

    public enum AuthState: String, Hashable, Sendable {
        case unauthenticated
        case authenticated
        case manualPairingInProgress = "manual_pairing_in_progress"
    }

    public enum Transport: String, Hashable, Sendable {
        case remoted
        case proxy
        case usb
        case network
    }

    public var id: String { udid }
    public let udid: String
    public let name: String
    public let model: String?
    public let osVersion: String?
    public let connectionState: ConnectionState
    public let authState: AuthState
    public let transport: Transport?
    public let isSelf: Bool
    public let hasPairingRecord: Bool
    /// Whether the connected device offers the services of the Developer Disk Image. False while there is no tunnel.
    public let ddiServicesAvailable: Bool
    public let isWired: Bool
    public let isWireless: Bool
    public let isWirelesslyPairable: Bool
    public let rsdName: String?

    init(_ summary: DeviceSummary) {
        udid = summary.udid
        name = summary.name
        model = summary.model.isEmpty ? nil : summary.model
        osVersion = summary.osVersion.isEmpty ? nil : summary.osVersion
        connectionState = ConnectionState(rawValue: summary.connectionState) ?? .unavailable
        authState = AuthState(rawValue: summary.authState) ?? .unauthenticated
        transport = Transport(rawValue: summary.transport)
        isSelf = summary.isSelf
        hasPairingRecord = summary.hasPairingRecord
        ddiServicesAvailable = summary.ddiServicesAvailable
        isWired = summary.isWired
        isWireless = summary.isWireless
        isWirelesslyPairable = summary.isWirelesslyPairable
        rsdName = summary.rsdName.isEmpty ? nil : summary.rsdName
    }
}

public enum DeviceEvent: Sendable {
    case devicesChanged([ManagedDevice])
    case awaitingUserConsent(udid: String)
    case pairingChallenge(udid: String, lastAttemptIncorrect: Bool, throttleSeconds: Int)
    case localNetworkDenied
}

public enum BeaconingEvent: Sendable {
    case showPIN(pin: String, sendingDevice: String)
    case paired(ManagedDevice)
    case failed(String)
    case ended
}

public final class DarwinDeviceManager: @unchecked Sendable {
    public static var supportsDirectRemoted: Bool {
        hasRemotedEntitlement()
    }

    private struct BeaconSession {
        let id: UUID
        let task: Task<Void, Never>
        let fail: @Sendable (String) -> Void
    }

    private let manager: DeviceManager
    private let advertiser: HostBonjourAdvertiser
    private var browser: DeviceBonjourBrowser?
    private let lock = NSLock()
    private var subscribers: [UUID: AsyncStream<DeviceEvent>.Continuation] = [:]
    private var activeBeacon: BeaconSession?
    private var selfDialer: SelfDialerBridge?
    private var isStarted = false
    private var isClosed = false

    public init(storageDirectory: URL, hostName: String = ProcessInfo.processInfo.hostName) throws {
        manager = try newDeviceManager(storageDirectory.path, hostName)!
        advertiser = HostBonjourAdvertiser()
        advertiser.setOnError { [weak self] denied, message in
            guard let self else { return }
            if denied {
                self.emit(.localNetworkDenied)
            }
            self.failActiveBeacon(message: message)
        }
        browser = DeviceBonjourBrowser(
            onUpdate: { [weak self] service in
                self?.manager.updateBonjourDevice(service)
            },
            onRemove: { [weak self] serviceType, serviceName in
                self?.manager.removeBonjourDevice(serviceType, serviceName)
            },
            onDenied: { [weak self] in
                self?.emit(.localNetworkDenied)
            }
        )
        manager.setBonjourAdvertiser(advertiser)
        manager.setHandler(EventHandlerBridge(owner: self))
    }

    deinit {
        close()
    }

    public func start() {
        let shouldStart: Bool = lock.withLock {
            guard !isStarted, !isClosed else { return false }
            isStarted = true
            return true
        }
        guard shouldStart else { return }
        browser?.start()
        if Self.supportsDirectRemoted {
            manager.enableDirectRemoted()
        }
    }

    public func close() {
        let (activeSubscribers, beacon): ([AsyncStream<DeviceEvent>.Continuation], BeaconSession?) = lock.withLock {
            guard !isClosed else { return ([], nil) }
            isClosed = true
            isStarted = false
            let existing = Array(subscribers.values)
            subscribers.removeAll()
            let currentBeacon = activeBeacon
            activeBeacon = nil
            return (existing, currentBeacon)
        }
        beacon?.task.cancel()
        browser?.stop()
        advertiser.stopAdvertising()
        manager.close()
        for continuation in activeSubscribers {
            continuation.finish()
        }
    }

    public func serve(listenerDescriptor: Int32) throws {
        try manager.serve(listenerDescriptor)
    }

    public func setUSBMuxDialer(_ dialer: (@Sendable () throws -> Int32)?) {
        if let dialer {
            manager.setUSBMuxDialer(USBMuxDialerBridge(dialer: dialer))
        } else {
            manager.clearUSBMuxDialer()
        }
    }

    public func setDiskImageDirectory(_ url: URL?) {
        manager.setDiskImageDirectory(url?.path ?? "")
    }

    public func setDiskImageProvider(_ provider: (@Sendable (_ productType: String) async throws -> URL?)?) {
        if let provider {
            manager.setDiskImageProvider(DiskImageProviderBridge(provider: provider))
        } else {
            manager.clearDiskImageProvider()
        }
    }

    public func enableDirectRemoted() {
        manager.enableDirectRemoted()
    }

    /// The dialer returns the descriptor of `SwipDebug.openDevice()`, which the manager takes over.
    /// It is called to discover this device, and again whenever something uses it.
    public func setSelfDeviceDialer(_ dialer: (@Sendable () async throws -> Int32)?) {
        let bridge = dialer.map(SelfDialerBridge.init)
        lock.withLock { selfDialer = bridge }
        if let bridge {
            manager.setSelfDeviceDialer(bridge)
        } else {
            manager.clearSelfDeviceDialer()
        }
    }

    /// Returns once this device is in `devices`, whether it is reached through the dialer or directly.
    /// Throws the error of the dialer itself, or what failed after it.
    public func identifySelfDevice() async throws {
        do {
            try await manager.identifySelfDevice()
        } catch let error as CancellationError {
            throw error
        } catch {
            throw lock.withLock { selfDialer }?.failure ?? error
        }
    }

    public var devices: [ManagedDevice] {
        manager.listDevices().map(ManagedDevice.init)
    }

    public func events() -> AsyncStream<DeviceEvent> {
        let id = UUID()
        return AsyncStream { continuation in
            let closed: Bool = lock.withLock {
                if isClosed {
                    return true
                }
                subscribers[id] = continuation
                return false
            }
            if closed {
                continuation.finish()
                return
            }
            continuation.onTermination = { [weak self] _ in
                self?.lock.withLock {
                    _ = self?.subscribers.removeValue(forKey: id)
                }
            }
        }
    }

    public func pair(udid: String) async throws {
        try await manager.pair(udid)
    }

    public func attemptPIN(udid: String, pin: String) async throws {
        try manager.attemptPIN(udid, pin)
    }

    public func cancelPair(udid: String) async throws {
        manager.cancelPair(udid)
    }

    public func unpair(udid: String) async throws {
        try await manager.unpair(udid)
    }

    public func importPairingRecord(_ data: Data) throws -> ManagedDevice {
        try ManagedDevice(manager.importPairingRecord(data))
    }

    public func exportPairingRecord(udid: String) throws -> Data {
        try manager.exportPairingRecord(udid)
    }

    public func startBeaconing() -> AsyncStream<BeaconingEvent> {
        let manager = manager
        let id = UUID()
        return AsyncStream { continuation in
            let task = Task { [weak self] in
                let handler = BeaconingHandlerBridge(continuation: continuation)
                do {
                    try await manager.runBeaconing(handler)
                } catch is CancellationError {
                    continuation.yield(.ended)
                } catch {
                    continuation.yield(.failed(error.localizedDescription))
                }
                continuation.finish()
                self?.clearActiveBeacon(id: id)
            }
            let (closed, previous): (Bool, BeaconSession?) = lock.withLock {
                if isClosed {
                    return (true, nil)
                }
                let old = activeBeacon
                activeBeacon = BeaconSession(id: id, task: task) { message in
                    continuation.yield(.failed(message))
                    continuation.finish()
                    task.cancel()
                }
                return (false, old)
            }
            if closed {
                task.cancel()
                continuation.finish()
                return
            }
            previous?.task.cancel()
            continuation.onTermination = { [weak self] _ in
                self?.clearActiveBeacon(id: id)
                task.cancel()
            }
        }
    }

    private func clearActiveBeacon(id: UUID) {
        lock.withLock {
            if activeBeacon?.id == id {
                activeBeacon = nil
            }
        }
    }

    private func failActiveBeacon(message: String) {
        let session: BeaconSession? = lock.withLock {
            let current = activeBeacon
            activeBeacon = nil
            return current
        }
        session?.fail(message)
    }

    fileprivate func emit(_ event: DeviceEvent) {
        let active = lock.withLock { Array(subscribers.values) }
        for continuation in active {
            continuation.yield(event)
        }
    }
}

private struct EventHandlerBridge: DeviceEventHandler {
    weak var owner: DarwinDeviceManager?

    func devicesChanged() {
        guard let owner else { return }
        owner.emit(.devicesChanged(owner.devices))
    }

    func awaitingUserConsent(_ udid: String) {
        owner?.emit(.awaitingUserConsent(udid: udid))
    }

    func pairingChallenge(_ udid: String, _ lastAttemptIncorrect: Bool, _ throttleSeconds: Int32) {
        owner?.emit(.pairingChallenge(
            udid: udid,
            lastAttemptIncorrect: lastAttemptIncorrect,
            throttleSeconds: Int(throttleSeconds)
        ))
    }
}

private struct USBMuxDialerBridge: DeviceUSBMuxDialer {
    let dialer: @Sendable () throws -> Int32

    func dial() throws -> Int32 {
        try dialer()
    }
}

private final class SelfDialerBridge: DeviceSelfDialer, @unchecked Sendable {
    private let dialer: @Sendable () async throws -> Int32
    private let lock = NSLock()
    private var lastFailure: (any Error)?

    init(dialer: @escaping @Sendable () async throws -> Int32) {
        self.dialer = dialer
    }

    var failure: (any Error)? {
        lock.withLock { lastFailure }
    }

    func dial() throws -> Int32 {
        let finished = DispatchSemaphore(value: 0)
        nonisolated(unsafe) var result: Result<Int32, any Error>!
        Task.detached { [dialer] in
            do {
                result = try await .success(dialer())
            } catch {
                result = .failure(error)
            }
            finished.signal()
        }
        finished.wait()
        lock.withLock {
            lastFailure = if case let .failure(error) = result { error } else { nil }
        }
        return try result.get()
    }
}

private struct DiskImageProviderBridge: DeviceDiskImageProvider {
    let provider: @Sendable (_ productType: String) async throws -> URL?

    func resolve(_ productType: String) throws -> String {
        let finished = DispatchSemaphore(value: 0)
        nonisolated(unsafe) var result: Result<URL?, any Error>!
        Task.detached { [provider] in
            do {
                result = try await .success(provider(productType))
            } catch {
                result = .failure(error)
            }
            finished.signal()
        }
        finished.wait()
        return try result.get()?.path ?? ""
    }
}

private struct BeaconingHandlerBridge: DeviceBeaconingHandler {
    let continuation: AsyncStream<BeaconingEvent>.Continuation

    func showPIN(_ pin: String, _ sendingDevice: String) {
        continuation.yield(.showPIN(pin: pin, sendingDevice: sendingDevice))
    }

    func paired(_ device: DeviceSummary) {
        continuation.yield(.paired(ManagedDevice(device)))
    }

    func failed(_ message: String) {
        continuation.yield(.failed(message))
    }

    func ended() {
        continuation.yield(.ended)
    }
}
