import Foundation

/// Length-prefixed JSON framing for the TCP control channel.
/// Frame: 4-byte big-endian length + UTF-8 JSON object.
public enum ControlFraming {
    public static let maxFrameSize = 65536

    public static func encode(_ message: [String: Any]) throws -> Data {
        let json = try JSONSerialization.data(withJSONObject: message, options: [])
        guard json.count <= maxFrameSize else {
            throw ControlProtocolError.frameTooLarge(json.count)
        }
        var frame = Data(capacity: 4 + json.count)
        let length = UInt32(json.count)
        frame.append(UInt8((length >> 24) & 0xFF))
        frame.append(UInt8((length >> 16) & 0xFF))
        frame.append(UInt8((length >> 8) & 0xFF))
        frame.append(UInt8(length & 0xFF))
        frame.append(json)
        return frame
    }

    /// Extracts all complete frames from the buffer, leaving any partial frame in place.
    public static func decodeFrames(from buffer: inout Data) throws -> [[String: Any]] {
        var messages: [[String: Any]] = []
        while buffer.count >= 4 {
            let b0 = UInt32(buffer[buffer.startIndex])
            let b1 = UInt32(buffer[buffer.startIndex + 1])
            let b2 = UInt32(buffer[buffer.startIndex + 2])
            let b3 = UInt32(buffer[buffer.startIndex + 3])
            let length = Int((b0 << 24) | (b1 << 16) | (b2 << 8) | b3)
            guard length > 0, length <= maxFrameSize else {
                throw ControlProtocolError.invalidLength(length)
            }
            guard buffer.count >= 4 + length else { break }
            let start = buffer.startIndex + 4
            let jsonData = buffer.subdata(in: start..<(start + length))
            let object = try JSONSerialization.jsonObject(with: jsonData, options: [])
            guard let dictionary = object as? [String: Any] else {
                throw ControlProtocolError.notAnObject
            }
            messages.append(dictionary)
            buffer.removeFirst(4 + length)
        }
        return messages
    }
}

public enum ControlProtocolError: Error, LocalizedError {
    case frameTooLarge(Int)
    case invalidLength(Int)
    case notAnObject

    public var errorDescription: String? {
        switch self {
        case .frameTooLarge(let size): return "Control frame too large (\(size) bytes)"
        case .invalidLength(let length): return "Invalid control frame length \(length)"
        case .notAnObject: return "Control frame JSON is not an object"
        }
    }
}

/// Convenience accessors for loosely typed JSON dictionaries.
public extension Dictionary where Key == String, Value == Any {
    func string(_ key: String) -> String? {
        if let value = self[key] as? String { return value }
        return nil
    }

    func int(_ key: String) -> Int? {
        if let value = self[key] as? Int { return value }
        if let value = self[key] as? NSNumber { return value.intValue }
        if let value = self[key] as? Double { return Int(value) }
        if let value = self[key] as? String { return Int(value) }
        return nil
    }

    func double(_ key: String) -> Double? {
        if let value = self[key] as? Double { return value }
        if let value = self[key] as? NSNumber { return value.doubleValue }
        if let value = self[key] as? Int { return Double(value) }
        if let value = self[key] as? String { return Double(value) }
        return nil
    }

    func bool(_ key: String) -> Bool? {
        if let value = self[key] as? Bool { return value }
        if let value = self[key] as? NSNumber { return value.boolValue }
        return nil
    }
}

public func monotonicMilliseconds() -> Double {
    ProcessInfo.processInfo.systemUptime * 1000.0
}

public func currentUnixMilliseconds() -> Int64 {
    Int64(Date().timeIntervalSince1970 * 1000.0)
}
