import Foundation
import Darwin
import CoreMedia
import CoreVideo
import CoreGraphics
import ScreenCaptureKit
import QuartzCore
import os

public struct CapturedFrame {
    public let pixelBuffer: CVPixelBuffer
    public let presentationTime: CMTime
    public let displayTime: CMTime?
    /// Time between the compositor display timestamp and delivery to our queue (ms).
    /// This is an estimate of capture + scheduling latency, measured on the host.
    public let captureLatencyMs: Double
}

public struct ScreenCaptureConfiguration: Sendable, Equatable {
    public var displayID: CGDirectDisplayID
    public var width: Int
    public var height: Int
    public var fps: Double
    public var showCursor: Bool
    public var queueDepth: Int

    public init(displayID: CGDirectDisplayID, width: Int, height: Int, fps: Double, showCursor: Bool = true, queueDepth: Int = 3) {
        self.displayID = displayID
        self.width = width
        self.height = height
        self.fps = fps
        self.showCursor = showCursor
        self.queueDepth = queueDepth
    }
}

public enum ScreenCaptureError: Error, LocalizedError {
    case permissionDenied
    case displayNotFound(CGDirectDisplayID)
    case noVideoFormat
    case startFailed(String)

    public var errorDescription: String? {
        switch self {
        case .permissionDenied:
            return "Screen Recording permission is required. Grant it in System Settings > Privacy & Security > Screen & System Audio Recording."
        case .displayNotFound(let id):
            return "Display \(id) is not available to ScreenCaptureKit"
        case .noVideoFormat:
            return "ScreenCaptureKit did not provide a video format"
        case .startFailed(let detail):
            return "ScreenCaptureKit failed to start: \(detail)"
        }
    }
}

/// Captures a single display with ScreenCaptureKit and forwards CVPixelBuffers
/// without CPU conversions or copies.
public final class ScreenCaptureSession: NSObject, SCStreamOutput, SCStreamDelegate {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "Capture")
    private let configuration: ScreenCaptureConfiguration
    private let outputQueue = DispatchQueue(label: "app.fluentdisplay.capture.frames", qos: .userInitiated)

    private var stream: SCStream?
    private var pixelFormat: OSType = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange

    public var onFrame: ((CapturedFrame) -> Void)?
    public var onError: ((Error) -> Void)?
    public private(set) var framesDelivered: UInt64 = 0
    public private(set) var framesDropped: UInt64 = 0

    public init(configuration: ScreenCaptureConfiguration) {
        self.configuration = configuration
        super.init()
    }

    public static var hasPermission: Bool {
        CGPreflightScreenCaptureAccess()
    }

    /// Triggers the standard macOS permission prompt when needed.
    @discardableResult
    public static func requestPermission() -> Bool {
        if CGPreflightScreenCaptureAccess() { return true }
        return CGRequestScreenCaptureAccess()
    }

    /// Lists displays currently known to ScreenCaptureKit.
    public static func availableDisplays() async throws -> [SCDisplay] {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
        return content.displays
    }

    /// Starts capture. Tries a native NV12 pixel format first (no conversion for
    /// VideoToolbox) and falls back to BGRA when the OS refuses NV12.
    public func start() async throws {
        guard stream == nil else { return }
        guard ScreenCaptureSession.hasPermission else {
            throw ScreenCaptureError.permissionDenied
        }

        do {
            try await startStream(pixelFormat: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
        } catch {
            logger.warning("NV12 capture start failed (\(String(describing: error), privacy: .public)); retrying with BGRA")
            try await stopCaptureOnly()
            do {
                try await startStream(pixelFormat: kCVPixelFormatType_32BGRA)
            } catch {
                throw ScreenCaptureError.startFailed(String(describing: error))
            }
        }
        logger.info("Capture started: display=\(self.configuration.displayID) \(self.configuration.width)x\(self.configuration.height)@\(self.configuration.fps) format=\(Self.fourCC(self.pixelFormat), privacy: .public)")
    }

    private func startStream(pixelFormat: OSType) async throws {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
        guard let display = content.displays.first(where: { $0.displayID == configuration.displayID }) else {
            throw ScreenCaptureError.displayNotFound(configuration.displayID)
        }
        let filter = SCContentFilter(display: display, excludingWindows: [])
        let config = SCStreamConfiguration()
        config.width = configuration.width
        config.height = configuration.height
        config.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(max(1, Int(configuration.fps.rounded()))))
        config.queueDepth = max(2, min(8, configuration.queueDepth))
        config.pixelFormat = pixelFormat
        config.showsCursor = configuration.showCursor
        config.capturesAudio = false
        config.scalesToFit = false
        // Keep the full display; macOS scales the backing resolution if needed.
        config.colorSpaceName = CGColorSpace.sRGB

        let newStream = SCStream(filter: filter, configuration: config, delegate: self)
        try newStream.addStreamOutput(self, type: .screen, sampleHandlerQueue: outputQueue)
        do {
            try await newStream.startCapture()
        } catch {
            try? await newStream.stopCapture()
            throw error
        }
        self.pixelFormat = pixelFormat
        self.stream = newStream
    }

    private func stopCaptureOnly() async throws {
        if let stream {
            try? await stream.stopCapture()
        }
        stream = nil
    }

    public func stop() async {
        guard let stream else { return }
        self.stream = nil
        do {
            try await stream.stopCapture()
        } catch {
            logger.warning("stopCapture failed: \(String(describing: error), privacy: .public)")
        }
        logger.info("Capture stopped")
    }

    // MARK: - SCStreamOutput

    private static let timebase: mach_timebase_info_data_t = {
        var info = mach_timebase_info_data_t()
        mach_timebase_info(&info)
        return info
    }()

    public func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen else { return }
        guard let attachments = Self.frameAttachments(sampleBuffer),
              let statusRaw = (attachments[.status] as? NSNumber)?.intValue,
              let status = SCFrameStatus(rawValue: statusRaw) else {
            framesDropped &+= 1
            return
        }
        guard status == .complete else {
            // .idle / .started / .blank / .suspended are not renderable frames.
            if status != .idle { framesDropped &+= 1 }
            return
        }
        guard let imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            framesDropped &+= 1
            return
        }

        // ScreenCaptureKit reports the frame display time as a mach absolute time
        // (ticks) in the sample attachments. Convert it to seconds using the host timebase.
        var displayTimeSeconds: Double?
        if let ticks = (attachments[.displayTime] as? NSNumber)?.uint64Value, ticks > 0 {
            let info = Self.timebase
            displayTimeSeconds = Double(ticks) * Double(info.numer) / Double(info.denom) / 1_000_000_000.0
        }
        let pts: CMTime
        if let displayTimeSeconds {
            pts = CMTime(seconds: displayTimeSeconds, preferredTimescale: 90000)
        } else {
            pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        }
        let latencyMs: Double
        if let displayTimeSeconds {
            // Time between the scheduled display time and delivery to our callback queue.
            // ScreenCaptureKit may deliver slightly before the scheduled time; clamp at 0.
            latencyMs = max(0, (CACurrentMediaTime() - displayTimeSeconds) * 1000.0)
        } else {
            latencyMs = 0
        }
        framesDelivered &+= 1
        let frame = CapturedFrame(
            pixelBuffer: imageBuffer,
            presentationTime: pts,
            displayTime: displayTimeSeconds.map { CMTime(seconds: $0, preferredTimescale: 1_000_000_000) },
            captureLatencyMs: latencyMs
        )
        onFrame?(frame)
    }

    public func stream(_ stream: SCStream, didStopWithError error: Error) {
        logger.error("Capture stream stopped with error: \(String(describing: error), privacy: .public)")
        onError?(error)
    }

    private static func frameAttachments(_ sampleBuffer: CMSampleBuffer) -> [SCStreamFrameInfo: Any]? {
        guard let attachmentsArray = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
              let attachments = attachmentsArray.first else {
            return nil
        }
        return attachments
    }

    static func fourCC(_ code: OSType) -> String {
        let bytes: [UInt8] = [
            UInt8((code >> 24) & 0xFF),
            UInt8((code >> 16) & 0xFF),
            UInt8((code >> 8) & 0xFF),
            UInt8(code & 0xFF),
        ]
        return String(bytes: bytes, encoding: .ascii) ?? String(code)
    }
}
