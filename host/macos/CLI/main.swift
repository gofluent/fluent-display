import Foundation
import AppKit
import CoreGraphics
import CoreMedia
import CoreVideo
import QuartzCore
import VideoToolbox
import os

import VirtualDisplay
import Capture
import VideoEncoder
import HostNetwork
import HostCore

// MARK: - Argument parsing

struct CLIArguments {
    var listen = false
    var selfTest = false
    var listDisplays = false
    var frames = 120
    var port: UInt16 = 47800
    var width = 1280
    var height = 720
    var fps: Double = 60
    var bitrateKbps = 12000
    var maxBitrateKbps = 20000
    var codec: VideoCodec = .h264
    var profile: QualityProfile = .balanced
    var displayName = "Fluent Display"
    var apiPort: UInt16 = 47802
}

func parseArguments() -> CLIArguments {
    var args = CLIArguments()
    let argv = CommandLine.arguments
    var index = 1
    func value() -> String? {
        guard index + 1 < argv.count else { return nil }
        index += 1
        return argv[index]
    }
    while index < argv.count {
        let arg = argv[index]
        switch arg {
        case "--listen":
            args.listen = true
        case "--self-test":
            args.selfTest = true
        case "--list-displays":
            args.listDisplays = true
        case "--frames":
            if let v = value(), let n = Int(v) { args.frames = n }
        case "--port":
            if let v = value(), let n = UInt16(v) { args.port = n }
        case "--api-port":
            if let v = value(), let n = UInt16(v) { args.apiPort = n }
        case "--width":
            if let v = value(), let n = Int(v) { args.width = n }
        case "--height":
            if let v = value(), let n = Int(v) { args.height = n }
        case "--fps":
            if let v = value(), let n = Double(v) { args.fps = n }
        case "--bitrate":
            if let v = value(), let n = Int(v) { args.bitrateKbps = n }
        case "--max-bitrate":
            if let v = value(), let n = Int(v) { args.maxBitrateKbps = n }
        case "--codec":
            if let v = value(), let c = VideoCodec(rawValue: v.lowercased()) { args.codec = c }
        case "--profile":
            if let v = value() {
                switch v.lowercased() {
                case "low-latency", "lowlatency": args.profile = .lowLatency
                case "balanced": args.profile = .balanced
                case "high-quality", "highquality": args.profile = .highQuality
                case "battery-saver", "batterysaver": args.profile = .batterySaver
                default: break
                }
            }
        case "--name":
            if let v = value() { args.displayName = v }
        case "--help", "-h":
            printUsage()
            exit(0)
        default:
            FileHandle.standardError.write(Data("Unknown argument: \(arg)\n".utf8))
            printUsage()
            exit(2)
        }
        index += 1
    }
    return args
}

func printUsage() {
    print("""
    fluent-display-cli - Fluent Display macOS host (headless)

    USAGE:
      fluent-display-cli --listen [options]         Start the host control server and stream to clients
      fluent-display-cli --self-test [options]      Phase 1 hardware validation: virtual display + capture + encode + decode
      fluent-display-cli --list-displays            List CoreGraphics displays and API availability

    OPTIONS:
      --port <tcp>            Control port (default 47800)
      --width <px> --height <px>
      --fps <hz> --bitrate <kbps> --max-bitrate <kbps>
      --codec h264|hevc       Default codec
      --profile low-latency|balanced|high-quality|battery-saver
      --name <display name>
      --frames <n>            Frames to capture in --self-test (default 120)
    """)
}

// MARK: - Test pattern

/// A small borderless window that animates on the virtual display so the
/// self-test produces continuously changing frames (ScreenCaptureKit only
/// emits frames when the captured display has new content).
final class TestPatternWindow {
    private let window: NSWindow
    private let contentView: TestPatternView
    private var timer: Timer?
    private let baseOrigin: NSPoint
    private var tick = 0

    init?(displayID: CGDirectDisplayID) {
        let cgBounds = CGDisplayBounds(displayID)
        guard cgBounds.width > 100, cgBounds.height > 100 else { return nil }
        let width: CGFloat = min(800, cgBounds.width * 0.6)
        let height: CGFloat = min(450, cgBounds.height * 0.6)
        let primaryHeight = NSScreen.screens.first?.frame.height ?? cgBounds.height
        let x = cgBounds.origin.x + (cgBounds.width - width) / 2
        let appKitY = primaryHeight - cgBounds.origin.y - cgBounds.height + (cgBounds.height - height) / 2
        self.baseOrigin = NSPoint(x: x, y: appKitY)

        let view = TestPatternView(frame: NSRect(x: 0, y: 0, width: width, height: height))
        self.contentView = view
        let window = NSWindow(
            contentRect: NSRect(x: x, y: appKitY, width: width, height: height),
            styleMask: [.borderless],
            backing: .buffered,
            defer: false
        )
        window.isOpaque = true
        window.backgroundColor = .black
        window.level = .normal
        window.ignoresMouseEvents = true
        window.collectionBehavior = [.canJoinAllSpaces, .stationary]
        window.contentView = view
        window.orderFrontRegardless()
        self.window = window

        let timer = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            self?.advance()
        }
        RunLoop.main.add(timer, forMode: .common)
        self.timer = timer
    }

    private func advance() {
        tick &+= 1
        let offset = CGFloat(sin(Double(tick) * 0.25)) * 60.0
        window.setFrameOrigin(NSPoint(x: baseOrigin.x + offset, y: baseOrigin.y))
        contentView.tick = tick
        contentView.needsDisplay = true
    }

    func invalidate() {
        timer?.invalidate()
        timer = nil
        window.orderOut(nil)
    }
}

final class TestPatternView: NSView {
    var tick = 0

    override var isOpaque: Bool { true }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        let w = bounds.width
        let h = bounds.height
        ctx.setFillColor(NSColor.black.cgColor)
        ctx.fill(bounds)
        let phase = CGFloat(tick % 360) / 360.0
        for i in 0..<12 {
            let hue = (phase + CGFloat(i) / 12.0).truncatingRemainder(dividingBy: 1.0)
            let color = NSColor(calibratedHue: hue, saturation: 0.9, brightness: 0.95, alpha: 1.0)
            let barWidth = w / 12.0
            ctx.setFillColor(color.cgColor)
            ctx.fill(CGRect(x: CGFloat(i) * barWidth, y: 0, width: barWidth, height: h))
        }
        ctx.setFillColor(NSColor.white.cgColor)
        ctx.fill(CGRect(x: 20 + phase * (w - 120), y: 20, width: 100, height: 100))
        let attributes: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedSystemFont(ofSize: 36, weight: .bold),
            .foregroundColor: NSColor.black,
        ]
        let text = "FLUENT DISPLAY \(tick)"
        (text as NSString).draw(at: NSPoint(x: 40, y: h / 2), withAttributes: attributes)
    }
}

// MARK: - Self test

final class DecoderCheck {
    private let lock = NSLock()
    private var session: VTDecompressionSession?
    private var formatDescription: CMFormatDescription?
    private var decodedFrames = 0
    private var decodeErrors = 0
    private var lastStatus: OSStatus = noErr
    let codec: VideoCodec

    func snapshot() -> (decoded: Int, errors: Int, status: OSStatus) {
        lock.lock(); defer { lock.unlock() }
        return (decodedFrames, decodeErrors, lastStatus)
    }

    init(codec: VideoCodec) {
        self.codec = codec
    }

    deinit {
        invalidate()
    }

    func invalidate() {
        lock.lock(); defer { lock.unlock() }
        if let session {
            DispatchQueue.global(qos: .utility).async {
                VTDecompressionSessionInvalidate(session)
            }
        }
        session = nil
        formatDescription = nil
    }

    func feed(_ unit: EncodedAccessUnit) {
        // feed() is called serially from the encoder output callback queue.
        // Never hold `lock` while calling into VideoToolbox: decoding may invoke the
        // output callback synchronously, which also takes `lock`.
        lock.lock()
        let needsFormat = (formatDescription == nil || unit.isKeyframe)
        lock.unlock()

        if needsFormat {
            guard let description = Self.makeFormatDescription(parameterSets: unit.parameterSets, codec: codec) else { return }
            var newSession: VTDecompressionSession?
            let spec: [CFString: Any] = [
                kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true,
            ]
            var callback = VTDecompressionOutputCallbackRecord(
                decompressionOutputCallback: DecoderCheck.decodeCallback,
                decompressionOutputRefCon: Unmanaged.passUnretained(self).toOpaque()
            )
            let status = VTDecompressionSessionCreate(
                allocator: kCFAllocatorDefault,
                formatDescription: description,
                decoderSpecification: spec as CFDictionary,
                imageBufferAttributes: [kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange] as CFDictionary,
                outputCallback: &callback,
                decompressionSessionOut: &newSession
            )
            guard status == noErr, let created = newSession else {
                lock.lock(); lastStatus = status; decodeErrors += 1; lock.unlock()
                return
            }
            lock.lock()
            let old = session
            session = created
            formatDescription = description
            lock.unlock()
            if let old {
                DispatchQueue.global(qos: .utility).async { VTDecompressionSessionInvalidate(old) }
            }
        }

        lock.lock()
        let currentSession = session
        let currentFormat = formatDescription
        lock.unlock()
        guard let currentSession, let currentFormat else { return }

        // Rebuild AVCC block buffer from NAL units.
        var avcc = Data()
        for nal in unit.nalUnits {
            var length = UInt32(nal.count).bigEndian
            withUnsafeBytes(of: &length) { avcc.append(contentsOf: $0) }
            avcc.append(nal)
        }
        guard !avcc.isEmpty else { return }

        var blockBuffer: CMBlockBuffer?
        guard CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: avcc.count,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: avcc.count,
            flags: 0,
            blockBufferOut: &blockBuffer
        ) == kCMBlockBufferNoErr, let blockBuffer else { return }
        let copyStatus = avcc.withUnsafeBytes { raw -> OSStatus in
            CMBlockBufferReplaceDataBytes(with: raw.baseAddress!, blockBuffer: blockBuffer, offsetIntoDestination: 0, dataLength: avcc.count)
        }
        guard copyStatus == kCMBlockBufferNoErr else { return }

        var timing = CMSampleTimingInfo(duration: .invalid, presentationTimeStamp: unit.presentationTime, decodeTimeStamp: .invalid)
        var sampleSize = avcc.count
        var sampleBuffer: CMSampleBuffer?
        let createStatus = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: blockBuffer,
            formatDescription: currentFormat,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard createStatus == kCMBlockBufferNoErr, let sampleBuffer else { return }
        if !unit.isKeyframe, let mutable = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: true) as? [NSMutableDictionary], let dict = mutable.first {
            dict[kCMSampleAttachmentKey_NotSync] = true
        }
        var flagsOut = VTDecodeInfoFlags()
        // Use the C callback configured in VTDecompressionSessionCreate (not the output-handler variant).
        let decodeStatus = VTDecompressionSessionDecodeFrame(currentSession, sampleBuffer: sampleBuffer, flags: [], frameRefcon: nil, infoFlagsOut: &flagsOut)
        if decodeStatus != noErr {
            lock.lock(); lastStatus = decodeStatus; decodeErrors += 1; lock.unlock()
        }
    }

    private static let decodeCallback: VTDecompressionOutputCallback = { refCon, _, status, _, imageBuffer, presentationTimeStamp, duration in
        guard let refCon else { return }
        let check = Unmanaged<DecoderCheck>.fromOpaque(refCon).takeUnretainedValue()
        check.lock.lock()
        if status == noErr && imageBuffer != nil {
            check.decodedFrames += 1
        } else {
            check.decodeErrors += 1
            check.lastStatus = status
        }
        check.lock.unlock()
        _ = presentationTimeStamp
        _ = duration
    }

    static func makeFormatDescription(parameterSets: [Data], codec: VideoCodec) -> CMFormatDescription? {
        guard !parameterSets.isEmpty else { return nil }
        var pointers: [UnsafePointer<UInt8>] = []
        var sizes: [Int] = []
        var allocated: [UnsafeMutablePointer<UInt8>] = []
        for set in parameterSets {
            guard !set.isEmpty else { continue }
            let pointer = UnsafeMutablePointer<UInt8>.allocate(capacity: set.count)
            set.copyBytes(to: pointer, count: set.count)
            allocated.append(pointer)
            pointers.append(UnsafePointer(pointer))
            sizes.append(set.count)
        }
        defer { for pointer in allocated { pointer.deallocate() } }
        guard !pointers.isEmpty else { return nil }

        let setCount = pointers.count
        var description: CMFormatDescription?
        let status: OSStatus
        switch codec {
        case .h264:
            status = pointers.withUnsafeMutableBufferPointer { p in
                sizes.withUnsafeMutableBufferPointer { s in
                    CMVideoFormatDescriptionCreateFromH264ParameterSets(
                        allocator: kCFAllocatorDefault,
                        parameterSetCount: setCount,
                        parameterSetPointers: p.baseAddress!,
                        parameterSetSizes: s.baseAddress!,
                        nalUnitHeaderLength: 4,
                        formatDescriptionOut: &description
                    )
                }
            }
        case .hevc:
            status = pointers.withUnsafeMutableBufferPointer { p in
                sizes.withUnsafeMutableBufferPointer { s in
                    CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                        allocator: kCFAllocatorDefault,
                        parameterSetCount: setCount,
                        parameterSetPointers: p.baseAddress!,
                        parameterSetSizes: s.baseAddress!,
                        nalUnitHeaderLength: 4,
                        extensions: nil,
                        formatDescriptionOut: &description
                    )
                }
            }
        }
        return status == noErr ? description : nil
    }
}

func runSelfTest(_ args: CLIArguments) -> Int32 {
    print("FLUENT DISPLAY SELF-TEST")
    print("virtual display API: \(VirtualDisplayController.availabilityDescription)")
    print("hardware encoder H.264: \(VideoEncoder.isHardwareEncoderAvailable(for: .h264))  HEVC: \(VideoEncoder.isHardwareEncoderAvailable(for: .hevc))")
    print("screen recording permission: \(ScreenCaptureSession.hasPermission)")
    guard ScreenCaptureSession.hasPermission else {
        print("FAIL: Screen Recording permission missing")
        return 1
    }
    guard VirtualDisplayController.isSupported else {
        print("FAIL: CGVirtualDisplay unavailable")
        return 1
    }

    let request = args.profile.request(codec: args.codec).merging(message: [
        "width": args.width, "height": args.height, "fps": args.fps,
        "bitrateKbps": args.bitrateKbps, "maxBitrateKbps": args.maxBitrateKbps,
    ])

    let display = VirtualDisplayController(
        configuration: VirtualDisplayConfiguration(width: request.width, height: request.height, refreshRate: request.fps, name: args.displayName),
        queue: .main
    )

    var displayID: CGDirectDisplayID = 0
    do {
        displayID = try display.create()
    } catch {
        print("FAIL: virtual display: \(error.localizedDescription)")
        return 1
    }
    let online = CGDisplayIsOnline(displayID) != 0 && CGDisplayIsActive(displayID) != 0
    print("virtual display: id=\(displayID) online=\(online) mirror=\(CGDisplayIsInMirrorSet(displayID)) bounds=\(CGDisplayBounds(displayID).size)")
    let testPattern = TestPatternWindow(displayID: displayID)

    var captureWidth = request.width
    var captureHeight = request.height
    if let mode = FDVirtualDisplayHandle.currentMode(forDisplayID: displayID),
       let pw = mode["pixelWidth"]?.intValue, pw > 0,
       let ph = mode["pixelHeight"]?.intValue, ph > 0 {
        captureWidth = pw
        captureHeight = ph
    }

    let capture = ScreenCaptureSession(configuration: ScreenCaptureConfiguration(
        displayID: displayID, width: captureWidth, height: captureHeight, fps: request.fps, showCursor: true
    ))
    let decoder = DecoderCheck(codec: request.codec)

    final class Stats {
        let lock = NSLock()
        var captured = 0
        var encoded = 0
        var keyframes = 0
        var encodedBytes = 0
        var captureLatency: [Double] = []
        var encodeLatency: [Double] = []
        var firstFrameTime: Double?
        var lastFrameTime: Double?
    }
    let stats = Stats()

    let encoder = VideoEncoder(configuration: EncoderConfiguration(
        width: captureWidth, height: captureHeight, fps: request.fps, bitrateKbps: request.bitrateKbps, codec: request.codec
    ), onFrame: { unit in
        stats.lock.lock()
        stats.encoded += 1
        if unit.isKeyframe { stats.keyframes += 1 }
        stats.encodedBytes += unit.byteCount
        stats.encodeLatency.append(unit.encodeDurationMs)
        if stats.firstFrameTime == nil { stats.firstFrameTime = CACurrentMediaTime() }
        stats.lastFrameTime = CACurrentMediaTime()
        stats.lock.unlock()
        decoder.feed(unit)
    }, onError: { error in
        print("encoder error: \(error.localizedDescription)")
    })

    do {
        try encoder.start()
    } catch {
        print("FAIL: encoder: \(error.localizedDescription)")
        display.destroy()
        return 1
    }

    capture.onFrame = { frame in
        stats.lock.lock()
        stats.captured += 1
        stats.captureLatency.append(frame.captureLatencyMs)
        stats.lock.unlock()
        encoder.encode(pixelBuffer: frame.pixelBuffer, presentationTime: frame.presentationTime, captureLatencyMs: frame.captureLatencyMs)
    }
    capture.onError = { error in
        print("capture error: \(error.localizedDescription)")
    }

    final class ErrorBox { var error: Error? }
    let box = ErrorBox()
    let semaphore = DispatchSemaphore(value: 0)
    Task.detached(priority: .userInitiated) {
        do { try await capture.start() } catch { box.error = error }
        semaphore.signal()
    }
    if semaphore.wait(timeout: .now() + 15) == .timedOut || box.error != nil {
        print("FAIL: capture start: \(box.error?.localizedDescription ?? "timeout")")
        encoder.invalidate()
        display.destroy()
        return 1
    }

    let deadline = Date().addingTimeInterval(20)
    while Date() < deadline {
        stats.lock.lock()
        let encoded = stats.encoded
        stats.lock.unlock()
        if encoded >= args.frames { break }
        RunLoop.current.run(until: Date().addingTimeInterval(0.05))
    }

    let stopSemaphore = DispatchSemaphore(value: 0)
    Task.detached {
        await capture.stop()
        stopSemaphore.signal()
    }
    _ = stopSemaphore.wait(timeout: .now() + 5)
    encoder.invalidate()
    // Give the decoder a moment to process queued frames.
    RunLoop.current.run(until: Date().addingTimeInterval(0.5))
    decoder.invalidate()
    testPattern?.invalidate()
    display.destroy()

    stats.lock.lock()
    let captured = stats.captured
    let encoded = stats.encoded
    let keyframes = stats.keyframes
    let bytes = stats.encodedBytes
    let captureLat = stats.captureLatency.filter { $0 > 0 }
    let encodeLat = stats.encodeLatency
    let firstT = stats.firstFrameTime
    let lastT = stats.lastFrameTime
    stats.lock.unlock()

    let decoderSnapshot = decoder.snapshot()
    let decoded = decoderSnapshot.decoded
    let decodeErrors = decoderSnapshot.errors

    let duration = (firstT != nil && lastT != nil) ? max(0.001, lastT! - firstT!) : 0
    let fps = duration > 0 ? Double(encoded - 1) / duration : 0
    let mbps = duration > 0 ? Double(bytes * 8) / 1_000_000.0 / duration : 0
    func avg(_ values: [Double]) -> Double { values.isEmpty ? 0 : values.reduce(0, +) / Double(values.count) }

    print("capture format: \(captureWidth)x\(captureHeight) @ \(request.fps) fps requested, codec \(request.codec.displayName)")
    print("frames captured: \(captured)  encoded: \(encoded)  decoded: \(decoded)  keyframes: \(keyframes)")
    print("encoder hardware: \(encoder.usingHardwareEncoder)")
    print("stream fps: \(String(format: "%.2f", fps))  bitrate: \(String(format: "%.2f", mbps)) Mbps")
    print("avg capture latency (ms): \(String(format: "%.2f", avg(captureLat)))  avg encode latency (ms): \(String(format: "%.2f", avg(encodeLat)))")
    print("decode errors: \(decodeErrors)  last status: \(decoderSnapshot.status)")

    let success = encoded >= max(1, args.frames / 2) && decoded > 0 && encoder.usingHardwareEncoder && captureWidth > 0
    print(success ? "SELF-TEST: PASS" : "SELF-TEST: FAIL")
    return success ? 0 : 1
}

func listDisplays() {
    print("CGVirtualDisplay: \(VirtualDisplayController.availabilityDescription)")
    var ids = [CGDirectDisplayID](repeating: 0, count: 32)
    var count: UInt32 = 0
    CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
    print("online displays: \(count)")
    for id in ids.prefix(Int(count)) {
        let bounds = CGDisplayBounds(id)
        let mode = FDVirtualDisplayHandle.currentMode(forDisplayID: id)
        print("  id=\(id) bounds=\(Int(bounds.width))x\(Int(bounds.height)) main=\(CGDisplayIsMain(id)) mirror=\(CGDisplayIsInMirrorSet(id)) mode=\(mode ?? [:])")
    }
}

func runListen(_ args: CLIArguments) -> Int32 {
    var request = args.profile.request(codec: args.codec)
    request = request.merging(message: [
        "width": args.width, "height": args.height, "fps": args.fps,
        "bitrateKbps": args.bitrateKbps, "maxBitrateKbps": args.maxBitrateKbps,
    ])
    let engine = HostEngine(configuration: HostEngine.Configuration(
        controlPort: args.port, displayName: args.displayName, defaultRequest: request, apiPort: args.apiPort
    ))
    engine.onEvent = { event in
        switch event {
        case .stateChanged(let state):
            print("[state] \(state.rawValue)")
        case .clientsChanged(let clients):
            let names = clients.map { "\($0.name)@\($0.address)\($0.isStreaming ? " (streaming)" : "")" }.joined(separator: ", ")
            print("[clients] \(names.isEmpty ? "none" : names)")
        case .stats(let stats):
            print(String(format: "[stats] %.1f fps, %.1f Mbps, capture %.2f ms, encode %.2f ms, rtt %.1f ms, loss %.2f%%, hw=%@, %dx%d %@, cpu %.1f%%, mem %.1f MB",
                         stats.fps, stats.bitrateKbps / 1000.0, stats.captureMs, stats.encodeMs, stats.rttMs, stats.lossPercent,
                         stats.hardwareEncoder ? "yes" : "no", stats.width, stats.height, stats.codec.displayName,
                         stats.cpuPercent, stats.memoryMB))
        case .virtualDisplayChanged(let id):
            print("[virtual-display] \(id.map(String.init) ?? "removed")")
        case .log(let message):
            print("[log] \(message)")
        case .error(let message):
            print("[error] \(message)")
        }
    }
    do {
        try engine.start()
    } catch {
        print("FAILED to start host: \(error.localizedDescription)")
        return 1
    }
    signal(SIGINT, SIG_IGN)
    signal(SIGTERM, SIG_IGN)
    let signalQueue = DispatchQueue(label: "app.fluentdisplay.signals")
    var sources: [DispatchSourceSignal] = []
    for sig in [SIGINT, SIGTERM] {
        let source = DispatchSource.makeSignalSource(signal: sig, queue: signalQueue)
        source.setEventHandler {
            print("\nShutting down...")
            engine.stop()
            signalQueue.asyncAfter(deadline: .now() + 0.5) { exit(0) }
        }
        source.resume()
        sources.append(source)
    }
    print("Pairing PIN: \(engine.pairingPIN)  (clients must enter this PIN once)")
    print("Local API: http://127.0.0.1:\(args.apiPort)/status")
    print("Fluent Display host listening on TCP \(args.port). Press Ctrl+C to stop.")
    RunLoop.main.run()
    _ = sources
    return 0
}

// MARK: - Main

setbuf(stdout, nil)
let arguments = parseArguments()
if arguments.listDisplays {
    listDisplays()
    exit(0)
}
if arguments.selfTest {
    exit(runSelfTest(arguments))
}
// Default and --listen both run the host server.
exit(runListen(arguments))
