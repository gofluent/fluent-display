import Foundation
import CoreMedia
import VideoEncoder

/// Packetizes encoded access units into RTP/AVP packets over UDP.
///
/// H.264 uses RFC 6184 single NAL unit + FU-A packets; HEVC uses RFC 7798
/// single NAL unit + FU packets. Parameter sets are repeated before every
/// keyframe so a client that joins late can decode immediately.
public final class RTPPacketizer {
    public static let defaultMaxPacketSize = 1400
    private static let fixedHeaderSize = 12

    private let ssrc: UInt32
    private let maxPacketSize: Int
    private var sequenceNumber: UInt16
    public private(set) var packetsCreated: UInt64 = 0
    public private(set) var bytesCreated: UInt64 = 0

    public init(ssrc: UInt32, initialSequence: UInt16 = UInt16.random(in: 0...UInt16.max), maxPacketSize: Int = RTPPacketizer.defaultMaxPacketSize) {
        self.ssrc = ssrc
        self.sequenceNumber = initialSequence
        self.maxPacketSize = max(600, min(1472, maxPacketSize))
    }

    public var ssrcValue: UInt32 { ssrc }

    /// Converts a CMTime presentation timestamp into the 90 kHz RTP clock.
    public static func rtpTimestamp(for pts: CMTime) -> UInt32 {
        let seconds = CMTimeGetSeconds(pts)
        guard seconds.isFinite, seconds >= 0 else { return 0 }
        return UInt32(truncatingIfNeeded: Int64((seconds * 90000.0).rounded()))
    }

    /// Packetizes one encoded access unit. Returns complete RTP packets ready to send.
    public func packetize(accessUnit: EncodedAccessUnit, codec: VideoCodec, rtpTimestamp: UInt32) -> [Data] {
        var nalUnits: [Data] = []
        if accessUnit.isKeyframe {
            nalUnits.append(contentsOf: accessUnit.parameterSets)
        }
        nalUnits.append(contentsOf: accessUnit.nalUnits)
        return packetize(nalUnits: nalUnits, codec: codec, rtpTimestamp: rtpTimestamp)
    }

    public func packetize(nalUnits: [Data], codec: VideoCodec, rtpTimestamp: UInt32) -> [Data] {
        var packets: [Data] = []
        packets.reserveCapacity(nalUnits.count + 4)
        let payloadType = codec.rtpPayloadType
        let maxPayload = maxPacketSize - Self.fixedHeaderSize

        for (nalIndex, nal) in nalUnits.enumerated() {
            let isLastNal = nalIndex == nalUnits.count - 1
            guard !nal.isEmpty else { continue }
            if nal.count <= maxPayload {
                packets.append(makePacket(payload: nal, marker: isLastNal, payloadType: payloadType, timestamp: rtpTimestamp))
                continue
            }
            switch codec {
            case .h264:
                packets.append(contentsOf: fragmentH264(nal, maxPayload: maxPayload, payloadType: payloadType, timestamp: rtpTimestamp, markerOnLast: isLastNal))
            case .hevc:
                packets.append(contentsOf: fragmentHEVC(nal, maxPayload: maxPayload, payloadType: payloadType, timestamp: rtpTimestamp, markerOnLast: isLastNal))
            }
        }
        packetsCreated &+= UInt64(packets.count)
        for packet in packets { bytesCreated &+= UInt64(packet.count) }
        return packets
    }

    private func fragmentH264(_ nal: Data, maxPayload: Int, payloadType: UInt8, timestamp: UInt32, markerOnLast: Bool) -> [Data] {
        let nalHeader = nal[nal.startIndex]
        let indicator = (nalHeader & 0xE0) | 28 // FU-A
        let nalType = nalHeader & 0x1F
        let fragmentSize = maxPayload - 2
        var packets: [Data] = []
        var offset = 1
        while offset < nal.count {
            let end = min(offset + fragmentSize, nal.count)
            var payload = Data(capacity: 2 + (end - offset))
            payload.append(indicator)
            var fuHeader = nalType
            if offset == 1 { fuHeader |= 0x80 } // Start
            if end == nal.count { fuHeader |= 0x40 } // End
            payload.append(fuHeader)
            payload.append(nal.subdata(in: (nal.startIndex + offset)..<(nal.startIndex + end)))
            let isLast = end == nal.count
            packets.append(makePacket(payload: payload, marker: markerOnLast && isLast, payloadType: payloadType, timestamp: timestamp))
            offset = end
        }
        return packets
    }

    private func fragmentHEVC(_ nal: Data, maxPayload: Int, payloadType: UInt8, timestamp: UInt32, markerOnLast: Bool) -> [Data] {
        guard nal.count >= 2 else { return [] }
        let b0 = nal[nal.startIndex]
        let b1 = nal[nal.startIndex + 1]
        let nalType = (b0 >> 1) & 0x3F
        let fuB0: UInt8 = (b0 & 0x81) | (49 << 1)
        let fragmentSize = maxPayload - 3
        var packets: [Data] = []
        var offset = 2
        while offset < nal.count {
            let end = min(offset + fragmentSize, nal.count)
            var payload = Data(capacity: 3 + (end - offset))
            payload.append(fuB0)
            payload.append(b1)
            var fuHeader = nalType
            if offset == 2 { fuHeader |= 0x80 }
            if end == nal.count { fuHeader |= 0x40 }
            payload.append(fuHeader)
            payload.append(nal.subdata(in: (nal.startIndex + offset)..<(nal.startIndex + end)))
            let isLast = end == nal.count
            packets.append(makePacket(payload: payload, marker: markerOnLast && isLast, payloadType: payloadType, timestamp: timestamp))
            offset = end
        }
        return packets
    }

    private func makePacket(payload: Data, marker: Bool, payloadType: UInt8, timestamp: UInt32) -> Data {
        var packet = Data(capacity: Self.fixedHeaderSize + payload.count)
        packet.append(0x80) // V=2, P=0, X=0, CC=0
        packet.append((marker ? 0x80 : 0x00) | (payloadType & 0x7F))
        let seq = sequenceNumber
        sequenceNumber &+= 1
        packet.append(UInt8((seq >> 8) & 0xFF))
        packet.append(UInt8(seq & 0xFF))
        packet.append(UInt8((timestamp >> 24) & 0xFF))
        packet.append(UInt8((timestamp >> 16) & 0xFF))
        packet.append(UInt8((timestamp >> 8) & 0xFF))
        packet.append(UInt8(timestamp & 0xFF))
        packet.append(UInt8((ssrc >> 24) & 0xFF))
        packet.append(UInt8((ssrc >> 16) & 0xFF))
        packet.append(UInt8((ssrc >> 8) & 0xFF))
        packet.append(UInt8(ssrc & 0xFF))
        packet.append(payload)
        return packet
    }
}
