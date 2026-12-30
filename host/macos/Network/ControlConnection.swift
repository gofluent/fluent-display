import Foundation
import Network
import os

/// One accepted TCP control connection with length-prefixed JSON framing.
public final class ControlConnection {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "Control")
    public let id = UUID()
    private let connection: NWConnection
    private let queue: DispatchQueue
    private var receiveBuffer = Data()
    private var closed = false

    public var onMessage: (([String: Any]) -> Void)?
    public var onClose: ((Error?) -> Void)?
    public private(set) var remoteHost: String?
    public private(set) var remotePort: UInt16?

    public init(connection: NWConnection, queue: DispatchQueue) {
        self.connection = connection
        self.queue = queue
        extractRemoteEndpoint()
    }

    private func extractRemoteEndpoint() {
        if case let .hostPort(host, port) = connection.endpoint {
            remoteHost = Self.hostString(host)
            remotePort = port.rawValue
        }
    }

    static func hostString(_ host: NWEndpoint.Host) -> String {
        switch host {
        case .ipv4(let addr):
            return "\(addr)".split(separator: "%").first.map(String.init) ?? "\(addr)"
        case .ipv6(let addr):
            return "\(addr)".split(separator: "%").first.map(String.init) ?? "\(addr)"
        case .name(let name, _):
            return name
        @unknown default:
            return "\(host)"
        }
    }

    public func start() {
        connection.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            switch state {
            case .ready:
                self.logger.info("Control connection ready from \(self.remoteHost ?? "?", privacy: .public):\(self.remotePort ?? 0)")
                self.receiveNext()
            case .failed(let error):
                self.finish(error: error)
            case .cancelled:
                self.finish(error: nil)
            case .waiting(let error):
                self.logger.warning("Control connection waiting: \(String(describing: error), privacy: .public)")
                self.finish(error: error)
            default:
                break
            }
        }
        connection.start(queue: queue)
    }

    private func receiveNext() {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] data, _, isComplete, error in
            guard let self, !self.closed else { return }
            if let data, !data.isEmpty {
                self.receiveBuffer.append(data)
                do {
                    let messages = try ControlFraming.decodeFrames(from: &self.receiveBuffer)
                    for message in messages {
                        self.onMessage?(message)
                    }
                } catch {
                    self.logger.error("Control framing error: \(String(describing: error), privacy: .public)")
                    self.send(["type": "error", "code": "badProtocol", "message": "Invalid control frame"])
                    self.close()
                    return
                }
            }
            if let error {
                self.finish(error: error)
                return
            }
            if isComplete {
                self.finish(error: nil)
                return
            }
            self.receiveNext()
        }
    }

    /// Sends a raw binary frame with the same 4-byte length prefix (used for TCP video transport
    /// over a USB/ADB tunnel, where UDP forwarding is not available).
    public func sendRaw(_ payload: Data) {
        guard !closed, !payload.isEmpty, payload.count <= 65536 else { return }
        var frame = Data(capacity: 4 + payload.count)
        let length = UInt32(payload.count)
        frame.append(UInt8((length >> 24) & 0xFF))
        frame.append(UInt8((length >> 16) & 0xFF))
        frame.append(UInt8((length >> 8) & 0xFF))
        frame.append(UInt8(length & 0xFF))
        frame.append(payload)
        connection.send(content: frame, completion: .contentProcessed { [weak self] error in
            if let error {
                self?.logger.warning("Raw video send failed: \(String(describing: error), privacy: .public)")
            }
        })
    }

    public func send(_ message: [String: Any]) {
        guard !closed else { return }
        do {
            let frame = try ControlFraming.encode(message)
            connection.send(content: frame, completion: .contentProcessed { [weak self] error in
                if let error {
                    self?.logger.warning("Control send failed: \(String(describing: error), privacy: .public)")
                }
            })
        } catch {
            logger.error("Control encode failed: \(String(describing: error), privacy: .public)")
        }
    }

    public func close() {
        guard !closed else { return }
        closed = true
        connection.cancel()
        onClose?(nil)
    }

    private func finish(error: Error?) {
        guard !closed else { return }
        closed = true
        connection.cancel()
        onClose?(error)
    }
}

/// Listens for TCP control connections.
public final class ControlServer {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "Control")
    private let port: UInt16
    private let queue: DispatchQueue
    private let serviceName: String?
    private let txtRecord: [String: String]
    private var listener: NWListener?

    public var onConnection: ((ControlConnection) -> Void)?
    public var onStateChange: ((String) -> Void)?

    public init(port: UInt16, queue: DispatchQueue, serviceName: String? = nil, txtRecord: [String: String] = [:]) {
        self.port = port
        self.queue = queue
        self.serviceName = serviceName
        self.txtRecord = txtRecord
    }

    public func start() throws {
        guard listener == nil else { return }
        guard let nwPort = NWEndpoint.Port(rawValue: port) else {
            throw NSError(domain: "FluentDisplay.Control", code: 1, userInfo: [NSLocalizedDescriptionKey: "Invalid control port \(port)"])
        }
        let tcpOptions = NWProtocolTCP.Options()
        tcpOptions.noDelay = true
        tcpOptions.enableKeepalive = true
        tcpOptions.keepaliveIdle = 5
        let parameters = NWParameters(tls: nil, tcp: tcpOptions)
        let newListener = try NWListener(using: parameters, on: nwPort)
        if let serviceName {
            // Advertise Fluent Display hosts via mDNS/Bonjour so clients can discover them
            // automatically: service type _fluentdisplay._tcp, default port in SRV, metadata in TXT.
            newListener.service = NWListener.Service(
                name: serviceName,
                type: "_fluentdisplay._tcp",
                domain: nil,
                txtRecord: NWTXTRecord(txtRecord)
            )
            newListener.serviceRegistrationUpdateHandler = { [weak self] change in
                switch change {
                case .add(let endpoint):
                    self?.logger.info("Bonjour service registered: \(String(describing: endpoint), privacy: .public)")
                    self?.onStateChange?("bonjour: \(String(describing: endpoint))")
                case .remove:
                    self?.logger.info("Bonjour service unregistered")
                @unknown default:
                    break
                }
            }
        }
        newListener.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            switch state {
            case .ready:
                self.logger.info("Control server listening on TCP \(self.port) (Bonjour: \(self.serviceName ?? "off", privacy: .public))")
                self.onStateChange?("listening")
            case .failed(let error):
                self.logger.error("Control listener failed: \(String(describing: error), privacy: .public)")
                self.onStateChange?("failed: \(error.localizedDescription)")
                self.listener = nil
            case .cancelled:
                self.onStateChange?("cancelled")
            default:
                break
            }
        }
        newListener.newConnectionHandler = { [weak self] connection in
            guard let self else { return }
            let control = ControlConnection(connection: connection, queue: self.queue)
            self.onConnection?(control)
        }
        newListener.start(queue: queue)
        self.listener = newListener
    }

    public func stop() {
        listener?.cancel()
        listener = nil
    }
}
