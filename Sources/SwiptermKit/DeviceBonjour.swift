import Darwin
import Foundation
import LibSwipterm
import Network
import dnssd

final class DeviceBonjourBrowser: @unchecked Sendable {
    static let serviceTypes = [
        "_remotepairing._tcp",
        "_remotepairing-manual-pairing._tcp",
    ]

    private let queue = DispatchQueue(label: "io.nekohasekai.swipterm.device-bonjour")
    private let onUpdate: @Sendable (DeviceBonjourService) -> Void
    private let onRemove: @Sendable (_ serviceType: String, _ serviceName: String) -> Void
    private let onDenied: @Sendable () -> Void

    private var started = false
    private var browsers: [String: NWBrowser] = [:]
    private var readyTypes: Set<String> = []
    private var retryWorkItems: [String: DispatchWorkItem] = [:]
    private var services: [ServiceKey: ResolvedService] = [:]
    private var resolvers: [ServiceKey: BonjourServiceResolver] = [:]
    private var deniedReported = false

    private struct ServiceKey: Hashable {
        let type: String
        let name: String
    }

    private struct ResolvedService {
        var txt = NWTXTRecord()
        var port: UInt16?
        var addresses: [ResolvedAddress] = []
        var published = false
    }

    struct ResolvedAddress: Hashable {
        let formatted: String
        let rawBytes: Data
    }

    init(
        onUpdate: @escaping @Sendable (DeviceBonjourService) -> Void,
        onRemove: @escaping @Sendable (_ serviceType: String, _ serviceName: String) -> Void,
        onDenied: @escaping @Sendable () -> Void
    ) {
        self.onUpdate = onUpdate
        self.onRemove = onRemove
        self.onDenied = onDenied
    }

    func start() {
        queue.async { [self] in
            guard !started else { return }
            started = true
            deniedReported = false
            for type in Self.serviceTypes {
                startBrowser(for: type)
            }
        }
    }

    func stop() {
        queue.sync { [self] in
            guard started else { return }
            started = false
            for item in retryWorkItems.values {
                item.cancel()
            }
            retryWorkItems.removeAll()
            for browser in browsers.values {
                browser.cancel()
            }
            browsers.removeAll()
            readyTypes.removeAll()
            for resolver in resolvers.values {
                resolver.cancel()
            }
            resolvers.removeAll()
            services.removeAll()
        }
    }

    private func startBrowser(for type: String) {
        guard started else { return }
        readyTypes.remove(type)
        let browser = NWBrowser(for: .bonjourWithTXTRecord(type: type, domain: "local."), using: .tcp)
        browser.stateUpdateHandler = { [weak self, weak browser] state in
            guard let self, let browser, self.browsers[type] === browser else { return }
            self.handleState(state, for: type)
        }
        browser.browseResultsChangedHandler = { [weak self, weak browser] results, _ in
            guard let self, let browser, self.browsers[type] === browser else { return }
            var found: [String: NWTXTRecord] = [:]
            for result in results {
                guard case let .service(name, _, _, _) = result.endpoint else { continue }
                found[name] = if case let .bonjour(txt) = result.metadata { txt } else { NWTXTRecord() }
            }
            self.updateResults(found, for: type)
        }
        browsers[type] = browser
        browser.start(queue: queue)
    }

    private func handleState(_ state: NWBrowser.State, for type: String) {
        switch state {
        case .ready:
            readyTypes.insert(type)
            deniedReported = false
        case let .waiting(error):
            if isPolicyDenied(error) {
                reportDenied()
            }
        case let .failed(error):
            if isPolicyDenied(error) {
                reportDenied()
            }
            let wasReady = readyTypes.contains(type)
            cancelBrowser(for: type)
            if wasReady, started {
                scheduleRetry(for: type)
            }
        default:
            break
        }
    }

    private func isPolicyDenied(_ error: NWError) -> Bool {
        if case let .dns(code) = error, code == DNSServiceErrorType(kDNSServiceErr_PolicyDenied) {
            return true
        }
        return false
    }

    private func reportDenied() {
        guard !deniedReported else { return }
        deniedReported = true
        onDenied()
    }

    private func cancelBrowser(for type: String) {
        browsers[type]?.cancel()
        browsers[type] = nil
        readyTypes.remove(type)
        for key in Array(resolvers.keys) where key.type == type {
            resolvers[key]?.cancel()
            resolvers[key] = nil
            if services.removeValue(forKey: key)?.published == true {
                onRemove(key.type, key.name)
            }
        }
    }

    private func scheduleRetry(for type: String) {
        retryWorkItems[type]?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self, self.started else { return }
            self.retryWorkItems[type] = nil
            self.startBrowser(for: type)
        }
        retryWorkItems[type] = item
        queue.asyncAfter(deadline: .now() + 2, execute: item)
    }

    private func updateResults(_ found: [String: NWTXTRecord], for type: String) {
        for key in Array(services.keys) where key.type == type && found[key.name] == nil {
            resolvers[key]?.cancel()
            resolvers[key] = nil
            if services.removeValue(forKey: key)?.published == true {
                onRemove(key.type, key.name)
            }
        }
        for (name, txt) in found {
            let key = ServiceKey(type: type, name: name)
            services[key, default: ResolvedService()].txt = txt
            if resolvers[key] == nil {
                let resolver = BonjourServiceResolver(
                    name: name,
                    type: type,
                    queue: queue,
                    onPort: { [weak self] port in
                        guard let self, self.services[key] != nil else { return }
                        self.services[key]?.port = port
                        self.publish(key)
                    },
                    onAddresses: { [weak self] addresses in
                        guard let self, self.services[key] != nil else { return }
                        self.services[key]?.addresses = addresses
                        self.publish(key)
                    }
                )
                resolvers[key] = resolver
                resolver.start()
            } else {
                publish(key)
            }
        }
    }

    private func publish(_ key: ServiceKey) {
        guard var service = services[key], let port = service.port, port != 0 else { return }
        let local = Self.localComparableAddresses()
        let remoteAddresses = service.addresses
            .filter { !local.contains(Self.comparable($0.rawBytes)) }
            .map(\.formatted)
        if remoteAddresses.isEmpty {
            if service.published {
                service.published = false
                services[key] = service
                onRemove(key.type, key.name)
            }
            return
        }
        service.published = true
        services[key] = service
        onUpdate(DeviceBonjourService(
            serviceName: key.name,
            serviceType: key.type,
            identifier: service.txt["identifier"] ?? "",
            authTag: service.txt["authTag"] ?? "",
            name: service.txt["name"] ?? "",
            model: service.txt["model"] ?? "",
            port: port,
            wireProtocolVersion: service.txt["ver"].flatMap(Int64.init) ?? 0,
            addresses: remoteAddresses
        ))
    }

    private static func localComparableAddresses() -> Set<Data> {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0, let first = list else { return [] }
        defer { freeifaddrs(list) }
        var result: Set<Data> = []
        for entry in sequence(first: first, next: { $0.pointee.ifa_next }) {
            guard Int32(entry.pointee.ifa_flags) & IFF_UP != 0,
                  let address = entry.pointee.ifa_addr,
                  let raw = BonjourServiceResolver.rawAddressBytes(UnsafePointer(address))
            else { continue }
            result.insert(comparable(raw))
        }
        return result
    }

    private static func comparable(_ address: Data) -> Data {
        guard address.count == 16, address[0] == 0xFE, address[1] & 0xC0 == 0x80 else { return address }
        var normalized = address
        normalized[2] = 0
        normalized[3] = 0
        return normalized
    }
}

private final class BonjourServiceResolver {
    private let name: String
    private let type: String
    private let queue: DispatchQueue
    private let onPort: (UInt16) -> Void
    private let onAddresses: ([DeviceBonjourBrowser.ResolvedAddress]) -> Void

    private var cancelled = false
    private var resolveRef: DNSServiceRef?
    private var addrRef: DNSServiceRef?
    private var resolveRetryItem: DispatchWorkItem?
    private var addrRetryItem: DispatchWorkItem?
    private var currentHost: String?
    private var lastHost: String?
    private var addresses: [DeviceBonjourBrowser.ResolvedAddress] = []

    init(
        name: String,
        type: String,
        queue: DispatchQueue,
        onPort: @escaping (UInt16) -> Void,
        onAddresses: @escaping ([DeviceBonjourBrowser.ResolvedAddress]) -> Void
    ) {
        self.name = name
        self.type = type
        self.queue = queue
        self.onPort = onPort
        self.onAddresses = onAddresses
    }

    func start() {
        guard !cancelled, resolveRef == nil else { return }
        resolveRetryItem?.cancel()
        resolveRetryItem = nil
        let context = Unmanaged.passUnretained(self).toOpaque()
        var ref: DNSServiceRef?
        let error = DNSServiceResolve(
            &ref, 0, 0, name, type, "local.",
            { _, _, _, errorCode, _, hostTarget, port, _, _, context in
                guard let context else { return }
                let resolver = Unmanaged<BonjourServiceResolver>.fromOpaque(context).takeUnretainedValue()
                guard !resolver.cancelled else { return }
                guard errorCode == kDNSServiceErr_NoError, let hostTarget else {
                    resolver.scheduleResolveRetry()
                    return
                }
                resolver.lookUpAddresses(of: String(cString: hostTarget))
                resolver.onPort(UInt16(bigEndian: port))
            },
            context
        )
        guard error == kDNSServiceErr_NoError, let ref else {
            scheduleResolveRetry()
            return
        }
        resolveRef = ref
        if DNSServiceSetDispatchQueue(ref, queue) != kDNSServiceErr_NoError {
            scheduleResolveRetry()
        }
    }

    private func scheduleResolveRetry() {
        guard !cancelled else { return }
        if let resolveRef {
            DNSServiceRefDeallocate(resolveRef)
            self.resolveRef = nil
        }
        resolveRetryItem?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self, !self.cancelled else { return }
            self.resolveRetryItem = nil
            self.start()
        }
        resolveRetryItem = item
        queue.asyncAfter(deadline: .now() + 2, execute: item)
    }

    private func scheduleAddressRetry(for host: String) {
        guard !cancelled else { return }
        if let addrRef {
            DNSServiceRefDeallocate(addrRef)
            self.addrRef = nil
        }
        currentHost = nil
        addresses.removeAll()
        onAddresses([])
        addrRetryItem?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self, !self.cancelled else { return }
            self.addrRetryItem = nil
            self.lookUpAddresses(of: host)
        }
        addrRetryItem = item
        queue.asyncAfter(deadline: .now() + 2, execute: item)
    }

    private func lookUpAddresses(of host: String) {
        guard !cancelled, currentHost != host else { return }
        addrRetryItem?.cancel()
        addrRetryItem = nil
        if let addrRef {
            DNSServiceRefDeallocate(addrRef)
        }
        addrRef = nil
        currentHost = host
        lastHost = host
        addresses.removeAll()
        let context = Unmanaged.passUnretained(self).toOpaque()
        var ref: DNSServiceRef?
        let error = DNSServiceGetAddrInfo(
            &ref, 0, 0,
            DNSServiceProtocol(kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6),
            host,
            { _, flags, interfaceIndex, errorCode, _, address, _, context in
                guard let context else { return }
                let resolver = Unmanaged<BonjourServiceResolver>.fromOpaque(context).takeUnretainedValue()
                guard !resolver.cancelled else { return }
                guard errorCode == kDNSServiceErr_NoError else {
                    if let host = resolver.lastHost {
                        resolver.scheduleAddressRetry(for: host)
                    }
                    return
                }
                guard let address, let resolved = BonjourServiceResolver.parseAddress(address, interfaceIndex: interfaceIndex) else { return }
                let added = flags & DNSServiceFlags(kDNSServiceFlagsAdd) != 0
                let moreComing = flags & DNSServiceFlags(kDNSServiceFlagsMoreComing) != 0
                if added {
                    if !resolver.addresses.contains(resolved) {
                        resolver.addresses.append(resolved)
                    }
                } else {
                    resolver.addresses.removeAll { $0 == resolved }
                }
                if !moreComing {
                    resolver.onAddresses(resolver.addresses)
                }
            },
            context
        )
        guard error == kDNSServiceErr_NoError, let ref else {
            scheduleAddressRetry(for: host)
            return
        }
        addrRef = ref
        if DNSServiceSetDispatchQueue(ref, queue) != kDNSServiceErr_NoError {
            scheduleAddressRetry(for: host)
        }
    }

    static func rawAddressBytes(_ address: UnsafePointer<sockaddr>) -> Data? {
        switch Int32(address.pointee.sa_family) {
        case AF_INET:
            return address.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { ptr in
                withUnsafeBytes(of: ptr.pointee.sin_addr) { Data($0) }
            }
        case AF_INET6:
            return address.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { ptr in
                withUnsafeBytes(of: ptr.pointee.sin6_addr) { Data($0) }
            }
        default:
            return nil
        }
    }

    private static func cString(_ buffer: [CChar]) -> String {
        let bytes = buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
        return String(decoding: bytes, as: UTF8.self)
    }

    private static func parseAddress(_ address: UnsafePointer<sockaddr>, interfaceIndex: UInt32) -> DeviceBonjourBrowser.ResolvedAddress? {
        guard let raw = rawAddressBytes(address) else { return nil }
        switch Int32(address.pointee.sa_family) {
        case AF_INET:
            var addr = address.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { $0.pointee.sin_addr }
            var buffer = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
            guard inet_ntop(AF_INET, &addr, &buffer, socklen_t(buffer.count)) != nil else { return nil }
            return DeviceBonjourBrowser.ResolvedAddress(formatted: cString(buffer), rawBytes: raw)
        case AF_INET6:
            var sin6 = address.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { $0.pointee }
            let isLinkLocal = raw.count == 16 && raw[0] == 0xFE && (raw[1] & 0xC0) == 0x80
            if isLinkLocal {
                sin6.sin6_addr.__u6_addr.__u6_addr8.2 = 0
                sin6.sin6_addr.__u6_addr.__u6_addr8.3 = 0
            }
            var buffer = [CChar](repeating: 0, count: Int(INET6_ADDRSTRLEN))
            guard inet_ntop(AF_INET6, &sin6.sin6_addr, &buffer, socklen_t(buffer.count)) != nil else { return nil }
            var formatted = cString(buffer)
            if isLinkLocal {
                let scope = sin6.sin6_scope_id != 0 ? sin6.sin6_scope_id : interfaceIndex
                if scope != 0 {
                    var iface = [CChar](repeating: 0, count: Int(IF_NAMESIZE))
                    if if_indextoname(scope, &iface) != nil {
                        formatted += "%\(cString(iface))"
                    }
                }
            }
            return DeviceBonjourBrowser.ResolvedAddress(formatted: formatted, rawBytes: raw)
        default:
            return nil
        }
    }

    func cancel() {
        cancelled = true
        resolveRetryItem?.cancel()
        resolveRetryItem = nil
        addrRetryItem?.cancel()
        addrRetryItem = nil
        if let resolveRef {
            DNSServiceRefDeallocate(resolveRef)
        }
        resolveRef = nil
        if let addrRef {
            DNSServiceRefDeallocate(addrRef)
        }
        addrRef = nil
    }
}

final class HostBonjourAdvertiser: DeviceBonjourAdvertiser, @unchecked Sendable {
    private let queue = DispatchQueue(label: "io.nekohasekai.swipterm.device-advertiser")
    private var onError: (@Sendable (_ denied: Bool, _ message: String) -> Void)?
    private var reference: DNSServiceRef?

    init() {}

    deinit {
        stopAdvertising()
    }

    func setOnError(_ handler: @escaping @Sendable (_ denied: Bool, _ message: String) -> Void) {
        queue.sync {
            onError = handler
        }
    }

    func startAdvertising(_ name: String, _ serviceType: String, _ port: UInt16, _ txtRecord: Data) throws {
        var deniedHandler: (@Sendable (_ denied: Bool, _ message: String) -> Void)?
        var startError: BonjourAdvertiseError?
        queue.sync { [self] in
            releaseLocked()
            let context = Unmanaged.passUnretained(self).toOpaque()
            var ref: DNSServiceRef?
            let error = txtRecord.withUnsafeBytes { buffer in
                DNSServiceRegister(
                    &ref,
                    0,
                    0,
                    name,
                    serviceType,
                    nil,
                    nil,
                    port.bigEndian,
                    UInt16(buffer.count),
                    buffer.baseAddress,
                    { _, _, errorCode, _, _, _, context in
                        guard let context, errorCode != kDNSServiceErr_NoError else { return }
                        let advertiser = Unmanaged<HostBonjourAdvertiser>.fromOpaque(context).takeUnretainedValue()
                        let denied = errorCode == kDNSServiceErr_PolicyDenied
                        let message = denied
                            ? "Local network access is denied."
                            : "DNSServiceRegister failed: \(errorCode)"
                        advertiser.releaseLocked()
                        if let handler = advertiser.onError {
                            DispatchQueue.global().async {
                                handler(denied, message)
                            }
                        }
                    },
                    context
                )
            }
            guard error == kDNSServiceErr_NoError, let ref else {
                let denied = error == kDNSServiceErr_PolicyDenied
                let message = denied ? "Local network access is denied." : "DNSServiceRegister failed: \(error)"
                if denied {
                    deniedHandler = onError
                }
                startError = BonjourAdvertiseError(message: message)
                return
            }
            let dispatchError = DNSServiceSetDispatchQueue(ref, queue)
            if dispatchError != kDNSServiceErr_NoError {
                DNSServiceRefDeallocate(ref)
                startError = BonjourAdvertiseError(message: "DNSServiceSetDispatchQueue failed: \(dispatchError)")
                return
            }
            reference = ref
        }
        if let startError {
            deniedHandler?(true, startError.message)
            throw startError
        }
    }

    func stopAdvertising() {
        queue.sync { [self] in
            releaseLocked()
        }
    }

    private func releaseLocked() {
        if let reference {
            DNSServiceRefDeallocate(reference)
        }
        reference = nil
    }
}

private struct BonjourAdvertiseError: LocalizedError {
    let message: String
    var errorDescription: String? { message }
}
