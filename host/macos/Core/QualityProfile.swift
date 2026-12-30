import Foundation
import VideoEncoder

/// A complete client stream request (wire format of the `start` / `config` messages).
public struct StreamRequest: Codable, Sendable, Equatable {
    public var width: Int
    public var height: Int
    public var fps: Double
    public var codec: VideoCodec
    public var bitrateKbps: Int
    public var maxBitrateKbps: Int
    public var hiDPI: Bool
    public var showCursor: Bool

    public init(width: Int, height: Int, fps: Double, codec: VideoCodec, bitrateKbps: Int, maxBitrateKbps: Int, hiDPI: Bool = false, showCursor: Bool = true) {
        self.width = width
        self.height = height
        self.fps = fps
        self.codec = codec
        self.bitrateKbps = bitrateKbps
        self.maxBitrateKbps = maxBitrateKbps
        self.hiDPI = hiDPI
        self.showCursor = showCursor
    }

    /// Merges a protocol message on top of this request. Invalid values are ignored.
    public func merging(message: [String: Any]) -> StreamRequest {
        var result = self
        if let width = message.int("width"), width >= 640, width <= 3840 { result.width = width }
        if let height = message.int("height"), height >= 360, height <= 2160 { result.height = height }
        if let fps = message.double("fps"), fps >= 24, fps <= 120 { result.fps = fps }
        if let codecString = message.string("codec"), let codec = VideoCodec(rawValue: codecString.lowercased()) { result.codec = codec }
        if let bitrate = message.int("bitrateKbps"), bitrate >= 500, bitrate <= 100000 { result.bitrateKbps = bitrate }
        if let maxBitrate = message.int("maxBitrateKbps"), maxBitrate >= 500, maxBitrate <= 100000 { result.maxBitrateKbps = maxBitrate }
        if let hiDPI = message.bool("hiDPI") { result.hiDPI = hiDPI }
        if let cursor = message.bool("showCursor") { result.showCursor = cursor }
        if result.maxBitrateKbps < result.bitrateKbps { result.maxBitrateKbps = result.bitrateKbps }
        return result
    }

    public var displaySignature: String {
        "\(width)x\(height)@\(Int(fps.rounded()))-\(codec.rawValue)-\(hiDPI)-\(showCursor)"
    }

    public var defaultMinKbps: Int {
        // Minimum bitrate for the controller: 1 Mbps or the starting bitrate if lower.
        min(1000, bitrateKbps)
    }
}

/// Quality profiles from the product specification (initial values).
public enum QualityProfile: String, CaseIterable, Codable, Sendable, Identifiable {
    case lowLatency
    case balanced
    case highQuality
    case batterySaver

    public var id: String { rawValue }

    public var displayName: String {
        switch self {
        case .lowLatency: return "Low Latency"
        case .balanced: return "Balanced"
        case .highQuality: return "High Quality"
        case .batterySaver: return "Battery Saver"
        }
    }

    public var summary: String {
        switch self {
        case .lowLatency: return "720p · 60 FPS · 8–15 Mbps"
        case .balanced: return "720p · 60 FPS · 12–20 Mbps"
        case .highQuality: return "1440p · 60 FPS · 25–50 Mbps"
        case .batterySaver: return "720p · 30 FPS · 3–8 Mbps"
        }
    }

    public func request(codec: VideoCodec = .h264) -> StreamRequest {
        switch self {
        case .lowLatency:
            return StreamRequest(width: 1280, height: 720, fps: 60, codec: codec, bitrateKbps: 8000, maxBitrateKbps: 15000)
        case .balanced:
            return StreamRequest(width: 1280, height: 720, fps: 60, codec: codec, bitrateKbps: 12000, maxBitrateKbps: 20000)
        case .highQuality:
            return StreamRequest(width: 2560, height: 1440, fps: 60, codec: codec, bitrateKbps: 25000, maxBitrateKbps: 50000)
        case .batterySaver:
            return StreamRequest(width: 1280, height: 720, fps: 30, codec: codec, bitrateKbps: 3500, maxBitrateKbps: 8000)
        }
    }
}
