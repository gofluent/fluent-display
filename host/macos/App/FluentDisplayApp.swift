import SwiftUI
import AppKit
import ServiceManagement
import CoreGraphics
import HostCore
import Capture
import VideoEncoder
import VirtualDisplay

@MainActor
final class HostAppModel: ObservableObject {
    @Published var state: HostState = .stopped
    @Published var clients: [ClientInfo] = []
    @Published var stats: HostStats?
    @Published var virtualDisplayID: CGDirectDisplayID?
    @Published var lastError: String?
    @Published var logLines: [String] = []

    @Published var displayName: String
    @Published var portText: String
    @Published var width: Int
    @Published var height: Int
    @Published var fps: Double
    @Published var bitrateKbps: Int
    @Published var maxBitrateKbps: Int
    @Published var codec: VideoCodec
    @Published var hiDPI: Bool
    @Published var showCursor: Bool
    @Published var profile: QualityProfile?
    @Published var launchAtLogin: Bool = (SMAppService.mainApp.status == .enabled)

    private let engine: HostEngine
    private let defaults = UserDefaults.standard
    private var appliedPort: UInt16

    init() {
        let store = UserDefaults.standard
        let savedProfile = store.string(forKey: "fd2.profile").flatMap(QualityProfile.init(rawValue:))
        let savedCodec = store.string(forKey: "fd2.codec").flatMap(VideoCodec.init(rawValue:)) ?? .h264
        let base = savedProfile?.request(codec: savedCodec) ?? QualityProfile.balanced.request(codec: savedCodec)
        let initialWidth = store.object(forKey: "fd2.width") as? Int ?? base.width
        let initialHeight = store.object(forKey: "fd2.height") as? Int ?? base.height
        let initialFps = store.object(forKey: "fd2.fps") as? Double ?? base.fps
        let initialBitrate = store.object(forKey: "fd2.bitrate") as? Int ?? base.bitrateKbps
        let initialMaxBitrate = store.object(forKey: "fd2.maxBitrate") as? Int ?? base.maxBitrateKbps
        let initialHiDPI = store.bool(forKey: "fd2.hidpi")
        let initialCursor = store.object(forKey: "fd2.cursor") as? Bool ?? true
        let initialDisplayName = store.string(forKey: "fd2.displayName") ?? "Fluent Display"
        let initialPortText = store.string(forKey: "fd2.port") ?? "47800"
        let initialPort = UInt16(initialPortText) ?? 47800

        self.profile = savedProfile
        self.codec = savedCodec
        self.width = initialWidth
        self.height = initialHeight
        self.fps = initialFps
        self.bitrateKbps = initialBitrate
        self.maxBitrateKbps = initialMaxBitrate
        self.hiDPI = initialHiDPI
        self.showCursor = initialCursor
        self.displayName = initialDisplayName
        self.portText = initialPortText
        self.appliedPort = initialPort

        let request = StreamRequest(
            width: initialWidth, height: initialHeight, fps: initialFps, codec: savedCodec,
            bitrateKbps: initialBitrate, maxBitrateKbps: initialMaxBitrate,
            hiDPI: initialHiDPI, showCursor: initialCursor
        )
        let newEngine = HostEngine(configuration: HostEngine.Configuration(
            controlPort: initialPort,
            displayName: initialDisplayName,
            defaultRequest: request
        ))
        self.engine = newEngine
        newEngine.onEvent = { [weak self] event in
            DispatchQueue.main.async {
                self?.handle(event)
            }
        }
        startHost(requestPermission: false)
    }

    var pairingCode: String { engine.pairingPIN }

    var isRunning: Bool { state != .stopped }
    var isStreaming: Bool { state == .streaming }

    var currentRequest: StreamRequest {
        StreamRequest(width: width, height: height, fps: fps, codec: codec,
                      bitrateKbps: bitrateKbps, maxBitrateKbps: maxBitrateKbps,
                      hiDPI: hiDPI, showCursor: showCursor)
    }

    private func handle(_ event: HostEvent) {
        switch event {
        case .stateChanged(let newState):
            state = newState
        case .clientsChanged(let clients):
            self.clients = clients
        case .stats(let stats):
            self.stats = stats
        case .virtualDisplayChanged(let id):
            virtualDisplayID = id
        case .log(let line):
            appendLog(line)
        case .error(let message):
            lastError = message
            appendLog("error: \(message)")
        }
    }

    private func appendLog(_ line: String) {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        logLines.append("\(formatter.string(from: Date())) \(line)")
        if logLines.count > 200 {
            logLines.removeFirst(logLines.count - 200)
        }
    }

    func startHost(requestPermission: Bool = true) {
        applyDefaultsToEngine()
        if requestPermission && !ScreenCaptureSession.hasPermission {
            // Only ask macOS for Screen Recording permission on an explicit user action
            // (not on every launch), so dismissing the prompt does not nag on each start.
            _ = ScreenCaptureSession.requestPermission()
        }
        do {
            try engine.start()
        } catch {
            lastError = error.localizedDescription
        }
    }

    func stopHost() {
        engine.stop()
    }

    func toggleHost() {
        if isRunning { stopHost() } else { startHost(requestPermission: true) }
    }

    func stopActiveStream() {
        engine.stopActiveStream()
    }

    func revokePairedDevices() {
        engine.revokeAllPairedDevices()
        appendLog("Paired devices revoked")
    }

    func setClientResolution(_ client: ClientInfo, profile: String) {
        let message: [String: Any]
        switch profile {
        case "720p60":
            message = ["width": 1280, "height": 720, "fps": 60, "bitrateKbps": 12000, "maxBitrateKbps": 20000]
        case "720p30":
            message = ["width": 1280, "height": 720, "fps": 30, "bitrateKbps": 3500, "maxBitrateKbps": 8000]
        default:
            message = ["width": 1920, "height": 1080, "fps": 60, "bitrateKbps": 15000, "maxBitrateKbps": 25000]
        }
        engine.setClientConfig(identifier: client.name, message: message)
        appendLog("Requested \(profile) for \(client.name)")
    }

    func applyDefaultsToEngine() {
        defaults.set(profile?.rawValue, forKey: "fd2.profile")
        defaults.set(codec.rawValue, forKey: "fd2.codec")
        defaults.set(width, forKey: "fd2.width")
        defaults.set(height, forKey: "fd2.height")
        defaults.set(fps, forKey: "fd2.fps")
        defaults.set(bitrateKbps, forKey: "fd2.bitrate")
        defaults.set(maxBitrateKbps, forKey: "fd2.maxBitrate")
        defaults.set(hiDPI, forKey: "fd2.hidpi")
        defaults.set(showCursor, forKey: "fd2.cursor")
        defaults.set(displayName, forKey: "fd2.displayName")
        defaults.set(portText, forKey: "fd2.port")
        engine.updateDefaultRequest(currentRequest)
    }

    func selectProfile(_ profile: QualityProfile) {
        self.profile = profile
        let request = profile.request(codec: codec)
        width = request.width
        height = request.height
        fps = request.fps
        bitrateKbps = request.bitrateKbps
        maxBitrateKbps = request.maxBitrateKbps
        hiDPI = false
        applyDefaultsToEngine()
    }

    func setResolution(_ width: Int, _ height: Int) {
        self.width = width
        self.height = height
        self.profile = nil
        applyDefaultsToEngine()
    }

    func setFPS(_ fps: Double) {
        self.fps = fps
        self.profile = nil
        applyDefaultsToEngine()
    }

    func setCodec(_ codec: VideoCodec) {
        self.codec = codec
        applyDefaultsToEngine()
    }

    func setHiDPI(_ enabled: Bool) {
        hiDPI = enabled
        applyDefaultsToEngine()
    }

    /// Registers/unregisters the app as a login item so the host is always discoverable.
    func setLaunchAtLogin(_ enabled: Bool) {
        do {
            if enabled {
                try SMAppService.mainApp.register()
            } else {
                try SMAppService.mainApp.unregister()
            }
            launchAtLogin = (SMAppService.mainApp.status == .enabled)
            appendLog("Launch at Login: \(launchAtLogin ? "enabled" : "disabled")")
        } catch {
            launchAtLogin = (SMAppService.mainApp.status == .enabled)
            lastError = "Launch at Login: \(error.localizedDescription)"
        }
    }

    /// Restarts the listener when the control port changed; otherwise applies live.
    func applySettings() {
        if let newPort = UInt16(portText), newPort != appliedPort {
            engine.stop()
            appliedPort = newPort
            // Recreate-on-next-start is handled by the engine configuration; restart via a fresh engine is not possible
            // because engine is immutable, so port changes require an app restart to guarantee a clean listener.
            appendLog("Port changed to \(newPort): restart Fluent Display to use the new port.")
        }
        applyDefaultsToEngine()
    }
}

/// Five-bar wave mark matching the Fluent Display app icon (template style for the menu bar).
struct WaveMarkView: View {
    let active: Bool

    var body: some View {
        let heights: [CGFloat] = [5, 8, 12, 8, 5]
        HStack(alignment: .center, spacing: 1.5) {
            ForEach(0..<5, id: \.self) { index in
                Capsule()
                    .fill(Color.primary.opacity(active || index == 2 ? 1.0 : 0.65))
                    .frame(width: 2.2, height: heights[index])
            }
        }
        .frame(width: 18, height: 14)
        .accessibilityLabel("Fluent Display")
    }
}

/// Menu bar icon: the Fluent Display app icon (lime rounded square with wave mark).
struct MenuBarIconView: View {
    private static let icon: NSImage? = {
        guard let url = Bundle.main.url(forResource: "AppIcon", withExtension: "icns"),
              let image = NSImage(contentsOf: url) else { return nil }
        image.size = NSSize(width: 18, height: 18)
        image.isTemplate = false
        return image
    }()

    var body: some View {
        if let icon = Self.icon {
            Image(nsImage: icon)
                .resizable()
                .interpolation(.high)
                .frame(width: 18, height: 18)
                .accessibilityLabel("Fluent Display")
        } else {
            WaveMarkView(active: true)
        }
    }
}

@main
struct FluentDisplayApp: App {
    @StateObject private var model = HostAppModel()

    var body: some Scene {
        MenuBarExtra {
            HostMenuView()
                .environmentObject(model)
        } label: {
            MenuBarIconView()
        }
        .menuBarExtraStyle(.menu)

        Window("Fluent Display", id: "dashboard") {
            DashboardView()
                .environmentObject(model)
        }
        .defaultSize(width: 560, height: 460)

        Window("Performance Monitor", id: "performance") {
            PerformanceView()
                .environmentObject(model)
        }
        .defaultSize(width: 420, height: 420)

        Settings {
            SettingsView()
                .environmentObject(model)
        }
    }
}

struct HostMenuView: View {
    @EnvironmentObject var model: HostAppModel
    @Environment(\.openWindow) var openWindow

    var body: some View {
        Text(statusLine)
        if let error = model.lastError {
            Text("Error: \(error)")
        }
        if !HostEngine.isAccessibilityTrusted {
            Button("Grant Accessibility for window restore…") {
                _ = HostEngine.requestAccessibilityPermission()
                model.lastError = "Enable Fluent Display in System Settings → Privacy & Security → Accessibility to restore app windows to their virtual display."
            }
        }
        if !ScreenCaptureSession.hasPermission {
            Button("Grant Screen Recording…") {
                _ = ScreenCaptureSession.requestPermission()
                model.lastError = "Grant Fluent Display access in System Settings → Privacy & Security → Screen & System Audio Recording, then restart the app."
            }
        }
        Divider()
        Button(model.isRunning ? "Stop Host" : "Start Host") {
            model.toggleHost()
        }
        Toggle("Launch at Login", isOn: Binding(
            get: { model.launchAtLogin },
            set: { model.setLaunchAtLogin($0) }
        ))
        Text("Bonjour: _fluentdisplay._tcp (automatisch gevonden door clients)")
        if model.isStreaming {
            Button("Stop Streaming (remove virtual display)") {
                model.stopActiveStream()
            }
        }
        Divider()
        Menu("Virtual Display") {
            Menu("Resolution") {
                Button("1280 × 720") { model.setResolution(1280, 720) }
                Button("1920 × 1080") { model.setResolution(1920, 1080) }
                Button("2560 × 1440") { model.setResolution(2560, 1440) }
            }
            Menu("Refresh Rate") {
                Button("30 Hz") { model.setFPS(30) }
                Button("60 Hz") { model.setFPS(60) }
                Button("120 Hz") { model.setFPS(120) }
            }
            Toggle("HiDPI (experimental)", isOn: Binding(
                get: { model.hiDPI },
                set: { model.setHiDPI($0) }
            ))
            Toggle("Show Cursor", isOn: Binding(
                get: { model.showCursor },
                set: { model.showCursor = $0; model.applyDefaultsToEngine() }
            ))
            Text(model.virtualDisplayID.map { "Active display ID: \($0)" } ?? "No virtual display")
        }
        Menu("Quality Profile") {
            ForEach(QualityProfile.allCases) { profile in
                Button("\(model.profile == profile ? "✓ " : "")\(profile.displayName) — \(profile.summary)") {
                    model.selectProfile(profile)
                }
            }
            Divider()
            Button("Bitrate: \(model.bitrateKbps / 1000) Mbps (max \(model.maxBitrateKbps / 1000) Mbps)") {}
        }
        Menu("Codec") {
            Button("\(model.codec == .h264 ? "✓ " : "")H.264") { model.setCodec(.h264) }
            Button("\(model.codec == .hevc ? "✓ " : "")HEVC (H.265)") { model.setCodec(.hevc) }
        }
        Divider()
        Text("Network: TCP \(model.portText) · UDP client port")
        Text("Pairing PIN: \(model.pairingCode)")
        Button("Revoke Paired Devices") { model.revokePairedDevices() }
        if model.clients.isEmpty {
            Text("Connected devices: none")
        } else {
            Menu("Connected Devices (\(model.clients.count))") {
                ForEach(model.clients) { client in
                    Menu("\(client.name) — \(client.address)\(client.isStreaming ? " (streaming)" : "")") {
                        Button("720p60 (Balanced)") { model.setClientResolution(client, profile: "720p60") }
                        Button("720p30 (Battery Saver)") { model.setClientResolution(client, profile: "720p30") }
                        Button("1080p60 (High Quality)") { model.setClientResolution(client, profile: "1080p60") }
                    }
                }
            }
        }
        if let stats = model.stats {
            Text(String(format: "Stream: %.0f FPS · %.1f Mbps · RTT %.1f ms", stats.fps, stats.bitrateKbps / 1000.0, stats.rttMs))
        }
        Divider()
        Button("Dashboard…") { openWindow(id: "dashboard") }
        Button("Performance Monitor…") { openWindow(id: "performance") }
        SettingsLink {
            Text("Settings…")
        }
        Divider()
        Button("Quit Fluent Display") {
            NSApplication.shared.terminate(nil)
        }
        .keyboardShortcut("q")
    }

    private var statusLine: String {
        switch model.state {
        case .stopped: return "Host: stopped"
        case .listening: return "Host: listening on TCP \(model.portText)"
        case .streaming: return "Host: streaming"
        }
    }
}

struct DashboardView: View {
    @EnvironmentObject var model: HostAppModel

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Image(systemName: model.isStreaming ? "display" : "display.2")
                    .font(.largeTitle)
                VStack(alignment: .leading) {
                    Text("Fluent Display").font(.title2).bold()
                    Text(statusText).foregroundStyle(.secondary)
                }
                Spacer()
                Button(model.isRunning ? "Stop Host" : "Start Host") { model.toggleHost() }
            }
            GroupBox("Virtual Display") {
                VStack(alignment: .leading, spacing: 4) {
                    Text("API: \(VirtualDisplayController.availabilityDescription)")
                    Text("Active display: \(model.virtualDisplayID.map(String.init) ?? "none")")
                    Text("Configured: \(model.width) × \(model.height) @ \(Int(model.fps)) Hz, \(model.codec.displayName), HiDPI \(model.hiDPI ? "on" : "off")")
                    Text("Bitrate: \(model.bitrateKbps) kbps (max \(model.maxBitrateKbps) kbps)")
                    Text("Pairing PIN: \(model.pairingCode) — new clients must enter this PIN once; paired devices are remembered.")
                }.frame(maxWidth: .infinity, alignment: .leading)
            }
            GroupBox("Connected Devices") {
                if model.clients.isEmpty {
                    Text("No clients connected").foregroundStyle(.secondary).frame(maxWidth: .infinity, alignment: .leading)
                } else {
                    ForEach(model.clients) { client in
                        HStack {
                            Text(client.name)
                            Spacer()
                            Text(client.address).foregroundStyle(.secondary)
                            Text(client.isStreaming ? "streaming" : "idle").foregroundStyle(client.isStreaming ? .green : .secondary)
                        }
                    }
                }
            }
            if let stats = model.stats {
                GroupBox("Live Pipeline") {
                    Text(String(format: "%.1f FPS · %.1f Mbps · capture %.2f ms · encode %.2f ms · RTT %.1f ms · loss %.2f%% · encoder hardware %@ · CPU %.1f%% · RAM %.1f MB",
                                stats.fps, stats.bitrateKbps / 1000.0, stats.captureMs, stats.encodeMs, stats.rttMs, stats.lossPercent,
                                stats.hardwareEncoder ? "yes" : "no", stats.cpuPercent, stats.memoryMB))
                        .font(.system(.body, design: .monospaced))
                }
            }
            if !model.logLines.isEmpty {
                GroupBox("Log") {
                    ScrollView {
                        VStack(alignment: .leading, spacing: 2) {
                            ForEach(Array(model.logLines.suffix(30).enumerated()), id: \.offset) { _, line in
                                Text(line).font(.system(.caption, design: .monospaced))
                            }
                        }.frame(maxWidth: .infinity, alignment: .leading)
                    }.frame(height: 120)
                }
            }
            Spacer()
        }
        .padding()
    }

    private var statusText: String {
        switch model.state {
        case .stopped: return "Stopped"
        case .listening: return "Listening on TCP \(model.portText) — waiting for a client"
        case .streaming: return "Streaming to connected client"
        }
    }
}

struct PerformanceView: View {
    @EnvironmentObject var model: HostAppModel

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 6) {
                Text("FLUENT DISPLAY").font(.headline)
                Divider()
                if let s = model.stats {
                    row("Resolution", "\(s.width)x\(s.height)")
                    row("Refresh rate", "\(Int(s.fpsTarget)) Hz")
                    row("Stream FPS", String(format: "%.1f", s.fps))
                    row("Codec", s.codec.displayName)
                    row("Bitrate", String(format: "%.1f Mbps", s.bitrateKbps / 1000.0))
                    Divider()
                    row("Capture (host)", String(format: "%.2f ms (estimated)", s.captureMs))
                    row("Encoding (host)", String(format: "%.2f ms", s.encodeMs))
                    row("Network RTT", String(format: "%.1f ms", s.rttMs))
                    row("Jitter (client)", String(format: "%.1f ms", s.jitterMs))
                    row("Hardware encoder", s.hardwareEncoder ? "active" : "inactive")
                    row("Host CPU", String(format: "%.1f %%", s.cpuPercent))
                    row("Host memory", String(format: "%.1f MB", s.memoryMB))
                    Divider()
                    row("Packet loss (client)", String(format: "%.2f%%", s.lossPercent))
                    row("Dropped frames (client)", "\(s.droppedFrames)")
                    row("Connected clients", "\(s.connectedClients)")
                    Text("Decoder and render latency are measured on the Windows client and shown in its overlay. Values here are host measurements; capture latency is estimated from the compositor timestamp.")
                        .font(.caption).foregroundStyle(.secondary).padding(.top, 6)
                } else {
                    Text("No active stream.").foregroundStyle(.secondary)
                }
            }
            .padding()
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }

    private func row(_ label: String, _ value: String) -> some View {
        HStack {
            Text(label)
            Spacer()
            Text(value).font(.system(.body, design: .monospaced))
        }
    }
}

struct SettingsView: View {
    @EnvironmentObject var model: HostAppModel

    var body: some View {
        Form {
            Section("Host") {
                TextField("Display Name", text: $model.displayName)
                TextField("Control Port (restart required)", text: $model.portText)
                TextField("Bitrate (kbps)", value: $model.bitrateKbps, format: .number)
                TextField("Max Bitrate (kbps)", value: $model.maxBitrateKbps, format: .number)
            }
            Section("Virtual Display") {
                Picker("Width", selection: $model.width) {
                    ForEach([1280, 1920, 2560, 3840], id: \.self) { Text("\($0)").tag($0) }
                }
                Picker("Height", selection: $model.height) {
                    ForEach([720, 1080, 1440, 2160], id: \.self) { Text("\($0)").tag($0) }
                }
                Picker("Refresh Rate", selection: $model.fps) {
                    ForEach([30.0, 60.0, 120.0], id: \.self) { Text("\(Int($0)) Hz").tag($0) }
                }
                Toggle("HiDPI (experimental)", isOn: $model.hiDPI)
                Toggle("Show Cursor", isOn: $model.showCursor)
            }
            Section("Codec") {
                Picker("Codec", selection: $model.codec) {
                    Text("H.264").tag(VideoCodec.h264)
                    Text("HEVC (H.265)").tag(VideoCodec.hevc)
                }
            }
            HStack {
                Spacer()
                Button("Apply") { model.applySettings() }
                    .keyboardShortcut(.defaultAction)
            }
        }
        .padding()
        .frame(width: 420)
    }
}
