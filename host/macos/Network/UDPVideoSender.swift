import Foundation
import Darwin
import os

/// Sends RTP packets over a connected UDP socket (IPv4 or IPv6).
public final class UDPVideoSender {
    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "VideoSender")
    private var fd: Int32 = -1
    private var destination = sockaddr_storage()
    private var destinationLength: socklen_t = 0
    private let lock = NSLock()

    public private(set) var packetsSent: UInt64 = 0
    public private(set) var bytesSent: UInt64 = 0
    public private(set) var sendFailures: UInt64 = 0
    public private(set) var destinationDescription: String = ""

    public init() {}

    public func connect(host: String, port: UInt16) throws {
        close()
        var hints = addrinfo()
        hints.ai_family = AF_UNSPEC
        hints.ai_socktype = SOCK_DGRAM
        hints.ai_protocol = IPPROTO_UDP
        var result: UnsafeMutablePointer<addrinfo>?
        let status = getaddrinfo(host, String(port), &hints, &result)
        guard status == 0, let first = result else {
            throw NSError(domain: "FluentDisplay.UDP", code: Int(status), userInfo: [NSLocalizedDescriptionKey: "Cannot resolve \(host):\(port): \(String(cString: gai_strerror(status)))"])
        }
        defer { freeaddrinfo(result) }

        var lastError: Int32 = 0
        var current: UnsafeMutablePointer<addrinfo>? = first
        while let info = current {
            let socketFD = socket(info.pointee.ai_family, info.pointee.ai_socktype, info.pointee.ai_protocol)
            if socketFD >= 0 {
                var sendBufferSize: Int32 = 4 * 1024 * 1024
                setsockopt(socketFD, SOL_SOCKET, SO_SNDBUF, &sendBufferSize, socklen_t(MemoryLayout<Int32>.size))
                if info.pointee.ai_family == AF_INET6 {
                    var v6only: Int32 = 1
                    setsockopt(socketFD, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, socklen_t(MemoryLayout<Int32>.size))
                }
                if Darwin.connect(socketFD, info.pointee.ai_addr, info.pointee.ai_addrlen) == 0 {
                    self.fd = socketFD
                    memcpy(&self.destination, info.pointee.ai_addr, Int(info.pointee.ai_addrlen))
                    self.destinationLength = info.pointee.ai_addrlen
                    self.destinationDescription = "\(host):\(port)"
                    logger.info("Video sender connected to \(self.destinationDescription, privacy: .public)")
                    return
                }
                lastError = errno
                Darwin.close(socketFD)
            } else {
                lastError = errno
            }
            current = info.pointee.ai_next
        }
        throw NSError(domain: "FluentDisplay.UDP", code: Int(lastError), userInfo: [NSLocalizedDescriptionKey: "Cannot connect UDP socket to \(host):\(port): \(String(cString: strerror(lastError)))"])
    }

    /// Sends all packets; drops packets when the kernel buffer is full (no blocking).
    public func send(_ packets: [Data]) {
        lock.lock()
        let socketFD = fd
        lock.unlock()
        guard socketFD >= 0 else { return }
        var sent = 0
        var bytes = 0
        var failures = 0
        // Light pacing: spread large bursts (keyframes / scene changes) over a tiny budget
        // (~2 ms) instead of dumping dozens of UDP datagrams back-to-back into Wi-Fi queues.
        let paceMicros: UInt32 = packets.count > 4 ? UInt32(min(200, 2000 / packets.count)) : 0
        for (index, packet) in packets.enumerated() {
            if paceMicros > 0 && index > 0 { usleep(paceMicros) }
            let result = packet.withUnsafeBytes { raw -> Int in
                Darwin.send(socketFD, raw.baseAddress, raw.count, MSG_DONTWAIT)
            }
            if result == packet.count {
                sent += 1
                bytes += result
            } else {
                failures += 1
            }
        }
        lock.lock()
        packetsSent &+= UInt64(sent)
        bytesSent &+= UInt64(bytes)
        sendFailures &+= UInt64(failures)
        lock.unlock()
    }

    public func takeCounters() -> (packets: UInt64, bytes: UInt64, failures: UInt64) {
        lock.lock(); defer { lock.unlock() }
        let result = (packetsSent, bytesSent, sendFailures)
        packetsSent = 0
        bytesSent = 0
        sendFailures = 0
        return result
    }

    public func close() {
        lock.lock()
        let socketFD = fd
        fd = -1
        lock.unlock()
        if socketFD >= 0 {
            Darwin.close(socketFD)
        }
        destinationLength = 0
        destinationDescription = ""
    }

    deinit {
        close()
    }
}
