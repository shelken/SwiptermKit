import Foundation
import LibSwipterm

public struct ContainerPort: Hashable, Codable, Sendable {
    public enum TransportProtocol: String, Codable, Sendable {
        case tcp
        case udp
    }

    public let transportProtocol: TransportProtocol
    public let number: UInt16

    public init(_ transportProtocol: TransportProtocol, _ number: UInt16) {
        self.transportProtocol = transportProtocol
        self.number = number
    }
}

public struct ContainerNetworkStatus: Sendable, Equatable {
    public struct Port: Sendable, Equatable, Identifiable {
        public let id: ContainerPort
        public let isForwarded: Bool
        public let processes: [Process]
        public let bindings: [Binding]
    }

    public struct Process: Sendable, Equatable {
        public let address: String
        public let pid: Int32?
        public let name: String?
        public let isSession: Bool
    }

    public struct Binding: Sendable, Equatable {
        public enum State: Sendable, Equatable {
            case bound
            case pending
            case addressInUse
            case failed(String)
        }

        public let address: String
        public let state: State
    }

    public let ports: [Port]
}

public protocol DevicePortHandoff: Sendable {
    func setPortBindings(_ bindings: [(udp: Bool, guestPort: UInt16, hostPort: UInt16)])
    func handoffTCP(devicePort: UInt16, fileDescriptor: Int32) throws
    func addUDPRoute(
        devicePort: UInt16, guestPort: UInt16, relayAddress: String, relayPort: UInt16,
        peerAddress: String, peerPort: UInt16, localAddress: String, avoidCollision: Bool
    ) -> UInt32
    func removeUDPRoute(handle: UInt32, release: Bool)
}

/// A port that a program of a macOS container listens on. The device's kernel knows it as `devicePort`.
public struct DevicePortListener: Sendable {
    let listener: DeviceListener

    public init(
        port: ContainerPort, address: String, devicePort: UInt16, isV6Only: Bool = false, pid: Int32, name: String,
        isSession: Bool
    ) {
        listener = DeviceListener(
            udp: port.transportProtocol == .udp,
            v6Only: isV6Only,
            address: address,
            port: port.number,
            devicePort: devicePort,
            pid: pid,
            name: name,
            session: isSession
        )
    }
}

/// Makes the ports of a container available on the device.
public final class ContainerNetwork: @unchecked Sendable {
    private let mirror: PortMirror
    private let state = NSLock()
    private var handoff: (any DevicePortHandoff)?
    private var observer: (@Sendable () -> Void)?

    init(mirror: PortMirror) {
        self.mirror = mirror
        mirror.setStatusHandler(StatusHandler { [weak self] in self?.statusChanged() })
    }

    /// For a macOS container, whose ports ``setListeners(_:)`` reports.
    public convenience init() {
        self.init(mirror: newDevicePortMirror()!)
    }

    public func setListeners(_ listeners: [DevicePortListener]) {
        mirror.setListeners(listeners.map(\.listener))
    }

    public func setHandoff(_ handoff: any DevicePortHandoff) {
        mirror.setHandoffHandler(HandoffHandler(handoff: handoff))
        state.withLock {
            self.handoff = handoff
            updateBindings()
        }
    }

    public func close() {
        mirror.close()
        state.withLock {
            handoff?.setPortBindings([])
            handoff = nil
            observer = nil
        }
    }

    public var status: ContainerNetworkStatus {
        ContainerNetworkStatus(
            ports: mirror.status().map { port in
                ContainerNetworkStatus.Port(
                    id: ContainerPort(port.udp ? .udp : .tcp, port.port),
                    isForwarded: port.forwarded,
                    processes: port.processes.map { process in
                        ContainerNetworkStatus.Process(
                            address: process.address,
                            pid: process.pid == 0 ? nil : process.pid,
                            name: process.name.isEmpty ? nil : process.name,
                            isSession: process.session
                        )
                    },
                    bindings: port.bindings.map { binding in
                        let state: ContainerNetworkStatus.Binding.State = if binding.bound {
                            .bound
                        } else if binding.addressInUse {
                            .addressInUse
                        } else if !binding.error.isEmpty {
                            .failed(binding.error)
                        } else {
                            .pending
                        }
                        return ContainerNetworkStatus.Binding(address: binding.address, state: state)
                    }
                )
            }
        )
    }

    public func setForwarding(_ port: ContainerPort, enabled: Bool) {
        mirror.setForwarding(port.transportProtocol == .udp, port.number, enabled)
        state.withLock { updateBindings() }
    }

    public func observe(_ handler: @escaping @Sendable () -> Void) {
        state.withLock { observer = handler }
    }

    private func statusChanged() {
        let handler = state.withLock {
            updateBindings()
            return observer
        }
        handler?()
    }

    private func updateBindings() {
        handoff?.setPortBindings(mirror.deviceBindings().map { ($0.udp, $0.guestPort, $0.hostPort) })
    }
}

private struct StatusHandler: NetworkStatusHandler {
    let handler: @Sendable () -> Void

    func statusChanged() {
        handler()
    }
}

private struct HandoffHandler: DeviceHandoffHandler {
    let handoff: any DevicePortHandoff

    func handoffTCP(_ devicePort: UInt16, _ fd: Int32) throws {
        try handoff.handoffTCP(devicePort: devicePort, fileDescriptor: fd)
    }

    func addUDPRoute(
        _ devicePort: UInt16, _ guestPort: UInt16, _ relayAddr: String, _ relayPort: UInt16,
        _ peerAddr: String, _ peerPort: UInt16, _ localAddr: String, _ avoidCollision: Bool
    ) -> UInt32 {
        handoff.addUDPRoute(
            devicePort: devicePort,
            guestPort: guestPort,
            relayAddress: relayAddr,
            relayPort: relayPort,
            peerAddress: peerAddr,
            peerPort: peerPort,
            localAddress: localAddr,
            avoidCollision: avoidCollision
        )
    }

    func removeUDPRoute(_ handle: UInt32, _ release: Bool) {
        handoff.removeUDPRoute(handle: handle, release: release)
    }
}
