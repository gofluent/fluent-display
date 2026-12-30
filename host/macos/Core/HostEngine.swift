import Foundation
import AppKit
import ApplicationServices
import IOKit.pwr_mgt
import Darwin
import Security
import CoreGraphics
import CoreMedia
import QuartzCore
import os
import VirtualDisplay
import Capture
import VideoEncoder
import HostNetwork

public enum HostState: String, Sendable, Equatable {
    case stopped
    case listening
    case streaming
}

public struct HostStats: Sendable, Equatable {
    public var captureMs: Double = 0
    public var encodeMs: Double = 0
    public var fps: Double = 0
    public var bitrateKbps: Double = 0
    public var rttMs: Double = 0
    public var lossPercent: Double = 0
    public var jitterMs: Double = 0
    public var droppedFrames: Int = 0
    public var hardwareEncoder: Bool = false
    public var width: Int = 0
    public var height: Int = 0
    public var fpsTarget: Double = 0
    public var codec: VideoCodec = .h264
    public var connectedClients: Int = 0
    public var cpuPercent: Double = 0
    public var memoryMB: Double = 0
}

public struct ClientInfo: Sendable, Identifiable, Equatable {
    public let id: UUID
    public let name: String
    public let address: String
    public let isStreaming: Bool
}

public enum HostEvent: Sendable {
    case stateChanged(HostState)
    case clientsChanged([ClientInfo])
    case stats(HostStats)
    case virtualDisplayChanged(CGDirectDisplayID?)
    case log(String)
    case error(String)
}

/// Thread-safe per-second pipeline counters (one instance per client pipeline).
final class PipelineMetrics {
    private let lock = NSLock()
    private var captureLatencyMs = 0.0
    private var encodeLatencyMs = 0.0
    private var encodedCount = 0
    private var encodedBytes = 0
    private var capturedCount = 0
    private var lastSnapshotTime = CACurrentMediaTime()

    func recordCapture(latencyMs: Double) {
        lock.lock(); defer { lock.unlock() }
        capturedCount += 1
        guard latencyMs > 0 else { return }
        captureLatencyMs = captureLatencyMs == 0 ? latencyMs : captureLatencyMs * 0.9 + latencyMs * 0.1
    }

    func recordEncoded(durationMs: Double, bytes: Int) {
        lock.lock(); defer { lock.unlock() }
        encodedCount += 1
        encodedBytes += bytes
        encodeLatencyMs = encodeLatencyMs == 0 ? durationMs : encodeLatencyMs * 0.9 + durationMs * 0.1
    }

    func snapshot() -> (fps: Double, bitrateKbps: Double, captureMs: Double, encodeMs: Double) {
        lock.lock(); defer { lock.unlock() }
        let now = CACurrentMediaTime()
        let elapsed = max(0.001, now - lastSnapshotTime)
        let result = (
            fps: Double(encodedCount) / elapsed,
            bitrateKbps: Double(encodedBytes * 8) / 1000.0 / elapsed,
            captureMs: captureLatencyMs,
            encodeMs: encodeLatencyMs
        )
        encodedCount = 0
        encodedBytes = 0
        capturedCount = 0
        lastSnapshotTime = now
        return result
    }

    func reset() {
        lock.lock(); defer { lock.unlock() }
        captureLatencyMs = 0
        encodeLatencyMs = 0
        encodedCount = 0
        encodedBytes = 0
        capturedCount = 0
        lastSnapshotTime = CACurrentMediaTime()
    }
}

private final class ClientState {
    let id = UUID()
    let connection: ControlConnection
    var name: String = "Unknown"
    var clientId: String = ""
    var udpPort: UInt16?
    var didHello = false
    var connectedAt = Date()
    var lastMessageTime = Date()
    var feedback = ClientFeedback()
    var rttMs: Double = 0
    var isStreamingClient = false
    var videoTransportTCP = false

    init(connection: ControlConnection) {
        self.connection = connection
    }
}

/// One independent virtual display + capture + encoder + RTP stream per streaming client.
/// Each client therefore gets its own extended display on macOS (no cloning between clients).
private final class ClientPipeline {
    let clientID: UUID
    var request: StreamRequest
    let metrics = PipelineMetrics()
    var abr: AdaptiveBitrateController
    var codec: VideoCodec
    var virtualDisplay: VirtualDisplayController?
    var displayID: CGDirectDisplayID = 0
    var capture: ScreenCaptureSession?
    var encoder: VideoEncoder?
    var packetizer: RTPPacketizer?
    var sender: UDPVideoSender?
    var encodedWidth = 0
    var encodedHeight = 0
    var generation: UInt64 = 0
    var lastEncodedAt: Double = CACurrentMediaTime()
    var captureRestartFailures: Int = 0
    var origin: CGPoint = .zero
    var savedOriginTarget: CGPoint? = nil
    var restoreRetries: Int = 0
    var restoreCooldownTicks: Int = 0
    var videoTransportTCP = false
    var tcpConnection: ControlConnection?

    init(clientID: UUID, request: StreamRequest) {
        self.clientID = clientID
        self.request = request
        self.codec = request.codec
        self.abr = AdaptiveBitrateController(minKbps: request.defaultMinKbps, maxKbps: request.maxBitrateKbps, initialKbps: request.bitrateKbps)
    }
}

/// Orchestrates virtual displays, capture, encoding and networking for connected clients.
public final class HostEngine {
    public struct Configuration: Sendable {
        public var controlPort: UInt16
        public var displayName: String
        public var defaultRequest: StreamRequest
        /// Require a pairing PIN (first time) or a trusted device token (subsequent connections).
        public var pairingEnabled: Bool = true
        public var apiPort: UInt16 = 47802

        public init(controlPort: UInt16 = 47800, displayName: String = "Fluent Display", defaultRequest: StreamRequest = QualityProfile.balanced.request(), pairingEnabled: Bool = true, apiPort: UInt16 = 47802) {
            self.controlPort = controlPort
            self.displayName = displayName
            self.defaultRequest = defaultRequest
            self.pairingEnabled = pairingEnabled
            self.apiPort = apiPort
        }
    }

    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "Engine")
    private let queue = DispatchQueue(label: "app.fluentdisplay.engine", qos: .userInitiated)
    private let rtpQueue = DispatchQueue(label: "app.fluentdisplay.rtp", qos: .userInitiated)
    private let generationLock = NSLock()
    private var generationCounter: UInt64 = 0
    private var pipelineGenerations: [UUID: UInt64] = [:]

    private var configuration: Configuration
    private var listener: ControlServer?
    private var apiServer: LocalAPIServer?
    private var wakeObserver: NSObjectProtocol?
    private var sessionObservers: [NSObjectProtocol] = []
    private var activityToken: NSObjectProtocol?
    private var powerAssertion: IOPMAssertionID = 0
    private var clients: [UUID: ClientState] = [:]
    private var pipelines: [UUID: ClientPipeline] = [:]
    private var state: HostState = .stopped
    private var timer: DispatchSourceTimer?

    private var lastProcessCPUTime: Double = 0
    private var lastProcessCPUWall: Double = CACurrentMediaTime()

    /// Current host process CPU usage (%) and physical memory footprint (MB).
    private func sampleProcessResources() -> (cpuPercent: Double, memoryMB: Double) {
        var cpuSeconds = 0.0
        var ts = timespec()
        if clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0 {
            cpuSeconds = Double(ts.tv_sec) + Double(ts.tv_nsec) / 1_000_000_000.0
        }
        let now = CACurrentMediaTime()
        let wall = max(0.001, now - lastProcessCPUWall)
        var cpuPercent = 0.0
        if lastProcessCPUTime > 0 {
            cpuPercent = max(0, (cpuSeconds - lastProcessCPUTime) / wall * 100.0)
        }
        lastProcessCPUTime = cpuSeconds
        lastProcessCPUWall = now

        var memoryMB = 0.0
        var info = task_vm_info_data_t()
        var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
        let kr = withUnsafeMutablePointer(to: &info) { pointer in
            pointer.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
                task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), intPtr, &count)
            }
        }
        if kr == KERN_SUCCESS {
            memoryMB = Double(info.phys_footprint) / 1_048_576.0
        }
        return (cpuPercent, memoryMB)
    }

    private let hostName: String
    private let hostID: String
    public var onEvent: ((HostEvent) -> Void)?

    /// Shared defaults suite so the menu-bar app, the CLI and future helpers share one host
    /// identity and the same trusted-device tokens (UserDefaults.standard differs per binary).
    private static let sharedDefaults: UserDefaults = UserDefaults(suiteName: "app.fluentdisplay.host") ?? .standard

    /// 6-digit PIN shown locally on the host; clients send it once to obtain a trusted token.
    public let pairingPIN: String = String(format: "%06d", Int.random(in: 0...999999))
    private var trustedTokens: Set<String> = []
    private let trustedTokensKey = "FluentDisplayTrustedTokens"
    private let displayOriginsKey = "FluentDisplayDisplayOrigins"
    private var savedOrigins: [String: [Int]] = [:]
    private let windowSnapshotsKey = "FluentDisplayWindowSnapshots"
    private var windowSnapshots: [String: [[String: Any]]] = [:]
    private var pendingWindowRestore: Set<UUID> = []
    private var windowRestoreAttempts: [UUID: Int] = [:]
    private var lastWindowSnapshotAt: Double = 0
    private var arrangementRestorePending = false
    private var lastArrangementCaptureAt: Double = 0

    /// Returns the first Tailscale (100.64.0.0/10) IPv4 address on a utun interface, if any.
    /// Advertised in the mDNS TXT record so clients on a VPN path can fall back to it.
    private static func tailscaleAddress() -> String? {
        var addrs: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&addrs) == 0, let first = addrs else { return nil }
        defer { freeifaddrs(addrs) }
        var ptr: UnsafeMutablePointer<ifaddrs>? = first
        while let p = ptr {
            let ifa = p.pointee
            if let sa = ifa.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET) {
                let name = String(cString: ifa.ifa_name)
                if name.hasPrefix("utun") {
                    var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                    if getnameinfo(sa, socklen_t(sa.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                        let ip = String(cString: host)
                        if ip.hasPrefix("100.") { return ip }
                    }
                }
            }
            ptr = ifa.ifa_next
        }
        return nil
    }

    public init(configuration: Configuration = Configuration()) {
        self.configuration = configuration
        self.hostName = Host.current().localizedName ?? ProcessInfo.processInfo.hostName
        let shared = HostEngine.sharedDefaults
        let legacy = UserDefaults.standard
        // One-time migration from the old per-binary domain (e.g. fluent-display-cli).
        if shared.string(forKey: "FluentDisplayHostID") == nil,
           let legacyID = legacy.string(forKey: "FluentDisplayHostID") {
            shared.set(legacyID, forKey: "FluentDisplayHostID")
        }
        if shared.array(forKey: "FluentDisplayTrustedTokens") == nil,
           let legacyTokens = legacy.array(forKey: "FluentDisplayTrustedTokens") as? [String] {
            shared.set(legacyTokens, forKey: "FluentDisplayTrustedTokens")
        }
        self.hostID = shared.string(forKey: "FluentDisplayHostID") ?? {
            let id = String(UUID().uuidString.prefix(8))
            shared.set(id, forKey: "FluentDisplayHostID")
            return id
        }()
        if let saved = shared.array(forKey: trustedTokensKey) as? [String] {
            self.trustedTokens = Set(saved)
        }
        if let origins = shared.dictionary(forKey: displayOriginsKey) as? [String: [Int]] {
            self.savedOrigins = origins
        }
        if let snapshots = shared.dictionary(forKey: windowSnapshotsKey) as? [String: [[String: Any]]] {
            self.windowSnapshots = snapshots
        }
    }

    // MARK: - Accessibility (window restore)

    public static var isAccessibilityTrusted: Bool { AXIsProcessTrusted() }

    /// Prompts for Accessibility access (needed to move other apps' windows back to a recreated display).
    @discardableResult
    public static func requestAccessibilityPermission() -> Bool {
        let key = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
        return AXIsProcessTrustedWithOptions([key: true] as CFDictionary)
    }

    // MARK: - Display arrangement persistence

    private func originKey(for client: ClientState) -> String {
        client.clientId.isEmpty ? "name:\(client.name)" : "id:\(client.clientId)"
    }

    private func persistOrigin(_ origin: CGPoint, for client: ClientState) {
        let key = originKey(for: client)
        let value = [Int(origin.x.rounded()), Int(origin.y.rounded())]
        if savedOrigins[key] != value {
            savedOrigins[key] = value
            HostEngine.sharedDefaults.set(savedOrigins, forKey: displayOriginsKey)
            logger.info("Saved display origin for \(client.name, privacy: .public) [\(key, privacy: .public)]: (\(value[0]), \(value[1]))")
        }
    }

    /// Looks up a saved origin by stable device id, migrating legacy entries keyed by client name.
    private func lookupSavedOrigin(for client: ClientState) -> CGPoint? {
        let idKey = originKey(for: client)
        if let saved = savedOrigins[idKey], saved.count == 2 {
            return CGPoint(x: saved[0], y: saved[1])
        }
        let legacyKey = "name:\(client.name)"
        let bareLegacyKey = client.name
        for key in [legacyKey, bareLegacyKey] {
            if let saved = savedOrigins[key], saved.count == 2 {
                savedOrigins[idKey] = saved
                savedOrigins.removeValue(forKey: legacyKey)
                if bareLegacyKey != idKey {
                    savedOrigins.removeValue(forKey: bareLegacyKey)
                }
                HostEngine.sharedDefaults.set(savedOrigins, forKey: displayOriginsKey)
                logger.info("Migrated display origin for \(client.name, privacy: .public) to device id key")
                return CGPoint(x: saved[0], y: saved[1])
            }
        }
        return nil
    }

    @discardableResult
    private func setDisplayOrigin(_ displayID: CGDirectDisplayID, _ origin: CGPoint) -> Bool {
        var configuration: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&configuration) == .success, let configuration else { return false }
        let result = CGConfigureDisplayOrigin(configuration, displayID, Int32(origin.x.rounded()), Int32(origin.y.rounded()))
        guard result == .success else {
            CGCancelDisplayConfiguration(configuration)
            return false
        }
        return CGCompleteDisplayConfiguration(configuration, .forSession) == .success
    }

    @discardableResult
    private func setDisplayMode(_ displayID: CGDirectDisplayID, width: Int, height: Int, refreshRate: Double) -> Bool {
        guard let modes = CGDisplayCopyAllDisplayModes(displayID, nil) as? [CGDisplayMode] else { return false }
        var best: CGDisplayMode?
        for mode in modes {
            if Int(mode.width) == width && Int(mode.height) == height {
                if best == nil || abs(mode.refreshRate - refreshRate) < abs(best!.refreshRate - refreshRate) {
                    best = mode
                }
            }
        }
        guard let target = best else { return false }
        var configuration: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&configuration) == .success, let configuration else { return false }
        let result = CGConfigureDisplayWithDisplayMode(configuration, displayID, target, nil)
        guard result == .success else {
            CGCancelDisplayConfiguration(configuration)
            return false
        }
        return CGCompleteDisplayConfiguration(configuration, .forSession) == .success
    }

    private func restoreOriginIfSaved(displayID: CGDirectDisplayID, client: ClientState) {
        guard let target = lookupSavedOrigin(for: client) else {
            if let pipeline = pipelines.first(where: { $0.value.displayID == displayID })?.value {
                pipeline.origin = CGDisplayBounds(displayID).origin
            }
            return
        }
        let ok = setDisplayOrigin(displayID, target)
        let actual = CGDisplayBounds(displayID).origin
        logger.info("Restoring display origin for \(client.name, privacy: .public) [\(self.originKey(for: client), privacy: .public)]: requested (\(Int(target.x)),\(Int(target.y))) ok=\(ok) actual=(\(Int(actual.x)),\(Int(actual.y)))")
        emit(.log("Display positie voor \(client.name): (\(Int(actual.x)), \(Int(actual.y)))" + (ok ? "" : " (standaard)")))
        if let pipeline = pipelines[client.id] {
            pipeline.origin = actual
            // macOS can re-arrange displays shortly after creation; keep retrying for a few ticks.
            pipeline.savedOriginTarget = (actual == target) ? nil : target
            pipeline.restoreRetries = (actual == target) ? 0 : 8
        }
    }

    private func newToken() -> String {
        var bytes = [UInt8](repeating: 0, count: 24)
        _ = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        return bytes.map { String(format: "%02x", $0) }.joined()
    }

    private func saveTrustedTokens() {
        HostEngine.sharedDefaults.set(Array(trustedTokens), forKey: trustedTokensKey)
    }

    /// Removes all paired devices (they must pair again with the PIN).
    public func revokeAllPairedDevices() {
        queue.async { [weak self] in
            guard let self else { return }
            self.trustedTokens.removeAll()
            self.saveTrustedTokens()
            self.emit(.log("All paired devices revoked"))
        }
    }

    public var currentState: HostState {
        queue.sync { state }
    }

    public var currentConfiguration: Configuration {
        queue.sync { configuration }
    }

    public var latestStats: HostStats? {
        queue.sync { lastAggregateStats }
    }

    private var lastAggregateStats: HostStats?

    // MARK: - Lifecycle

    public func start() throws {
        try queue.sync {
            guard listener == nil else { return }
            let defaults = configuration.defaultRequest
            let txt: [String: String] = [
                "proto": "1",
                "host": hostName,
                "id": hostID,
                "ts": HostEngine.tailscaleAddress() ?? "",
                "width": String(defaults.width),
                "height": String(defaults.height),
                "fps": String(Int(defaults.fps.rounded())),
                "bitrate": String(defaults.bitrateKbps),
                "maxBitrate": String(defaults.maxBitrateKbps),
                "codecs": "h264,hevc",
            ]
            let server = ControlServer(
                port: configuration.controlPort,
                queue: queue,
                serviceName: "Fluent Display on \(hostName)",
                txtRecord: txt
            )
            server.onConnection = { [weak self] connection in
                self?.accept(connection)
            }
            server.onStateChange = { [weak self] status in
                guard let self else { return }
                self.emit(.log("Control listener: \(status)"))
            }
            try server.start()
            listener = server
            let api = LocalAPIServer(
                port: configuration.apiPort,
                queue: queue,
                statusProvider: { [weak self] in self?.statusPayload() ?? [:] },
                stopHandler: { [weak self] in self?.stopActiveStream() },
                configHandler: { [weak self] key, message in
                    guard let self else { return (false, "engine unavailable") }
                    return self.applyRemoteConfig(key: key, message: message)
                }
            )
            try? api.start()
            apiServer = api
            // Keep network + timers alive while the Mac is locked / in the background.
            activityToken = ProcessInfo.processInfo.beginActivity(
                options: [.userInitiatedAllowingIdleSystemSleep, .latencyCritical],
                reason: "Fluent Display host streaming"
            )
            let rearm: (String) -> Void = { [weak self] reason in
                guard let self else { return }
                self.queue.async {
                    for pipeline in self.pipelines.values {
                        pipeline.lastEncodedAt = 0
                        pipeline.captureRestartFailures = 0
                    }
                    self.emit(.log(reason))
                }
            }
            let workspace = NSWorkspace.shared.notificationCenter
            wakeObserver = workspace.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: nil) { [weak self] _ in
                _ = self
                rearm("System wake: capture watchdog armed")
            }
            for name in [NSWorkspace.screensDidWakeNotification, NSWorkspace.sessionDidBecomeActiveNotification] {
                let observer = workspace.addObserver(forName: name, object: nil, queue: nil) { _ in
                    rearm("Screen unlocked/awake: capture watchdog armed")
                }
                sessionObservers.append(observer)
            }
            // Screen locked / displays asleep: keep TCP/UDP connections open and virtual displays
            // intact; clients keep their last frame and resume automatically on unlock.
            for name in [NSWorkspace.screensDidSleepNotification, NSWorkspace.sessionDidResignActiveNotification] {
                let observer = workspace.addObserver(forName: name, object: nil, queue: nil) { [weak self] _ in
                    guard let self else { return }
                    self.queue.async {
                        self.emit(.log("Screen locked/asleep: keeping connections alive"))
                    }
                }
                sessionObservers.append(observer)
            }
            startTimer()
            if state == .stopped {
                state = .listening
                emit(.stateChanged(.listening))
            }
            emit(.log("Host started on TCP \(configuration.controlPort) as \(hostName)"))
        }
    }

    public func stop() {
        queue.async { [weak self] in
            self?.stopLocked()
        }
    }

    private func stopLocked() {
        for clientID in Array(pipelines.keys) {
            stopPipeline(clientID: clientID, destroyDisplay: true, notify: false)
        }
        for client in clients.values {
            client.connection.close()
        }
        clients.removeAll()
        listener?.stop()
        listener = nil
        apiServer?.stop()
        apiServer = nil
        if let wakeObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(wakeObserver)
            self.wakeObserver = nil
        }
        for observer in sessionObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(observer)
        }
        sessionObservers.removeAll()
        if let activityToken {
            ProcessInfo.processInfo.endActivity(activityToken)
            self.activityToken = nil
        }
        releasePowerAssertion()
        timer?.cancel()
        timer = nil
        state = .stopped
        emit(.stateChanged(.stopped))
        emit(.clientsChanged([]))
        emit(.log("Host stopped"))
    }

    /// Applies new default stream settings. Active client pipelines are reconfigured to match.
    public func updateDefaultRequest(_ request: StreamRequest) {
        queue.async { [weak self] in
            guard let self else { return }
            self.configuration.defaultRequest = request
            for clientID in Array(self.pipelines.keys) {
                guard let client = self.clients[clientID] else { continue }
                self.configurePipeline(for: client, request: request)
            }
        }
    }

    /// Stops all active streams from the host UI (all virtual displays are removed).
    public func stopActiveStream() {
        queue.async { [weak self] in
            guard let self else { return }
            for clientID in Array(self.pipelines.keys) {
                self.stopPipeline(clientID: clientID, destroyDisplay: true, notify: true, reason: "hostStopped")
            }
        }
    }

    // MARK: - Timer

    private func startTimer() {
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now() + 1.0, repeating: 1.0, leeway: .milliseconds(50))
        t.setEventHandler { [weak self] in self?.tick() }
        t.resume()
        timer = t
    }

    private func tick() {
        let now = Date()
        for (_, client) in clients {
            if now.timeIntervalSince(client.lastMessageTime) > 5.0 {
                logger.warning("Client \(client.name, privacy: .public) timed out")
                client.connection.close()
            }
        }

        let heartbeatTime = monotonicMilliseconds()
        for client in clients.values where client.didHello {
            client.connection.send(["type": "heartbeat", "t": heartbeatTime])
        }

        guard !pipelines.isEmpty else { return }

        // Capture watchdog: ScreenCaptureKit can silently stop delivering frames after many
        // display create/destroy cycles. If a pipeline produced no frame for 30 s, restart its
        // capture session (it also sends a fresh keyframe).
        let watchdogNow = CACurrentMediaTime()
        for (clientID, pipeline) in pipelines where pipeline.encoder != nil {
            if clientID != nil, watchdogNow - pipeline.lastEncodedAt > 30.0 {
                restartCapture(clientID: clientID)
                pipeline.lastEncodedAt = watchdogNow
            }
        }

        // Restore the complete saved display arrangement if a restore is pending; otherwise
        // remember changes the user makes in System Settings -> Displays.
        if arrangementRestorePending {
            if applySavedArrangement() {
                arrangementRestorePending = false
                for (clientID, pipeline) in pipelines where pipeline.displayID != 0 {
                    pendingWindowRestore.insert(clientID)
                    windowRestoreAttempts[clientID] = 12
                    pipeline.origin = CGDisplayBounds(pipeline.displayID).origin
                }
                emit(.log("Schermindeling hersteld uit geheugen"))
            }
        } else {
            captureArrangementIfPossible()
        }

        // Window restore (after a display has been placed back) and periodic snapshots.
        for (clientID, pipeline) in pipelines {
            guard let client = clients[clientID], pipeline.displayID != 0, !arrangementRestorePending else { continue }
            if pendingWindowRestore.contains(clientID) {
                let attempts = windowRestoreAttempts[clientID] ?? 0
                if attempts <= 0 {
                    pendingWindowRestore.remove(clientID)
                } else {
                    windowRestoreAttempts[clientID] = attempts - 1
                    let moved = restoreWindows(for: client, displayID: pipeline.displayID)
                    if moved > 0 || attempts <= 1 {
                        pendingWindowRestore.remove(clientID)
                    }
                }
            }
            snapshotWindows(for: pipeline, client: client)
        }

        let resources = sampleProcessResources()
        var aggregate = HostStats()
        aggregate.connectedClients = clients.count
        aggregate.cpuPercent = resources.cpuPercent
        aggregate.memoryMB = resources.memoryMB
        var activePipelines = 0

        for (clientID, pipeline) in pipelines {
            guard let client = clients[clientID] else { continue }
            let snapshot = pipeline.metrics.snapshot()
            let request = pipeline.request
            let feedback = client.feedback
            let rtt = feedback.rttMs > 0 ? feedback.rttMs : client.rttMs
            let hardware = pipeline.encoder?.usingHardwareEncoder ?? false

            client.connection.send([
                "type": "stats",
                "t": currentUnixMilliseconds(),
                "captureMs": snapshot.captureMs,
                "encodeMs": snapshot.encodeMs,
                "fps": snapshot.fps,
                "bitrateKbps": snapshot.bitrateKbps,
                "rttMs": rtt,
                "lossPercent": feedback.lossPercent,
                "jitterMs": feedback.jitterMs,
                "droppedFrames": feedback.droppedFrames,
                "hardwareEncoder": hardware,
                "width": pipeline.encodedWidth,
                "height": pipeline.encodedHeight,
                "fpsTarget": request.fps,
                "codec": request.codec.rawValue,
                "cpuPercent": resources.cpuPercent,
                "memoryMB": resources.memoryMB,
            ])

            activePipelines += 1
            aggregate.fps += snapshot.fps
            aggregate.bitrateKbps += snapshot.bitrateKbps
            aggregate.captureMs += snapshot.captureMs
            aggregate.encodeMs += snapshot.encodeMs
            aggregate.rttMs = max(aggregate.rttMs, rtt)
            aggregate.lossPercent = max(aggregate.lossPercent, feedback.lossPercent)
            aggregate.jitterMs = max(aggregate.jitterMs, feedback.jitterMs)
            aggregate.droppedFrames += feedback.droppedFrames
            aggregate.hardwareEncoder = aggregate.hardwareEncoder || hardware
            if activePipelines == 1 {
                aggregate.width = pipeline.encodedWidth
                aggregate.height = pipeline.encodedHeight
                aggregate.fpsTarget = request.fps
                aggregate.codec = request.codec
            }
        }
        if activePipelines > 0 {
            let n = Double(activePipelines)
            aggregate.fps /= n
            aggregate.bitrateKbps /= n
            aggregate.captureMs /= n
            aggregate.encodeMs /= n
        }
        lastAggregateStats = aggregate
        emit(.stats(aggregate))
    }

    // MARK: - Connections

    private func accept(_ connection: ControlConnection) {
        let client = ClientState(connection: connection)
        clients[client.id] = client
        connection.onMessage = { [weak self] message in
            self?.handle(message, clientID: client.id)
        }
        connection.onClose = { [weak self] error in
            if let error {
                self?.logger.info("Client connection closed with error: \(String(describing: error), privacy: .public)")
            }
            self?.removeClient(client.id)
        }
        connection.start()
    }

    private func removeClient(_ id: UUID) {
        guard let client = clients[id] else { return }
        if pipelines[id] != nil {
            stopPipeline(clientID: id, destroyDisplay: true, notify: false)
        }
        clients.removeValue(forKey: id)
        logger.info("Client removed: \(client.name, privacy: .public)")
        emit(.clientsChanged(clientInfos()))
        if clients.isEmpty && state == .streaming {
            state = .listening
            emit(.stateChanged(.listening))
        }
    }

    private func clientInfos() -> [ClientInfo] {
        clients.values.map { client in
            ClientInfo(
                id: client.id,
                name: client.name,
                address: client.connection.remoteHost ?? "?",
                isStreaming: client.isStreamingClient
            )
        }.sorted { $0.name < $1.name }
    }

    private func sendError(_ client: ClientState, code: String, message: String) {
        logger.error("Control error \(code, privacy: .public): \(message, privacy: .public)")
        client.connection.send(["type": "error", "code": code, "message": message])
    }

    private func emit(_ event: HostEvent) {
        onEvent?(event)
    }

    // MARK: - Message handling

    private func handle(_ message: [String: Any], clientID: UUID) {
        guard let client = clients[clientID] else { return }
        client.lastMessageTime = Date()
        let type = message.string("type") ?? ""
        switch type {
        case "hello":
            handleHello(message, client: client)
        case "start", "config":
            guard client.didHello else {
                sendError(client, code: "notReady", message: "Send hello first")
                return
            }
            if let protocolVersion = message.int("protocol"), type == "start", protocolVersion != 1 {
                sendError(client, code: "badProtocol", message: "Unsupported protocol version \(protocolVersion)")
                return
            }
            handleStart(message, client: client)
        case "keyframe":
            guard client.didHello else { return }
            pipelines[client.id]?.encoder?.requestKeyframe()
        case "feedback":
            guard client.didHello else { return }
            client.feedback = ClientFeedback(message: message)
            if let pipeline = pipelines[client.id], let abr = pipeline.abr as AdaptiveBitrateController? {
                if let newBitrate = abr.onFeedback(client.feedback, now: CACurrentMediaTime()), newBitrate != pipeline.request.bitrateKbps {
                    pipeline.request.bitrateKbps = newBitrate
                    pipeline.encoder?.setBitrate(kbps: newBitrate)
                    client.connection.send(["type": "bitrate", "bitrateKbps": newBitrate])
                    logger.info("Adaptive bitrate -> \(newBitrate) kbps for \(client.name, privacy: .public)")
                }
            }
        case "ping":
            var pong: [String: Any] = ["type": "pong"]
            if let id = message["id"] { pong["id"] = id }
            if let t = message["t"] { pong["t"] = t }
            client.connection.send(pong)
        case "clipboardSet":
            guard client.didHello else { return }
            if let text = message.string("text") {
                let pb = NSPasteboard.general
                pb.clearContents()
                pb.setString(text, forType: .string)
                logger.info("Clipboard set from \(client.name, privacy: .public) (\(text.count) chars)")
            }
        case "clipboardGet":
            guard client.didHello else { return }
            let text = NSPasteboard.general.string(forType: .string) ?? ""
            client.connection.send(["type": "clipboardData", "text": text])
        case "heartbeatAck":
            if let t = message.double("t") {
                let rtt = max(0, monotonicMilliseconds() - t)
                client.rttMs = client.rttMs == 0 ? rtt : client.rttMs * 0.8 + rtt * 0.2
            }
        case "stop":
            guard client.didHello else { return }
            if pipelines[client.id] != nil {
                stopPipeline(clientID: client.id, destroyDisplay: true, notify: true, reason: "clientRequest")
            } else {
                client.connection.send(["type": "stopped", "reason": "clientRequest"])
            }
        default:
            logger.debug("Ignoring unknown control message type \(type, privacy: .public)")
        }
    }

    private func handleHello(_ message: [String: Any], client: ClientState) {
        let protocolVersion = message.int("protocol") ?? 0
        guard protocolVersion == 1 else {
            sendError(client, code: "badProtocol", message: "Protocol version 1 required")
            client.connection.close()
            return
        }
        var issuedToken: String? = nil
        if configuration.pairingEnabled {
            let token = message.string("token") ?? ""
            let pin = message.string("pairingPin") ?? ""
            var authorized = !token.isEmpty && trustedTokens.contains(token)
            if !authorized && !pin.isEmpty && pin == pairingPIN {
                let newToken = newToken()
                trustedTokens.insert(newToken)
                saveTrustedTokens()
                issuedToken = newToken
                authorized = true
            }
            guard authorized else {
                sendError(client, code: "pairingRequired", message: "Pairing PIN required (shown on the Mac host)")
                client.connection.close()
                return
            }
        }
        client.name = message.string("clientName") ?? "Client"
        client.clientId = message.string("clientId") ?? ""
        if let port = message.int("udpPort"), port > 0, port <= 65535 {
            client.udpPort = UInt16(port)
        }
        client.didHello = true
        if let transport = message.string("videoTransport")?.lowercased() {
            client.videoTransportTCP = (transport == "tcp")
        }
        var supported: [String] = []
        if VideoEncoder.isHardwareEncoderAvailable(for: .h264) { supported.append("h264") }
        if VideoEncoder.isHardwareEncoderAvailable(for: .hevc) { supported.append("hevc") }
        let defaults = configuration.defaultRequest
        var welcome: [String: Any] = [
            "type": "welcome",
            "protocol": 1,
            "hostName": hostName,
            "hostId": hostID,
            "supportedCodecs": supported,
            "defaultWidth": defaults.width,
            "defaultHeight": defaults.height,
            "defaultFps": defaults.fps,
            "defaultBitrateKbps": defaults.bitrateKbps,
            "maxBitrateKbps": defaults.maxBitrateKbps,
            "paired": true,
        ]
        if let issuedToken {
            welcome["token"] = issuedToken
            logger.info("Paired new client \(client.name, privacy: .public) (token issued)")
        }
        client.connection.send(welcome)
        logger.info("Client hello: \(client.name, privacy: .public) id=\(client.clientId, privacy: .public) from \(client.connection.remoteHost ?? "?", privacy: .public) udp=\(client.udpPort ?? 0)")
        emit(.clientsChanged(clientInfos()))
    }

    private func handleStart(_ message: [String: Any], client: ClientState) {
        if let port = message.int("udpPort"), port > 0, port <= 65535 {
            client.udpPort = UInt16(port)
        }
        guard client.udpPort != nil || client.videoTransportTCP else {
            sendError(client, code: "invalidConfig", message: "udpPort is required in hello or start (not needed for videoTransport=tcp)")
            return
        }
        // Every client gets its own virtual display and stream (independent extended display).
        let base = pipelines[client.id]?.request ?? configuration.defaultRequest
        let request = base.merging(message: message)
        configurePipeline(for: client, request: request)
    }

    // MARK: - Pipeline management

    private func configurePipeline(for client: ClientState, request: StreamRequest) {
        guard let remoteHost = client.connection.remoteHost,
              (client.udpPort != nil || client.videoTransportTCP) else {
            sendError(client, code: "invalidConfig", message: "Missing client UDP endpoint")
            return
        }
        let udpPort = client.udpPort ?? 0
        guard request.width >= 640, request.width <= 3840, request.height >= 360, request.height <= 2160,
              request.fps >= 24, request.fps <= 120,
              request.bitrateKbps >= 500, request.maxBitrateKbps >= request.bitrateKbps else {
            sendError(client, code: "invalidConfig", message: "Invalid stream parameters")
            return
        }
        guard VideoEncoder.isHardwareEncoderAvailable(for: request.codec) else {
            sendError(client, code: "unsupportedCodec", message: "No hardware encoder for \(request.codec.rawValue)")
            return
        }

        if let existing = pipelines[client.id], existing.encoder != nil {
            if existing.request.displaySignature == request.displaySignature {
                applyBitrateChange(pipeline: existing, client: client, request: request)
                return
            }
            // Resolution/fps/codec changed for this client: restart its pipeline only.
            stopPipeline(clientID: client.id, destroyDisplay: true, notify: false)
        } else if pipelines[client.id] != nil {
            stopPipeline(clientID: client.id, destroyDisplay: true, notify: false)
        }

        let pipeline = ClientPipeline(clientID: client.id, request: request)
        pipelines[client.id] = pipeline
        let generation = newGeneration(for: client.id)
        pipeline.generation = generation

        let displayName = "\(configuration.displayName) (\(client.name.prefix(28)))"
        let display = VirtualDisplayController(
            configuration: VirtualDisplayConfiguration(
                width: request.width, height: request.height, refreshRate: request.fps,
                hiDPI: request.hiDPI, name: displayName
            ),
            queue: queue
        )
        pipeline.virtualDisplay = display
        let clientID = client.id

        do {
            let displayID = try display.create()
            pipeline.displayID = displayID
            pipeline.origin = CGDisplayBounds(displayID).origin
            // Restore the complete saved arrangement (virtual displays + built-in/others) in one
            // configuration if we have any saved layout for this/other devices.
            let hasSavedLayout = savedOrigins[originKey(for: client)] != nil || savedOrigins[client.name] != nil || savedOrigins.keys.contains { $0.hasPrefix("display:") }
            if hasSavedLayout {
                arrangementRestorePending = true
                if applySavedArrangement() {
                    arrangementRestorePending = false
                    pendingWindowRestore.insert(clientID)
                    windowRestoreAttempts[clientID] = 12
                    emit(.log("Schermindeling hersteld uit geheugen"))
                } else {
                    emit(.log("Schermindeling wordt hersteld…"))
                }
            } else {
                pendingWindowRestore.insert(clientID)
                windowRestoreAttempts[clientID] = 12
            }
            // Moving a freshly created virtual display can make macOS re-apply a previous mode;
            // make sure the requested resolution is actually active before sizing capture/encoder.
            if let mode = FDVirtualDisplayHandle.currentMode(forDisplayID: displayID),
               let pw = mode["pixelWidth"]?.intValue, let ph = mode["pixelHeight"]?.intValue,
               (pw != request.width || ph != request.height) {
                let fixed = setDisplayMode(displayID, width: request.width, height: request.height, refreshRate: request.fps)
                emit(.log("Display mode for \(client.name): requested \(request.width)x\(request.height), was \(pw)x\(ph), mode-fix=\(fixed)"))
            }
            pipeline.origin = CGDisplayBounds(displayID).origin
            emit(.virtualDisplayChanged(firstActiveDisplayID()))

            var captureWidth = request.width
            var captureHeight = request.height
            if let mode = FDVirtualDisplayHandle.currentMode(forDisplayID: displayID),
               let pixelWidth = mode["pixelWidth"]?.intValue, pixelWidth > 0,
               let pixelHeight = mode["pixelHeight"]?.intValue, pixelHeight > 0 {
                captureWidth = pixelWidth
                captureHeight = pixelHeight
            }
            captureWidth = max(2, captureWidth & ~1)
            captureHeight = max(2, captureHeight & ~1)
            pipeline.encodedWidth = captureWidth
            pipeline.encodedHeight = captureHeight

            let encoderConfiguration = EncoderConfiguration(
                width: captureWidth, height: captureHeight, fps: request.fps,
                bitrateKbps: request.bitrateKbps, codec: request.codec
            )
            let newEncoder = VideoEncoder(configuration: encoderConfiguration, onFrame: { [weak self] unit in
                self?.handleEncodedFrame(unit, clientID: clientID, generation: generation)
            }, onError: { [weak self] error in
                guard let self else { return }
                self.logger.error("Encoder error: \(String(describing: error), privacy: .public)")
            })
            try newEncoder.start()
            pipeline.encoder = newEncoder

            let captureSession = ScreenCaptureSession(configuration: ScreenCaptureConfiguration(
                displayID: displayID, width: captureWidth, height: captureHeight,
                fps: request.fps, showCursor: request.showCursor
            ))
            pipeline.capture = captureSession

            pipeline.videoTransportTCP = client.videoTransportTCP
            pipeline.tcpConnection = client.connection
            if !client.videoTransportTCP {
                let videoSender = UDPVideoSender()
                try videoSender.connect(host: remoteHost, port: udpPort)
                pipeline.sender = videoSender
            }

            let ssrc = UInt32.random(in: 1...UInt32.max)
            pipeline.packetizer = RTPPacketizer(ssrc: ssrc)
            pipeline.metrics.reset()

            captureSession.onFrame = { [weak self] frame in
                guard let self, self.isCurrentGeneration(generation, for: clientID),
                      let pipeline = self.pipelines[clientID] else { return }
                pipeline.metrics.recordCapture(latencyMs: frame.captureLatencyMs)
                pipeline.encoder?.encode(
                    pixelBuffer: frame.pixelBuffer,
                    presentationTime: frame.presentationTime,
                    captureLatencyMs: frame.captureLatencyMs
                )
            }
            captureSession.onError = { [weak self] error in
                guard let self else { return }
                self.queue.async {
                    guard self.isCurrentGeneration(generation, for: clientID), let pipeline = self.pipelines[clientID] else { return }
                    pipeline.captureRestartFailures += 1
                    if pipeline.captureRestartFailures > 5 {
                        if let c = self.clients[clientID] {
                            self.sendError(c, code: "internalError", message: "Capture stopped: \(error.localizedDescription)")
                        }
                        self.stopPipeline(clientID: clientID, destroyDisplay: true, notify: true, reason: "captureError")
                    } else {
                        self.emit(.log("Capture error (\(error.localizedDescription)); automatic retry \(pipeline.captureRestartFailures)/5"))
                        self.restartCapture(clientID: clientID)
                    }
                }
            }

            try startCaptureBlocking(captureSession)

            client.isStreamingClient = true
            client.feedback = ClientFeedback()
            acquirePowerAssertionIfNeeded()
            state = .streaming
            emit(.stateChanged(.streaming))
            emit(.clientsChanged(clientInfos()))
            sendStreaming(client, request: request, pipeline: pipeline)
            newEncoder.requestKeyframe()
            emit(.log("Streaming \(captureWidth)x\(captureHeight)@\(request.fps) \(request.codec.displayName) to \(client.name) (\(remoteHost):\(udpPort)) on display \(displayID) '\(displayName)'"))
        } catch {
            let code: String
            if let captureError = error as? ScreenCaptureError {
                if case .permissionDenied = captureError {
                    code = "capturePermissionDenied"
                } else {
                    code = "internalError"
                }
            } else if error is VirtualDisplayError {
                code = "virtualDisplayUnavailable"
            } else {
                code = "internalError"
            }
            logger.error("Pipeline start failed for \(client.name, privacy: .public): \(String(describing: error), privacy: .public)")
            stopPipeline(clientID: client.id, destroyDisplay: true, notify: false)
            client.isStreamingClient = false
            sendError(client, code: code, message: error.localizedDescription)
            emit(.error(error.localizedDescription))
            if pipelines.isEmpty && state == .streaming {
                state = .listening
                emit(.stateChanged(.listening))
            }
        }
    }

    private func applyBitrateChange(pipeline: ClientPipeline, client: ClientState, request: StreamRequest) {
        let previousBitrate = pipeline.request.bitrateKbps
        pipeline.request = request
        pipeline.abr.setRange(minKbps: request.defaultMinKbps, maxKbps: request.maxBitrateKbps, currentKbps: request.bitrateKbps)
        if request.bitrateKbps != previousBitrate {
            pipeline.encoder?.setBitrate(kbps: request.bitrateKbps)
            client.connection.send(["type": "bitrate", "bitrateKbps": request.bitrateKbps])
        }
        sendStreaming(client, request: request, pipeline: pipeline)
        logger.info("Stream reconfigured (bitrate only) for \(client.name, privacy: .public): \(request.bitrateKbps) kbps max \(request.maxBitrateKbps)")
    }

    private func sendStreaming(_ client: ClientState, request: StreamRequest, pipeline: ClientPipeline) {
        guard let packetizer = pipeline.packetizer else { return }
        client.connection.send([
            "type": "streaming",
            "width": request.width,
            "height": request.height,
            "encodedWidth": pipeline.encodedWidth,
            "encodedHeight": pipeline.encodedHeight,
            "fps": request.fps,
            "fpsTarget": request.fps,
            "codec": request.codec.rawValue,
            "bitrateKbps": request.bitrateKbps,
            "maxBitrateKbps": request.maxBitrateKbps,
            "ssrc": Int(packetizer.ssrcValue),
            "udpPort": Int(client.udpPort ?? 0),
            "displayID": Int(pipeline.displayID),
        ])
    }

    private func startCaptureBlocking(_ capture: ScreenCaptureSession) throws {
        final class ErrorBox { var error: Error? }
        let box = ErrorBox()
        let semaphore = DispatchSemaphore(value: 0)
        Task.detached(priority: .userInitiated) {
            do {
                try await capture.start()
            } catch {
                box.error = error
            }
            semaphore.signal()
        }
        if semaphore.wait(timeout: .now() + 15) == .timedOut {
            throw ScreenCaptureError.startFailed("Timed out waiting for ScreenCaptureKit to start")
        }
        if let error = box.error {
            throw error
        }
    }

    // MARK: - Generation tracking (per client pipeline)

    private func newGeneration(for clientID: UUID) -> UInt64 {
        generationLock.lock()
        generationCounter &+= 1
        let value = generationCounter
        pipelineGenerations[clientID] = value
        generationLock.unlock()
        return value
    }

    private func bumpGeneration(for clientID: UUID) {
        generationLock.lock()
        generationCounter &+= 1
        pipelineGenerations[clientID] = generationCounter
        generationLock.unlock()
    }

    private func isCurrentGeneration(_ value: UInt64, for clientID: UUID) -> Bool {
        generationLock.lock(); defer { generationLock.unlock() }
        return pipelineGenerations[clientID] == value
    }

    private func handleEncodedFrame(_ unit: EncodedAccessUnit, clientID: UUID, generation: UInt64) {
        guard isCurrentGeneration(generation, for: clientID) else { return }
        guard let pipeline = pipelines[clientID] else { return }
        pipeline.metrics.recordEncoded(durationMs: unit.encodeDurationMs, bytes: unit.byteCount)
        pipeline.lastEncodedAt = CACurrentMediaTime()
        rtpQueue.async { [weak self] in
            guard let self, self.isCurrentGeneration(generation, for: clientID),
                  let pipeline = self.pipelines[clientID],
                  let packetizer = pipeline.packetizer else { return }
            let timestamp = RTPPacketizer.rtpTimestamp(for: unit.presentationTime)
            let packets = packetizer.packetize(accessUnit: unit, codec: pipeline.codec, rtpTimestamp: timestamp)
            if pipeline.videoTransportTCP {
                guard let connection = pipeline.tcpConnection else { return }
                for packet in packets {
                    connection.sendRaw(packet)
                }
            } else {
                pipeline.sender?.send(packets)
            }
        }
    }

    private func acquirePowerAssertionIfNeeded() {
        guard !pipelines.isEmpty, powerAssertion == 0 else { return }
        var assertion: IOPMAssertionID = 0
        let result = IOPMAssertionCreateWithName(
            kIOPMAssertPreventUserIdleSystemSleep as CFString,
            IOPMAssertionLevel(kIOPMAssertionLevelOn),
            "Fluent Display is streaming" as CFString,
            &assertion
        )
        if result == kIOReturnSuccess {
            powerAssertion = assertion
            logger.info("Power assertion active: Mac stays awake while streaming")
        }
    }

    private func releasePowerAssertion() {
        guard powerAssertion != 0 else { return }
        IOPMAssertionRelease(powerAssertion)
        powerAssertion = 0
        logger.info("Power assertion released")
    }

    private func restartCapture(clientID: UUID) {
        guard let pipeline = pipelines[clientID], let client = clients[clientID],
              pipeline.displayID != 0, pipeline.encodedWidth > 0 else { return }
        pipeline.capture?.onFrame = nil
        pipeline.capture?.onError = nil
        let oldCapture = pipeline.capture
        pipeline.capture = nil
        if let oldCapture {
            Task.detached(priority: .utility) { await oldCapture.stop() }
        }
        let displayID = pipeline.displayID
        let generation = pipeline.generation
        let newCapture = ScreenCaptureSession(configuration: ScreenCaptureConfiguration(
            displayID: displayID,
            width: pipeline.encodedWidth,
            height: pipeline.encodedHeight,
            fps: pipeline.request.fps,
            showCursor: pipeline.request.showCursor
        ))
        pipeline.capture = newCapture
        newCapture.onFrame = { [weak self] frame in
            guard let self, self.isCurrentGeneration(generation, for: clientID),
                  let p = self.pipelines[clientID] else { return }
            p.metrics.recordCapture(latencyMs: frame.captureLatencyMs)
            p.encoder?.encode(pixelBuffer: frame.pixelBuffer, presentationTime: frame.presentationTime, captureLatencyMs: frame.captureLatencyMs)
        }
        newCapture.onError = { [weak self] error in
            guard let self else { return }
            self.queue.async {
                guard self.isCurrentGeneration(generation, for: clientID), let p = self.pipelines[clientID] else { return }
                p.captureRestartFailures += 1
                if p.captureRestartFailures > 5 {
                    if let c = self.clients[clientID] {
                        self.sendError(c, code: "internalError", message: "Capture stopped: \(error.localizedDescription)")
                    }
                    self.stopPipeline(clientID: clientID, destroyDisplay: true, notify: true, reason: "captureError")
                } else {
                    self.restartCapture(clientID: clientID)
                }
            }
        }
        do {
            try startCaptureBlocking(newCapture)
            pipeline.captureRestartFailures = 0
            pipeline.encoder?.requestKeyframe()
            pipeline.lastEncodedAt = CACurrentMediaTime()
            logger.info("Capture watchdog: restarted capture for \(client.name, privacy: .public) on display \(displayID)")
            emit(.log("Capture watchdog: capture opnieuw gestart voor \(client.name)"))
        } catch {
            logger.error("Capture watchdog restart failed: \(String(describing: error), privacy: .public)")
        }
    }

    /// Applies a per-client stream config (resolution/fps/codec/bitrate), e.g. from the UI or
    /// POST /clients/<name-or-id>/config. Runs on the engine queue.
    private func applyRemoteConfig(key: String, message: [String: Any]) -> (Bool, String) {
        let target = key.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !target.isEmpty else { return (false, "missing client identifier") }
        guard let client = clients.values.first(where: {
            $0.didHello && ($0.clientId == target ||
                $0.name.caseInsensitiveCompare(target) == .orderedSame ||
                $0.id.uuidString.lowercased().hasPrefix(target.lowercased()))
        }) else { return (false, "client not found") }
        guard pipelines[client.id] != nil else { return (false, "client is not streaming") }
        let base = pipelines[client.id]?.request ?? configuration.defaultRequest
        let request = base.merging(message: message)
        configurePipeline(for: client, request: request)
        return (true, "ok")
    }

    /// Public helper for the menu-bar UI: change a connected client's stream settings.
    public func setClientConfig(identifier: String, message: [String: Any]) {
        queue.async { [weak self] in
            _ = self?.applyRemoteConfig(key: identifier, message: message)
        }
    }

    /// Records on-screen windows (position/size/owner) that live on a client's virtual display,
    /// so they can be moved back after the display is recreated (requires Accessibility access).
    private func snapshotWindows(for pipeline: ClientPipeline, client: ClientState, force: Bool = false) {
        guard pipeline.displayID != 0, !arrangementRestorePending else { return }
        let now = CACurrentMediaTime()
        if !force && now - lastWindowSnapshotAt < 2.0 { return }
        if force || now - lastWindowSnapshotAt >= 2.0 { lastWindowSnapshotAt = now }
        let displayBounds = CGDisplayBounds(pipeline.displayID)
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else { return }
        let myPID = Int(getpid())
        var entries: [[String: Any]] = []
        for w in list {
            guard let layer = w[kCGWindowLayer as String] as? Int, layer == 0 else { continue }
            guard let pid = w[kCGWindowOwnerPID as String] as? Int, pid != myPID else { continue }
            guard let b = w[kCGWindowBounds as String] as? [String: Any],
                  let x = b["X"] as? Double, let y = b["Y"] as? Double,
                  let width = b["Width"] as? Double, let height = b["Height"] as? Double else { continue }
            guard width >= 80, height >= 80 else { continue }
            let rect = CGRect(x: x, y: y, width: width, height: height)
            // Consider the window part of this display when its center lies on it.
            let center = CGPoint(x: rect.midX, y: rect.midY)
            guard displayBounds.contains(center) else { continue }
            let owner = w[kCGWindowOwnerName as String] as? String ?? ""
            let title = w[kCGWindowName as String] as? String ?? ""
            entries.append([
                "pid": pid, "owner": owner, "title": title,
                "x": x, "y": y, "w": width, "h": height,
            ])
        }
        entries.sort { ($0["owner"] as? String ?? "") < ($1["owner"] as? String ?? "") }
        let key = originKey(for: client)
        let newData = try? JSONSerialization.data(withJSONObject: entries, options: [])
        let oldData = windowSnapshots[key].flatMap { try? JSONSerialization.data(withJSONObject: $0, options: []) }
        if newData != oldData {
            windowSnapshots[key] = entries
            HostEngine.sharedDefaults.set(windowSnapshots, forKey: windowSnapshotsKey)
        }
    }

    private func axMoveWindow(pid: Int, title: String, target: CGRect) -> Bool {
        let app = AXUIElementCreateApplication(pid_t(pid))
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, kAXWindowsAttribute as CFString, &value) == .success,
              let windows = value as? [AXUIElement] else { return false }
        for window in windows {
            var titleValue: CFTypeRef?
            AXUIElementCopyAttributeValue(window, kAXTitleAttribute as CFString, &titleValue)
            let windowTitle = titleValue as? String ?? ""
            let matches = title.isEmpty ? windowTitle.isEmpty : windowTitle == title
            if !matches { continue }
            var size = CGSize(width: target.width, height: target.height)
            if let sizeValue = AXValueCreate(.cgSize, &size) {
                AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sizeValue)
            }
            var position = CGPoint(x: target.origin.x, y: target.origin.y)
            if let posValue = AXValueCreate(.cgPoint, &position) {
                AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, posValue)
            }
            return true
        }
        return false
    }

    @discardableResult
    private func restoreWindows(for client: ClientState, displayID: CGDirectDisplayID) -> Int {
        guard AXIsProcessTrusted() else { return 0 }
        let key = originKey(for: client)
        guard let snapshots = windowSnapshots[key], !snapshots.isEmpty else { return 0 }
        let displayBounds = CGDisplayBounds(displayID)
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else { return 0 }
        var moved = 0
        for snap in snapshots {
            guard let pid = snap["pid"] as? Int, let title = snap["title"] as? String,
                  let x = snap["x"] as? Double, let y = snap["y"] as? Double,
                  let width = snap["w"] as? Double, let height = snap["h"] as? Double else { continue }
            let target = CGRect(x: x, y: y, width: width, height: height)
            // Only move windows that exist and are not already at the saved spot.
            var current: CGRect?
            for w in list {
                guard let wpid = w[kCGWindowOwnerPID as String] as? Int, wpid == pid,
                      let wt = w[kCGWindowName as String] as? String, wt == title,
                      let b = w[kCGWindowBounds as String] as? [String: Any],
                      let bx = b["X"] as? Double, let by = b["Y"] as? Double,
                      let bw = b["Width"] as? Double, let bh = b["Height"] as? Double else { continue }
                current = CGRect(x: bx, y: by, width: bw, height: bh)
                break
            }
            guard let cur = current else { continue }
            if abs(cur.origin.x - target.origin.x) < 2 && abs(cur.origin.y - target.origin.y) < 2 { continue }
            if axMoveWindow(pid: pid, title: title, target: target) {
                moved += 1
            }
        }
        if moved > 0 {
            logger.info("Restored \(moved) window(s) to display \(displayID) for \(client.name, privacy: .public)")
            emit(.log("Vensters teruggezet naar \(client.name): \(moved)"))
        }
        _ = displayBounds
        return moved
    }

    // MARK: - Full display arrangement persistence

    private func arrangementKey(forDisplayID id: CGDirectDisplayID) -> String {
        if let entry = pipelines.first(where: { $0.value.displayID == id }), let client = clients[entry.key] {
            return originKey(for: client)
        }
        return "display:\(id)"
    }

    /// Applies all saved display origins (virtual displays + built-in/other displays) in ONE
    /// CoreGraphics display configuration. macOS silently ignores single-display moves that
    /// would overlap another display; moving the whole arrangement together avoids that.
    @discardableResult
    private func applySavedArrangement() -> Bool {
        var ids = [CGDirectDisplayID](repeating: 0, count: 32)
        var count: UInt32 = 0
        CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
        let online = Array(ids.prefix(Int(count)))
        let mainID = CGMainDisplayID()
        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else { return false }
        for id in online where id != mainID {
            let key = arrangementKey(forDisplayID: id)
            guard let saved = savedOrigins[key], saved.count == 2 else { continue }
            let target = CGPoint(x: saved[0], y: saved[1])
            if CGDisplayBounds(id).origin != target {
                _ = CGConfigureDisplayOrigin(config, id, Int32(target.x), Int32(target.y))
            }
        }
        let result = CGCompleteDisplayConfiguration(config, .forSession)
        if result != .success {
            CGCancelDisplayConfiguration(config)
            return false
        }
        // Verify that every display with a saved origin actually reached its target.
        var any = false
        var allMatch = true
        for id in online where id != mainID {
            let key = arrangementKey(forDisplayID: id)
            guard let saved = savedOrigins[key], saved.count == 2 else { continue }
            any = true
            let target = CGPoint(x: saved[0], y: saved[1])
            if CGDisplayBounds(id).origin != target {
                allMatch = false
                logger.info("Arrangement: display \(id) at (\(Int(CGDisplayBounds(id).origin.x)),\(Int(CGDisplayBounds(id).origin.y))) expected (\(saved[0]),\(saved[1]))")
            }
        }
        return any && allMatch
    }

    /// Records the current arrangement of all online displays while everything is settled.
    private func captureArrangementIfPossible(force: Bool = false) {
        guard !arrangementRestorePending, !pipelines.isEmpty else { return }
        let now = CACurrentMediaTime()
        if !force && now - lastArrangementCaptureAt < 1.5 { return }
        lastArrangementCaptureAt = now
        let virtualKeys = Set(savedOrigins.keys.filter { $0.hasPrefix("id:") })
        let onlineVirtualKeys = Set(pipelines.values.compactMap { p in clients[p.clientID].map { originKey(for: $0) } })
        // If a known virtual device is offline, do NOT capture: macOS temporarily repositions the
        // built-in display when a virtual display disappears and that would corrupt the saved layout.
        if !virtualKeys.isEmpty && !virtualKeys.isSubset(of: onlineVirtualKeys) { return }
        var ids = [CGDirectDisplayID](repeating: 0, count: 32)
        var count: UInt32 = 0
        CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
        let online = Array(ids.prefix(Int(count)))
        var updated = savedOrigins
        var changed = false
        var summary: [String] = []
        for id in online {
            let key = arrangementKey(forDisplayID: id)
            let origin = CGDisplayBounds(id).origin
            let value = [Int(origin.x.rounded()), Int(origin.y.rounded())]
            if updated[key] != value {
                updated[key] = value
                changed = true
            }
            summary.append("\(key)=(\(value[0]),\(value[1]))")
        }
        if changed {
            savedOrigins = updated
            HostEngine.sharedDefaults.set(savedOrigins, forKey: displayOriginsKey)
            logger.info("Saved display arrangement: \(summary.joined(separator: " "), privacy: .public)")
            emit(.log("Schermindeling opgeslagen: " + summary.joined(separator: " ")))
        }
    }

    /// JSON-serializable status for the local HTTP API (GET /status) and Home Assistant.
    private func statusPayload() -> [String: Any] {
        var clientList: [[String: Any]] = []
        for client in clients.values where client.didHello {
            clientList.append([
                "name": client.name,
                "address": client.connection.remoteHost ?? "",
                "streaming": client.isStreamingClient,
                "rttMs": client.rttMs,
            ])
        }
        var displays: [[String: Any]] = []
        for pipeline in pipelines.values where pipeline.displayID != 0 {
            displays.append([
                "client": clients[pipeline.clientID]?.name ?? "",
                "displayID": Int(pipeline.displayID),
                "width": pipeline.encodedWidth,
                "height": pipeline.encodedHeight,
                "fps": pipeline.request.fps,
                "codec": pipeline.codec.rawValue,
                "bitrateKbps": pipeline.request.bitrateKbps,
            ])
        }
        var payload: [String: Any] = [
            "state": state.rawValue,
            "hostName": hostName,
            "hostId": hostID,
            "pairingEnabled": configuration.pairingEnabled,
            "controlPort": Int(configuration.controlPort),
            "clients": clientList,
            "displays": displays,
        ]
        if let stats = lastAggregateStats {
            payload["stats"] = [
                "fps": stats.fps,
                "bitrateKbps": stats.bitrateKbps,
                "captureMs": stats.captureMs,
                "encodeMs": stats.encodeMs,
                "rttMs": stats.rttMs,
                "lossPercent": stats.lossPercent,
                "droppedFrames": stats.droppedFrames,
                "hardwareEncoder": stats.hardwareEncoder,
                "cpuPercent": stats.cpuPercent,
                "memoryMB": stats.memoryMB,
            ]
        }
        return payload
    }

    private func firstActiveDisplayID() -> CGDirectDisplayID? {
        pipelines.values.compactMap { $0.displayID != 0 ? $0.displayID : nil }.first
    }

    private func stopPipeline(clientID: UUID, destroyDisplay: Bool, notify: Bool, reason: String = "stopped") {
        bumpGeneration(for: clientID)
        guard let pipeline = pipelines.removeValue(forKey: clientID) else {
            if let client = clients[clientID], client.isStreamingClient {
                client.isStreamingClient = false
                emit(.clientsChanged(clientInfos()))
            }
            return
        }
        pipeline.capture?.onFrame = nil
        pipeline.capture?.onError = nil
        let captureToStop = pipeline.capture
        pipeline.capture = nil
        pipeline.encoder?.invalidate()
        pipeline.encoder = nil
        pipeline.sender?.close()
        pipeline.sender = nil
        pipeline.packetizer = nil

        if let client = clients[clientID] {
            client.isStreamingClient = false
            client.feedback = ClientFeedback()
            if notify {
                client.connection.send(["type": "stopped", "reason": reason])
            }
        }
        pendingWindowRestore.remove(clientID)
        windowRestoreAttempts.removeValue(forKey: clientID)
        if destroyDisplay {
            if let client = clients[clientID], pipeline.displayID != 0, !arrangementRestorePending {
                snapshotWindows(for: pipeline, client: client, force: true)
                // Save the full arrangement while this display is still online (before macOS
                // repositions the remaining displays when it disappears).
                captureArrangementIfPossible(force: true)
            }
            pipeline.virtualDisplay?.destroy()
            pipeline.virtualDisplay = nil
            emit(.virtualDisplayChanged(firstActiveDisplayID()))
        }
        if let captureToStop {
            Task.detached(priority: .utility) {
                await captureToStop.stop()
            }
        }
        if pipelines.isEmpty {
            releasePowerAssertion()
            if state == .streaming {
                state = .listening
                emit(.stateChanged(.listening))
            }
        }
        emit(.clientsChanged(clientInfos()))
    }
}
