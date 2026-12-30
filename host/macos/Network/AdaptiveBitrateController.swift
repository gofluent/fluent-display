import Foundation

/// Client feedback used by the adaptive bitrate controller.
public struct ClientFeedback: Sendable, Equatable {
    public var lossPercent: Double
    public var jitterMs: Double
    public var rttMs: Double
    public var fps: Double
    public var decodedFps: Double
    public var droppedFrames: Int
    public var queueLatencyMs: Double
    public var decoderLoadPercent: Double

    public init(lossPercent: Double = 0, jitterMs: Double = 0, rttMs: Double = 0, fps: Double = 0, decodedFps: Double = 0, droppedFrames: Int = 0, queueLatencyMs: Double = 0, decoderLoadPercent: Double = 0) {
        self.lossPercent = lossPercent
        self.jitterMs = jitterMs
        self.rttMs = rttMs
        self.fps = fps
        self.decodedFps = decodedFps
        self.droppedFrames = droppedFrames
        self.queueLatencyMs = queueLatencyMs
        self.decoderLoadPercent = decoderLoadPercent
    }

    public init(message: [String: Any]) {
        self.lossPercent = message.double("lossPercent") ?? 0
        self.jitterMs = message.double("jitterMs") ?? 0
        self.rttMs = message.double("rttMs") ?? 0
        self.fps = message.double("fps") ?? 0
        self.decodedFps = message.double("decodedFps") ?? 0
        self.droppedFrames = message.int("droppedFrames") ?? 0
        self.queueLatencyMs = message.double("queueLatencyMs") ?? 0
        self.decoderLoadPercent = message.double("decoderLoadPercent") ?? 0
    }
}

/// AIMD bitrate controller implementing the policy in docs/protocol.md section 4.
/// Bitrate is raised slowly (after a stable period) and lowered quickly, with a
/// minimum interval between changes to avoid oscillation.
public final class AdaptiveBitrateController {
    public private(set) var currentKbps: Int
    public let minKbps: Int
    public private(set) var maxKbps: Int

    private var lastChangeTime: Double = 0
    private var stableSince: Double = 0
    private var baselineRttMs: Double = 0
    private var healthyRttStreak = 0.0
    private let minimumChangeInterval: Double

    public init(minKbps: Int, maxKbps: Int, initialKbps: Int? = nil, minimumChangeInterval: Double = 1.0) {
        let clampedMin = max(500, minKbps)
        let clampedMax = max(clampedMin, maxKbps)
        self.minKbps = clampedMin
        self.maxKbps = clampedMax
        let initial = initialKbps ?? clampedMax
        self.currentKbps = max(clampedMin, min(clampedMax, initial))
        self.minimumChangeInterval = minimumChangeInterval
    }

    /// Feeds one feedback sample. Returns the new bitrate when it changed, nil otherwise.
    public func onFeedback(_ feedback: ClientFeedback, now: Double) -> Int? {
        guard now - lastChangeTime >= minimumChangeInterval else { return nil }

        // Establish a baseline RTT from healthy samples.
        if feedback.rttMs > 0 && feedback.lossPercent < 0.5 {
            if baselineRttMs == 0 {
                baselineRttMs = feedback.rttMs
            } else {
                baselineRttMs = baselineRttMs * 0.95 + feedback.rttMs * 0.05
            }
        }
        let rttThreshold = max(80.0, (baselineRttMs > 0 ? baselineRttMs * 2.0 : 80.0))
        let congestion = feedback.lossPercent > 3.0 || (feedback.rttMs > 0 && feedback.rttMs > rttThreshold)
        let mildLoss = feedback.lossPercent > 1.0
        let decoderOverload = feedback.decoderLoadPercent > 95.0 || (feedback.fps > 0 && feedback.decodedFps > 0 && feedback.decodedFps < feedback.fps * 0.85)

        if congestion || decoderOverload {
            let reduced = Int(Double(currentKbps) * 0.85)
            let newValue = max(minKbps, reduced)
            stableSince = now
            healthyRttStreak = 0
            if newValue != currentKbps {
                currentKbps = newValue
                lastChangeTime = now
                return newValue
            }
            return nil
        }
        if mildLoss {
            let reduced = Int(Double(currentKbps) * 0.92)
            let newValue = max(minKbps, reduced)
            stableSince = now
            healthyRttStreak = 0
            if newValue != currentKbps {
                currentKbps = newValue
                lastChangeTime = now
                return newValue
            }
            return nil
        }

        // Healthy sample: grow after a stable period.
        if feedback.lossPercent < 0.5 && (feedback.rttMs == 0 || feedback.rttMs < rttThreshold) {
            healthyRttStreak += minimumChangeInterval
            if healthyRttStreak >= 3.0 && currentKbps < maxKbps {
                let increased = max(currentKbps + 1, Int(Double(currentKbps) * 1.05))
                let newValue = min(maxKbps, increased)
                if newValue != currentKbps {
                    currentKbps = newValue
                    lastChangeTime = now
                    healthyRttStreak = 2.0 // keep growing at ~1 step per second
                    return newValue
                }
            }
        } else {
            healthyRttStreak = 0
        }
        return nil
    }

    /// Updates the ceiling, e.g. when the client sends a new quality profile.
    public func setRange(minKbps: Int, maxKbps: Int, currentKbps: Int? = nil) {
        let clampedMin = max(500, minKbps)
        let clampedMax = max(clampedMin, maxKbps)
        self.maxKbps = clampedMax
        let desired = currentKbps ?? self.currentKbps
        self.currentKbps = max(clampedMin, min(clampedMax, desired))
    }
}
