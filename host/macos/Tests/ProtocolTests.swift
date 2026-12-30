import XCTest
import CoreMedia
@testable import HostNetwork
@testable import HostCore
import VideoEncoder

final class ProtocolTests: XCTestCase {
    func testFrameRoundTrip() throws {
        let message: [String: Any] = ["type": "hello", "protocol": 1, "clientName": "Test", "udpPort": 47801]
        var buffer = try ControlFraming.encode(message)
        // Two frames in one buffer plus a partial third frame.
        buffer.append(try ControlFraming.encode(["type": "ping", "id": 7, "t": 1234.5]))
        let third = try ControlFraming.encode(["type": "keyframe"])
        buffer.append(third.prefix(5))

        let messages = try ControlFraming.decodeFrames(from: &buffer)
        XCTAssertEqual(messages.count, 2)
        XCTAssertEqual(messages[0]["type"] as? String, "hello")
        XCTAssertEqual(messages[0]["protocol"] as? Int, 1)
        XCTAssertEqual(messages[1]["type"] as? String, "ping")
        XCTAssertEqual(messages[1]["id"] as? Int, 7)
        XCTAssertFalse(buffer.isEmpty)

        buffer.append(third.dropFirst(5))
        let rest = try ControlFraming.decodeFrames(from: &buffer)
        XCTAssertEqual(rest.count, 1)
        XCTAssertEqual(rest[0]["type"] as? String, "keyframe")
        XCTAssertTrue(buffer.isEmpty)
    }

    func testInvalidLengthRejected() {
        var buffer = Data([0xFF, 0xFF, 0xFF, 0xFF])
        XCTAssertThrowsError(try ControlFraming.decodeFrames(from: &buffer))
    }

    func testStreamRequestMerging() {
        let base = QualityProfile.balanced.request(codec: .h264)
        let merged = base.merging(message: [
            "width": 2560, "height": 1440, "fps": 30, "codec": "hevc",
            "bitrateKbps": 20000, "maxBitrateKbps": 50000,
        ])
        XCTAssertEqual(merged.width, 2560)
        XCTAssertEqual(merged.height, 1440)
        XCTAssertEqual(merged.fps, 30)
        XCTAssertEqual(merged.codec, .hevc)
        XCTAssertEqual(merged.bitrateKbps, 20000)
        XCTAssertEqual(merged.maxBitrateKbps, 50000)
    }

    func testStreamRequestMergingClampsAndRejectsInvalid() {
        let base = QualityProfile.balanced.request()
        let merged = base.merging(message: ["width": 100, "fps": 500, "bitrateKbps": -5, "maxBitrateKbps": 1000])
        XCTAssertEqual(merged.width, base.width)
        XCTAssertEqual(merged.fps, base.fps)
        XCTAssertEqual(merged.bitrateKbps, base.bitrateKbps)
        XCTAssertGreaterThanOrEqual(merged.maxBitrateKbps, merged.bitrateKbps)
    }

    func testQualityProfiles() {
        // 720p60 is the preferred default (validated as better/smoother than 1080p on the target laptop).
        XCTAssertEqual(QualityProfile.lowLatency.request().width, 1280)
        XCTAssertEqual(QualityProfile.lowLatency.request().height, 720)
        XCTAssertEqual(QualityProfile.balanced.request().width, 1280)
        XCTAssertEqual(QualityProfile.balanced.request().height, 720)
        XCTAssertEqual(QualityProfile.balanced.request().fps, 60)
        XCTAssertEqual(QualityProfile.highQuality.request().height, 1440)
        XCTAssertEqual(QualityProfile.batterySaver.request().fps, 30)
        XCTAssertEqual(QualityProfile.batterySaver.request().maxBitrateKbps, 8000)
    }

    func testRTPPacketizeSingleNalAndMarker() {
        let packetizer = RTPPacketizer(ssrc: 0x11223344, initialSequence: 100, maxPacketSize: 1400)
        let nal = Data([0x65, 0x01, 0x02, 0x03]) // IDR single NAL
        let unit = EncodedAccessUnit(nalUnits: [nal], parameterSets: [], isKeyframe: true, presentationTime: CMTime(value: 90000, timescale: 90000), encodeDurationMs: 1, captureLatencyMs: 1, byteCount: nal.count)
        let packets = packetizer.packetize(accessUnit: unit, codec: .h264, rtpTimestamp: 90000)
        XCTAssertEqual(packets.count, 1)
        let packet = [UInt8](packets[0])
        XCTAssertEqual(packet[0], 0x80)
        XCTAssertEqual(packet[1] & 0x80, 0x80) // marker
        XCTAssertEqual(packet[1] & 0x7F, 96)
        XCTAssertEqual((Int(packet[2]) << 8) | Int(packet[3]), 100)
        XCTAssertEqual(Array(packet[12...]), [0x65, 0x01, 0x02, 0x03])
    }

    func testH264FUAReassembly() {
        let packetizer = RTPPacketizer(ssrc: 0xAABBCCDD, initialSequence: 0, maxPacketSize: 600)
        var original = Data([0x65, 0x88, 0x84])
        original.append(Data((0..<2000).map { UInt8($0 & 0xFF) }))
        let unit = EncodedAccessUnit(nalUnits: [original], parameterSets: [], isKeyframe: true, presentationTime: .zero, encodeDurationMs: 0, captureLatencyMs: 0, byteCount: original.count)
        let packets = packetizer.packetize(accessUnit: unit, codec: .h264, rtpTimestamp: 0)
        XCTAssertGreaterThan(packets.count, 1)
        // Reassemble
        var rebuilt = Data()
        var fuBuffer = Data()
        var seqExpected = 0
        for (index, data) in packets.enumerated() {
            let bytes = [UInt8](data)
            let seq = (Int(bytes[2]) << 8) | Int(bytes[3])
            XCTAssertEqual(seq, seqExpected)
            seqExpected += 1
            XCTAssertEqual(bytes[0], 0x80)
            let marker = (bytes[1] & 0x80) != 0
            XCTAssertEqual(marker, index == packets.count - 1)
            XCTAssertEqual(bytes[1] & 0x7F, 96)
            let payload = [UInt8](bytes[12...])
            let type = payload[0] & 0x1F
            XCTAssertEqual(type, 28)
            let fuHeader = payload[1]
            let start = (fuHeader & 0x80) != 0
            let end = (fuHeader & 0x40) != 0
            if start {
                fuBuffer = Data([(payload[0] & 0xE0) | (fuHeader & 0x1F)])
            }
            fuBuffer.append(contentsOf: payload[2...])
            if end {
                rebuilt = fuBuffer
                fuBuffer = Data()
            }
        }
        XCTAssertEqual(rebuilt, original)
    }

    func testHEVCFUReassembly() {
        let packetizer = RTPPacketizer(ssrc: 0x01020304, initialSequence: 5, maxPacketSize: 400)
        var original = Data([0x26, 0x01, 0xAF]) // IDR_W_RADL type 19: (19<<1)=0x26
        original.append(Data((0..<1500).map { UInt8($0 & 0xFF) }))
        let unit = EncodedAccessUnit(nalUnits: [original], parameterSets: [], isKeyframe: true, presentationTime: .zero, encodeDurationMs: 0, captureLatencyMs: 0, byteCount: original.count)
        let packets = packetizer.packetize(accessUnit: unit, codec: .hevc, rtpTimestamp: 0)
        XCTAssertGreaterThan(packets.count, 1)
        var rebuilt = Data()
        var fuBuffer = Data()
        for (index, data) in packets.enumerated() {
            let bytes = [UInt8](data)
            XCTAssertEqual(bytes[1] & 0x7F, 97)
            XCTAssertEqual((bytes[1] & 0x80) != 0, index == packets.count - 1)
            let payload = [UInt8](bytes[12...])
            let payloadType = (payload[0] >> 1) & 0x3F
            XCTAssertEqual(payloadType, 49)
            let fuHeader = payload[2]
            let start = (fuHeader & 0x80) != 0
            let end = (fuHeader & 0x40) != 0
            if start {
                let originalB0 = (payload[0] & 0x81) | ((fuHeader & 0x3F) << 1)
                fuBuffer = Data([originalB0, payload[1]])
            }
            fuBuffer.append(contentsOf: payload[3...])
            if end {
                rebuilt = fuBuffer
                fuBuffer = Data()
            }
        }
        XCTAssertEqual(rebuilt, original)
    }

    func testKeyframeIncludesParameterSetsFirst() {
        let packetizer = RTPPacketizer(ssrc: 1, initialSequence: 0, maxPacketSize: 1400)
        let sps = Data([0x67, 0x42, 0x00, 0x1F])
        let pps = Data([0x68, 0xCE, 0x3C, 0x80])
        let idr = Data([0x65, 0x88, 0x84])
        let unit = EncodedAccessUnit(nalUnits: [idr], parameterSets: [sps, pps], isKeyframe: true, presentationTime: .zero, encodeDurationMs: 0, captureLatencyMs: 0, byteCount: 11)
        let packets = packetizer.packetize(accessUnit: unit, codec: .h264, rtpTimestamp: 0)
        XCTAssertEqual(packets.count, 3)
        XCTAssertEqual(Array(packets[0].dropFirst(12)), [UInt8](sps))
        XCTAssertEqual(Array(packets[1].dropFirst(12)), [UInt8](pps))
        XCTAssertEqual(Array(packets[2].dropFirst(12)), [UInt8](idr))
        XCTAssertEqual(packets[2][1] & 0x80, 0x80)
        XCTAssertEqual(packets[0][1] & 0x80, 0x00)
    }

    func testAdaptiveBitrateDecreasesOnLoss() {
        let controller = AdaptiveBitrateController(minKbps: 1000, maxKbps: 20000, initialKbps: 15000, minimumChangeInterval: 1.0)
        let reduced = controller.onFeedback(ClientFeedback(lossPercent: 5.0), now: 10.0)
        XCTAssertEqual(reduced, 12750)
        XCTAssertEqual(controller.currentKbps, 12750)
        // Within the change interval no further change is made.
        XCTAssertNil(controller.onFeedback(ClientFeedback(lossPercent: 10.0), now: 10.5))
    }

    func testAdaptiveBitrateRecoversSlowly() {
        let controller = AdaptiveBitrateController(minKbps: 1000, maxKbps: 20000, initialKbps: 10000, minimumChangeInterval: 1.0)
        XCTAssertNil(controller.onFeedback(ClientFeedback(lossPercent: 0.0, rttMs: 5.0), now: 1.0))
        XCTAssertNil(controller.onFeedback(ClientFeedback(lossPercent: 0.0, rttMs: 5.0), now: 2.0))
        let increased = controller.onFeedback(ClientFeedback(lossPercent: 0.0, rttMs: 5.0), now: 3.0)
        XCTAssertEqual(increased, 10500)
    }

    func testAdaptiveBitrateRespectsMinimum() {
        let controller = AdaptiveBitrateController(minKbps: 1000, maxKbps: 15000, initialKbps: 1200, minimumChangeInterval: 0)
        let first = controller.onFeedback(ClientFeedback(lossPercent: 50.0), now: 1.0)
        XCTAssertEqual(first, 1020)
        let second = controller.onFeedback(ClientFeedback(lossPercent: 50.0), now: 2.0)
        XCTAssertEqual(second, 1000)
        XCTAssertNil(controller.onFeedback(ClientFeedback(lossPercent: 50.0), now: 3.0))
        XCTAssertEqual(controller.currentKbps, 1000)
    }

    func testAdaptiveBitrateRTTTriggersReduction() {
        let controller = AdaptiveBitrateController(minKbps: 1000, maxKbps: 30000, initialKbps: 20000, minimumChangeInterval: 0)
        // Establish a low baseline RTT.
        _ = controller.onFeedback(ClientFeedback(lossPercent: 0, rttMs: 10), now: 1.0)
        // RTT spike above max(80, 2x baseline) triggers reduction even without loss.
        let result = controller.onFeedback(ClientFeedback(lossPercent: 0, rttMs: 120), now: 2.0)
        XCTAssertEqual(result, 17000)
    }
}
