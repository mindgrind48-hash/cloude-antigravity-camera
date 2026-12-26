import Foundation
import Network
import UIKit

/// Single TCP server on fixed port 5586 + Bonjour advertisement (_cloudecam._tcp).
/// Uses a SINGLE fixed-port listener with allowLocalEndpointReuse so reopening after a crash
/// immediately reconnects without stale random Bonjour ports or TIME_WAIT blocks.
final class TransportServer {
    static let portNumber: UInt16 = 5586

    var onConnect: (() -> Void)?
    var onDisconnect: (() -> Void)?
    var onControl: ((Data) -> Void)?

    private let queue = DispatchQueue(label: "cloudecam.net")
    private var connection: NWConnection?
    private let stateLock = NSLock()
    private var pendingBytes = 0
    private var _sendBudgetBytes = 400_000

    /// Max queued bytes before droppable (P) frames are discarded; scaled to the bitrate by the engine.
    var sendBudgetBytes: Int {
        get { stateLock.lock(); defer { stateLock.unlock() }; return _sendBudgetBytes }
        set { stateLock.lock(); _sendBudgetBytes = max(100_000, newValue); stateLock.unlock() }
    }

    var isConnected: Bool { stateLock.lock(); defer { stateLock.unlock() }; return connection != nil }

    private var listener: NWListener?
    private var monitor: NWPathMonitor?
    private var started = false

    func start() {
        queue.async {
            self.started = true
            self.startListener()
            let m = NWPathMonitor()
            m.pathUpdateHandler = { [weak self] _ in
                self?.queue.asyncAfter(deadline: .now() + 0.5) { self?.ensureListener() }
            }
            m.start(queue: self.queue)
            self.monitor = m
        }
    }

    private func tcpParams() -> NWParameters {
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        tcp.enableKeepalive = true
        tcp.keepaliveIdle = 2
        tcp.keepaliveInterval = 1
        tcp.keepaliveCount = 3
        let params = NWParameters(tls: nil, tcp: tcp)
        params.allowLocalEndpointReuse = true
        return params
    }

    private func startListener() {
        guard listener == nil, let port = NWEndpoint.Port(rawValue: Self.portNumber),
              let l = try? NWListener(using: tcpParams(), on: port) else { return }
        // Advertise Bonjour on the SAME fixed port 5586 so Windows never caches a dead random port!
        l.service = NWListener.Service(name: UIDevice.current.name, type: "_cloudecam._tcp")
        l.newConnectionHandler = { [weak self] c in self?.accept(c) }
        l.stateUpdateHandler = { [weak self, weak l] state in
            switch state {
            case .failed:
                l?.cancel()
                self?.queue.asyncAfter(deadline: .now() + 0.8) {
                    if self?.listener === l { self?.listener = nil }
                    self?.ensureListener()
                }
            case .cancelled:
                if self?.listener === l { self?.listener = nil }
            default:
                break
            }
        }
        l.start(queue: queue)
        listener = l
    }

    private func ensureListener() {
        guard started else { return }
        startListener()
    }

    func stop() {
        stateLock.lock()
        let c = connection
        connection = nil
        pendingBytes = 0
        stateLock.unlock()
        c?.cancel()
        queue.async {
            self.started = false
            self.monitor?.cancel(); self.monitor = nil
            self.listener?.cancel(); self.listener = nil
        }
    }

    private func accept(_ c: NWConnection) {
        stateLock.lock()
        let old = connection
        connection = c
        pendingBytes = 0
        stateLock.unlock()
        old?.cancel()
        c.stateUpdateHandler = { [weak self, weak c] state in
            guard let self, let c else { return }
            switch state {
            case .ready:
                // Guard against stale replaced connection firing ready
                self.stateLock.lock()
                let isCurrent = (self.connection === c)
                self.stateLock.unlock()
                guard isCurrent else { c.cancel(); return }
                self.onConnect?()
                self.receiveHeader(c)
            case .failed, .cancelled:
                self.drop(c)
            default: break
            }
        }
        c.start(queue: queue)
    }

    private func drop(_ c: NWConnection) {
        stateLock.lock()
        let isCurrent = connection === c
        if isCurrent { connection = nil; pendingBytes = 0 }
        stateLock.unlock()
        guard isCurrent else { return }
        c.cancel()
        onDisconnect?()
    }

    private func receiveHeader(_ c: NWConnection) {
        c.receive(minimumIncompleteLength: 8, maximumLength: 8) { [weak self] data, _, complete, error in
            guard let self else { return }
            guard let data, data.count == 8, error == nil else {
                if error != nil || complete { self.drop(c) }
                return
            }
            let bytes = [UInt8](data)
            let type = bytes[0]
            let len = Int(UInt32(bytes[4]) | UInt32(bytes[5]) << 8 | UInt32(bytes[6]) << 16 | UInt32(bytes[7]) << 24)
            if len == 0 || len > 1_000_000 {
                if len > 1_000_000 { self.drop(c); return }
                self.receiveHeader(c)
                return
            }
            c.receive(minimumIncompleteLength: len, maximumLength: len) { [weak self] payload, _, complete, error in
                guard let self else { return }
                if let payload, payload.count == len, type == PacketType.control.rawValue {
                    self.onControl?(payload)
                }
                if error != nil || complete { self.drop(c); return }
                self.receiveHeader(c)
            }
        }
    }

    @discardableResult
    func send(_ packet: Data, droppable: Bool) -> Bool {
        stateLock.lock()
        guard let c = connection else { stateLock.unlock(); return false }
        if droppable && pendingBytes > _sendBudgetBytes { stateLock.unlock(); return false }
        pendingBytes += packet.count
        stateLock.unlock()
        let n = packet.count
        c.send(content: packet, completion: .contentProcessed { [weak self, weak c] err in
            guard let self, let c else { return }
            self.stateLock.lock()
            if self.connection === c {
                self.pendingBytes = max(0, self.pendingBytes - n)
            }
            self.stateLock.unlock()
            if err != nil { self.drop(c) }
        })
        return true
    }

    static func localIPv4Addresses() -> [String] {
        var result: [String] = []
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifaddr) == 0, let first = ifaddr else { return [] }
        defer { freeifaddrs(ifaddr) }
        for ptr in sequence(first: first, next: { $0.pointee.ifa_next }) {
            let ifa = ptr.pointee
            guard let addr = ifa.ifa_addr, addr.pointee.sa_family == UInt8(AF_INET) else { continue }
            let name = String(cString: ifa.ifa_name)
            guard name.hasPrefix("en") else { continue }
            var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
            if getnameinfo(addr, socklen_t(addr.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                let ip = String(cString: host)
                if !ip.hasPrefix("169.254.") && !result.contains(ip) {
                    result.append(ip)
                }
            }
        }
        return result
    }
}
