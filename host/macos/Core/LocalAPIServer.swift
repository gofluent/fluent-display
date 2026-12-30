import Foundation
import Network
import os

/// Minimal local HTTP API for automation / Home Assistant (default port 47802).
/// GET /status        -> JSON: state, clients, displays, aggregate stats
/// POST /streams/stop -> stop all active streams and remove virtual displays
final class LocalAPIServer {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "API")
    private let port: UInt16
    private let queue: DispatchQueue
    private let statusProvider: () -> [String: Any]
    private let stopHandler: () -> Void
    private let configHandler: (String, [String: Any]) -> (Bool, String)
    private var listener: NWListener?

    init(port: UInt16, queue: DispatchQueue, statusProvider: @escaping () -> [String: Any], stopHandler: @escaping () -> Void, configHandler: @escaping (String, [String: Any]) -> (Bool, String)) {
        self.port = port
        self.queue = queue
        self.statusProvider = statusProvider
        self.stopHandler = stopHandler
        self.configHandler = configHandler
    }

    func start() throws {
        guard listener == nil else { return }
        guard let nwPort = NWEndpoint.Port(rawValue: port) else { return }
        let parameters = NWParameters.tcp
        let newListener = try NWListener(using: parameters, on: nwPort)
        newListener.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                self?.logger.info("Local API listening on TCP \(self?.port ?? 0)")
            case .failed(let error):
                self?.logger.warning("Local API failed: \(String(describing: error), privacy: .public)")
            default:
                break
            }
        }
        newListener.newConnectionHandler = { [weak self] connection in
            self?.handle(connection)
        }
        newListener.start(queue: queue)
        listener = newListener
    }

    func stop() {
        listener?.cancel()
        listener = nil
    }

    private func handle(_ connection: NWConnection) {
        connection.start(queue: queue)
        connection.receive(minimumIncompleteLength: 1, maximumLength: 16384) { [weak self] data, _, _, _ in
            guard let self else { connection.cancel(); return }
            guard let data, let request = String(data: data, encoding: .utf8) else {
                connection.cancel()
                return
            }
            let firstLine = request.split(separator: "\r\n").first.map(String.init) ?? ""
            let parts = firstLine.split(separator: " ")
            let method = parts.count > 0 ? String(parts[0]) : ""
            let path = parts.count > 1 ? String(parts[1]) : ""
            var statusLine = "200 OK"
            var body = "{}"
            if method == "GET" && (path == "/status" || path == "/") {
                let object = self.statusProvider()
                if let json = try? JSONSerialization.data(withJSONObject: object, options: []),
                   let text = String(data: json, encoding: .utf8) {
                    body = text
                }
            } else if method == "POST" && path == "/streams/stop" {
                self.stopHandler()
                body = "{\"ok\":true}"
            } else if method == "POST" && path.hasPrefix("/clients/") && path.hasSuffix("/config") {
                let key = String(path.dropFirst("/clients/".count).dropLast("/config".count))
                    .removingPercentEncoding ?? ""
                let parts = request.components(separatedBy: "\r\n\r\n")
                let rawBody = parts.count > 1 ? parts[1] : ""
                let message = (try? JSONSerialization.jsonObject(with: Data(rawBody.utf8), options: [])) as? [String: Any] ?? [:]
                let (ok, info) = self.configHandler(key, message)
                if ok {
                    body = "{\"ok\":true}"
                } else {
                    statusLine = "400 Bad Request"
                    body = "{\"ok\":false,\"error\":\"\(info.replacingOccurrences(of: "\"", with: "'"))\"}"
                }
            } else {
                statusLine = "404 Not Found"
                body = "{\"error\":\"not_found\"}"
            }
            let response = "HTTP/1.1 \(statusLine)\r\nContent-Type: application/json\r\nContent-Length: \(body.utf8.count)\r\nConnection: close\r\n\r\n\(body)"
            connection.send(content: response.data(using: .utf8), completion: .contentProcessed { _ in
                connection.cancel()
            })
        }
    }
}
