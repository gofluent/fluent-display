import Foundation
import CoreMedia
import CoreVideo
import QuartzCore
import VideoToolbox
import os

public enum VideoCodec: String, Codable, Sendable, CaseIterable {
    case h264
    case hevc

    public var rtpPayloadType: UInt8 {
        switch self {
        case .h264: return 96
        case .hevc: return 97
        }
    }

    public var formatDescriptionCodecType: CMVideoCodecType {
        switch self {
        case .h264: return kCMVideoCodecType_H264
        case .hevc: return kCMVideoCodecType_HEVC
        }
    }

    public var displayName: String {
        switch self {
        case .h264: return "H.264"
        case .hevc: return "HEVC"
        }
    }
}

public struct EncoderConfiguration: Codable, Sendable, Equatable {
    public var width: Int
    public var height: Int
    public var fps: Double
    public var bitrateKbps: Int
    public var codec: VideoCodec
    public var keyFrameIntervalSeconds: Double

    public init(width: Int, height: Int, fps: Double = 60, bitrateKbps: Int = 15000, codec: VideoCodec = .h264, keyFrameIntervalSeconds: Double = 2.0) {
        self.width = width
        self.height = height
        self.fps = fps
        self.bitrateKbps = bitrateKbps
        self.codec = codec
        self.keyFrameIntervalSeconds = keyFrameIntervalSeconds
    }

    public var isValid: Bool {
        width >= 640 && width <= 7680 && height >= 360 && height <= 4320 &&
        fps >= 24 && fps <= 240 && bitrateKbps >= 500 && bitrateKbps <= 100000
    }
}

/// One encoded access unit in AVCC form (length-prefixed NAL units).
public struct EncodedAccessUnit {
    public let nalUnits: [Data]
    public let parameterSets: [Data]
    public let isKeyframe: Bool
    public let presentationTime: CMTime
    public let encodeDurationMs: Double
    public let captureLatencyMs: Double
    public let byteCount: Int

    public init(nalUnits: [Data], parameterSets: [Data], isKeyframe: Bool, presentationTime: CMTime, encodeDurationMs: Double, captureLatencyMs: Double, byteCount: Int) {
        self.nalUnits = nalUnits
        self.parameterSets = parameterSets
        self.isKeyframe = isKeyframe
        self.presentationTime = presentationTime
        self.encodeDurationMs = encodeDurationMs
        self.captureLatencyMs = captureLatencyMs
        self.byteCount = byteCount
    }
}

public enum VideoEncoderError: Error, LocalizedError {
    case invalidConfiguration
    case hardwareEncoderUnavailable(VideoCodec)
    case sessionCreationFailed(OSStatus)
    case propertyFailed(String, OSStatus)
    case encodeFailed(OSStatus)

    public var errorDescription: String? {
        switch self {
        case .invalidConfiguration: return "Invalid encoder configuration"
        case .hardwareEncoderUnavailable(let codec): return "No hardware encoder available for \(codec.displayName)"
        case .sessionCreationFailed(let status): return "VTCompressionSessionCreate failed (\(status))"
        case .propertyFailed(let key, let status): return "Failed to set \(key) (\(status))"
        case .encodeFailed(let status): return "VTCompressionSessionEncodeFrame failed (\(status))"
        }
    }
}

/// Hardware H.264/HEVC encoder built on VideoToolbox with low-latency settings.
public final class VideoEncoder {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "Encoder")
    private let configuration: EncoderConfiguration
    private let onFrame: (EncodedAccessUnit) -> Void
    private let onError: ((Error) -> Void)?
    private let lock = NSLock()

    private var session: VTCompressionSession?
    private var currentParameterSets: [Data] = []
    private var pendingStartTimes: [Int64: (time: Double, captureMs: Double)] = [:]
    private var hardwareEncoder = false
    private var lowLatencyRateControl = false
    private var encodedFrames: UInt64 = 0
    private var encodedBytes: UInt64 = 0
    private var forceKeyframeRequested = false
    private var lastEncodeErrorLog: Double = 0

    public init(configuration: EncoderConfiguration,
                onFrame: @escaping (EncodedAccessUnit) -> Void,
                onError: ((Error) -> Void)? = nil) {
        self.configuration = configuration
        self.onFrame = onFrame
        self.onError = onError
    }

    public var usingHardwareEncoder: Bool {
        lock.lock(); defer { lock.unlock() }
        return hardwareEncoder
    }

    public var statistics: (frames: UInt64, bytes: UInt64) {
        lock.lock(); defer { lock.unlock() }
        return (encodedFrames, encodedBytes)
    }

    /// Returns YES if VideoToolbox lists a hardware encoder for the codec.
    public static func isHardwareEncoderAvailable(for codec: VideoCodec) -> Bool {
        var list: CFArray?
        let status = VTCopyVideoEncoderList(nil, &list)
        guard status == noErr, let encoders = list as? [[String: Any]] else { return false }
        let wanted = codec.formatDescriptionCodecType
        for entry in encoders {
            guard let codecType = entry[kVTVideoEncoderList_CodecType as String] as? NSNumber,
                  codecType.uint32Value == wanted else { continue }
            if let hw = entry[kVTVideoEncoderList_IsHardwareAccelerated as String] as? NSNumber, hw.boolValue {
                return true
            }
        }
        return false
    }

    public func start() throws {
        lock.lock()
        defer { lock.unlock() }
        guard session == nil else { return }
        guard configuration.isValid else { throw VideoEncoderError.invalidConfiguration }
        guard VideoEncoder.isHardwareEncoderAvailable(for: configuration.codec) else {
            throw VideoEncoderError.hardwareEncoderUnavailable(configuration.codec)
        }

        let baseSpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: true,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true,
        ]
        // Apple's recommendation for ultra-low-latency streaming (conferencing / cloud gaming):
        // low-latency rate control avoids large rate-control buffers and frame drops.
        let lowLatencySpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: true,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true,
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl: true,
        ]

        var newSession: VTCompressionSession?
        let refCon = Unmanaged.passUnretained(self).toOpaque()
        var status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: Int32(configuration.width),
            height: Int32(configuration.height),
            codecType: configuration.codec.formatDescriptionCodecType,
            encoderSpecification: lowLatencySpec as CFDictionary,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: VideoEncoder.outputCallback,
            refcon: refCon,
            compressionSessionOut: &newSession
        )
        if status == noErr && newSession != nil {
            lowLatencyRateControl = true
        } else {
            // Fall back to hardware encoding without the low-latency rate control spec.
            newSession = nil
            status = VTCompressionSessionCreate(
                allocator: kCFAllocatorDefault,
                width: Int32(configuration.width),
                height: Int32(configuration.height),
                codecType: configuration.codec.formatDescriptionCodecType,
                encoderSpecification: baseSpec as CFDictionary,
                imageBufferAttributes: nil,
                compressedDataAllocator: nil,
                outputCallback: VideoEncoder.outputCallback,
                refcon: refCon,
                compressionSessionOut: &newSession
            )
            lowLatencyRateControl = false
        }
        guard status == noErr, let created = newSession else {
            throw VideoEncoderError.sessionCreationFailed(status)
        }
        session = created

        applyDefaultProperties(to: created)
        let prepareStatus = VTCompressionSessionPrepareToEncodeFrames(created)
        if prepareStatus != noErr {
            VTCompressionSessionInvalidate(created)
            session = nil
            throw VideoEncoderError.sessionCreationFailed(prepareStatus)
        }

        // Verify hardware usage when the property is available.
        var hwProperty: CFTypeRef?
        let copyStatus = withUnsafeMutablePointer(to: &hwProperty) { pointer -> OSStatus in
            VTSessionCopyProperty(created, key: kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, allocator: kCFAllocatorDefault, valueOut: UnsafeMutableRawPointer(pointer))
        }
        if copyStatus == noErr, let flag = hwProperty as? NSNumber {
            hardwareEncoder = flag.boolValue
        } else if copyStatus == noErr, let flag = hwProperty as? Bool {
            hardwareEncoder = flag
        } else {
            hardwareEncoder = true // RequireHardwareAcceleratedVideoEncoder succeeded
        }
        logger.info("Encoder started: \(self.configuration.codec.displayName) \(self.configuration.width)x\(self.configuration.height)@\(self.configuration.fps) \(self.configuration.bitrateKbps) kbps hardware=\(self.hardwareEncoder) lowLatencyRateControl=\(self.lowLatencyRateControl)")
    }

    private func applyDefaultProperties(to session: VTCompressionSession) {
        setProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue, required: false)
        setProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse, required: true)
        setProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, NSNumber(value: 1), required: false)
        setProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, NSNumber(value: configuration.fps), required: false)
        setProperty(session, kVTCompressionPropertyKey_AverageBitRate, NSNumber(value: configuration.bitrateKbps * 1000), required: false)
        setProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, NSNumber(value: Int((configuration.fps * configuration.keyFrameIntervalSeconds).rounded())), required: false)
        setProperty(session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue, required: false)

        let profileLevel: CFString
        switch configuration.codec {
        case .h264:
            profileLevel = kVTProfileLevel_H264_High_AutoLevel
        case .hevc:
            profileLevel = kVTProfileLevel_HEVC_Main_AutoLevel
        }
        setProperty(session, kVTCompressionPropertyKey_ProfileLevel, profileLevel, required: true)
    }

    @discardableResult
    private func setProperty(_ session: VTCompressionSession, _ key: CFString, _ value: CFTypeRef, required: Bool) -> Bool {
        let status = VTSessionSetProperty(session, key: key, value: value)
        if status != noErr {
            let name = key as String
            if required {
                logger.error("Required encoder property \(name, privacy: .public) failed: \(status)")
            } else {
                logger.warning("Optional encoder property \(name, privacy: .public) failed: \(status)")
            }
        }
        return status == noErr
    }

    /// Encodes one pixel buffer. Safe to call from the capture queue only.
    public func encode(pixelBuffer: CVPixelBuffer, presentationTime: CMTime, captureLatencyMs: Double = 0, forceKeyframe: Bool = false) {
        lock.lock()
        guard let session else { lock.unlock(); return }
        let startTime = CACurrentMediaTime()
        lock.unlock()

        var frameProperties: CFDictionary?
        var shouldForce = forceKeyframe
        lock.lock()
        if forceKeyframeRequested { shouldForce = true; forceKeyframeRequested = false }
        lock.unlock()
        if shouldForce {
            frameProperties = [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary
        }

        lock.lock()
        pendingStartTimes[presentationTime.value] = (startTime, captureLatencyMs)
        if pendingStartTimes.count > 8 {
            // Drop stale latency bookkeeping entries (encoder failed to emit them).
            let oldest = pendingStartTimes.keys.sorted().prefix(pendingStartTimes.count - 8)
            for key in oldest { pendingStartTimes.removeValue(forKey: key) }
        }
        lock.unlock()

        var flagsOut = VTEncodeInfoFlags()
        // Use the C callback configured in VTCompressionSessionCreate (not the output-handler variant).
        let status = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: presentationTime,
            duration: .invalid,
            frameProperties: frameProperties,
            sourceFrameRefcon: nil,
            infoFlagsOut: &flagsOut
        )
        if status != noErr {
            lock.lock()
            pendingStartTimes.removeValue(forKey: presentationTime.value)
            lock.unlock()
            logger.error("VTCompressionSessionEncodeFrame failed: \(status)")
            onError?(VideoEncoderError.encodeFailed(status))
        }
    }

    public func requestKeyframe() {
        lock.lock()
        forceKeyframeRequested = true
        lock.unlock()
    }

    public func setBitrate(kbps: Int) {
        guard kbps > 0 else { return }
        lock.lock()
        let session = self.session
        lock.unlock()
        guard let session else { return }
        let status = VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AverageBitRate, value: NSNumber(value: kbps * 1000))
        if status != noErr {
            logger.warning("Bitrate update to \(kbps) kbps failed: \(status)")
        } else {
            logger.info("Encoder bitrate set to \(kbps) kbps")
        }
    }

    public func invalidate() {
        lock.lock()
        let session = self.session
        self.session = nil
        pendingStartTimes.removeAll()
        lock.unlock()
        if let session {
            // VTCompressionSessionInvalidate blocks until the encoder XPC service and the
            // output-callback queue have drained. Calling it synchronously from the main
            // thread (or from the callback queue) can deadlock. Tear the session down on a
            // background queue instead; pending frames are dropped, which is exactly the
            // low-latency teardown behaviour we want.
            DispatchQueue.global(qos: .utility).async {
                VTCompressionSessionInvalidate(session)
            }
        }
        logger.info("Encoder invalidated")
    }

    deinit {
        invalidate()
    }

    // MARK: - Output

    private static let outputCallback: VTCompressionOutputCallback = { refCon, _, status, flags, sampleBuffer in
        guard let refCon else { return }
        let encoder = Unmanaged<VideoEncoder>.fromOpaque(refCon).takeUnretainedValue()
        let pts = sampleBuffer.map { CMSampleBufferGetOutputPresentationTimeStamp($0) } ?? .invalid
        encoder.handleOutput(status: status, flags: flags, sampleBuffer: sampleBuffer, pts: pts)
    }

    private func handleOutput(status: OSStatus, flags: VTEncodeInfoFlags, sampleBuffer: CMSampleBuffer?, pts: CMTime) {
        if status != noErr {
            let now = CACurrentMediaTime()
            if now - lastEncodeErrorLog > 1.0 {
                lastEncodeErrorLog = now
                logger.error("Encoder output error status=\(status)")
            }
            onError?(VideoEncoderError.encodeFailed(status))
            return
        }
        if flags.contains(.frameDropped) {
            logger.debug("Encoder dropped a frame")
            return
        }
        guard let sampleBuffer, CMSampleBufferDataIsReady(sampleBuffer) else { return }
        guard let formatDescription = CMSampleBufferGetFormatDescription(sampleBuffer) else { return }

        let parameterSets = Self.parameterSets(from: formatDescription, codec: configuration.codec)
        if !parameterSets.isEmpty {
            lock.lock()
            currentParameterSets = parameterSets
            lock.unlock()
        }

        let isKeyframe = Self.isKeyframe(sampleBuffer)

        guard let blockBuffer = CMSampleBufferGetDataBuffer(sampleBuffer) else { return }
        var length = 0
        var dataPointer: UnsafeMutablePointer<Int8>?
        let status = CMBlockBufferGetDataPointer(blockBuffer, atOffset: 0, lengthAtOffsetOut: nil, totalLengthOut: &length, dataPointerOut: &dataPointer)
        guard status == kCMBlockBufferNoErr, let dataPointer, length > 0 else { return }
        let data = Data(bytes: dataPointer, count: length)
        let nalUnits = Self.parseAVCC(data: data, nalLengthSize: 4)
        guard !nalUnits.isEmpty else { return }

        lock.lock()
        let startInfo = pendingStartTimes.removeValue(forKey: pts.value)
        let parameterSetsSnapshot = currentParameterSets
        encodedFrames &+= 1
        encodedBytes &+= UInt64(length)
        lock.unlock()

        let encodeDurationMs = max(0, (CACurrentMediaTime() - (startInfo?.time ?? CACurrentMediaTime())) * 1000.0)
        let unit = EncodedAccessUnit(
            nalUnits: nalUnits,
            parameterSets: parameterSetsSnapshot,
            isKeyframe: isKeyframe,
            presentationTime: pts,
            encodeDurationMs: encodeDurationMs,
            captureLatencyMs: startInfo?.captureMs ?? 0,
            byteCount: length
        )
        onFrame(unit)
    }

    static func isKeyframe(_ sampleBuffer: CMSampleBuffer) -> Bool {
        guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[CFString: Any]],
              let first = attachments.first else {
            return false
        }
        if let notSync = first[kCMSampleAttachmentKey_NotSync] as? Bool {
            return !notSync
        }
        if let dependsOnOthers = first[kCMSampleAttachmentKey_DependsOnOthers] as? Bool {
            return !dependsOnOthers
        }
        return false
    }

    static func parseAVCC(data: Data, nalLengthSize: Int) -> [Data] {
        var result: [Data] = []
        var offset = 0
        let count = data.count
        guard nalLengthSize == 4 else { return [] }
        while offset + 4 <= count {
            let b0 = UInt32(data[data.startIndex + offset])
            let b1 = UInt32(data[data.startIndex + offset + 1])
            let b2 = UInt32(data[data.startIndex + offset + 2])
            let b3 = UInt32(data[data.startIndex + offset + 3])
            let nalLength = Int((b0 << 24) | (b1 << 16) | (b2 << 8) | b3)
            offset += 4
            guard nalLength > 0, offset + nalLength <= count else { break }
            let start = data.startIndex + offset
            result.append(data.subdata(in: start..<(start + nalLength)))
            offset += nalLength
        }
        return result
    }

    static func parameterSets(from formatDescription: CMFormatDescription, codec: VideoCodec) -> [Data] {
        var sets: [Data] = []
        var count = 0
        var nalLengthSize: Int32 = 0
        switch codec {
        case .h264:
            let status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(formatDescription, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &count, nalUnitHeaderLengthOut: &nalLengthSize)
            guard status == noErr, count > 0 else { return [] }
            for index in 0..<count {
                var pointer: UnsafePointer<UInt8>?
                var size = 0
                if CMVideoFormatDescriptionGetH264ParameterSetAtIndex(formatDescription, parameterSetIndex: index, parameterSetPointerOut: &pointer, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                   let pointer, size > 0 {
                    sets.append(Data(bytes: pointer, count: size))
                }
            }
        case .hevc:
            let status = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(formatDescription, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &count, nalUnitHeaderLengthOut: &nalLengthSize)
            guard status == noErr, count > 0 else { return [] }
            for index in 0..<count {
                var pointer: UnsafePointer<UInt8>?
                var size = 0
                if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(formatDescription, parameterSetIndex: index, parameterSetPointerOut: &pointer, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                   let pointer, size > 0 {
                    sets.append(Data(bytes: pointer, count: size))
                }
            }
        }
        return sets
    }
}
