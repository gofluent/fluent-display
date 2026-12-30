import Foundation
import CoreGraphics
import os
@_exported import VirtualDisplayBridge

/// Configuration for the virtual display created through the private CGVirtualDisplay API.
public struct VirtualDisplayConfiguration: Codable, Sendable, Equatable {
    public var width: Int
    public var height: Int
    public var refreshRate: Double
    public var hiDPI: Bool
    public var name: String

    public init(width: Int, height: Int, refreshRate: Double = 60, hiDPI: Bool = false, name: String = "Fluent Display") {
        self.width = width
        self.height = height
        self.refreshRate = refreshRate
        self.hiDPI = hiDPI
        self.name = name
    }

    public static let `default` = VirtualDisplayConfiguration(width: 1920, height: 1080, refreshRate: 60)

    /// Point size reported to macOS (roughly 110 PPI is typical for laptop panels).
    var sizeInMillimeters: CGSize {
        let widthMM = Double(width) / 110.0 * 25.4
        let heightMM = Double(height) / 110.0 * 25.4
        return CGSize(width: widthMM, height: heightMM)
    }
}

public enum VirtualDisplayError: Error, LocalizedError, Sendable {
    case apiUnavailable(String)
    case creationFailed(String)
    case applySettingsFailed(String)
    case invalidConfiguration(String)
    case displayDidNotComeOnline(CGDirectDisplayID)

    public var errorDescription: String? {
        switch self {
        case .apiUnavailable(let detail): return "Virtual display API unavailable: \(detail)"
        case .creationFailed(let detail): return "Virtual display creation failed: \(detail)"
        case .applySettingsFailed(let detail): return "Virtual display configuration failed: \(detail)"
        case .invalidConfiguration(let detail): return "Invalid virtual display configuration: \(detail)"
        case .displayDidNotComeOnline(let id): return "Virtual display \(id) did not become online within 3 seconds"
        }
    }
}

/// Manages the lifecycle of a single CGVirtualDisplay.
///
/// This is the only Swift type that depends on the private API; the actual
/// Objective-C runtime calls live in `FDVirtualDisplayBridge.m`.
public final class VirtualDisplayController {
    public static let vendorID: UInt32 = 0xF1D1
    public static let productID: UInt32 = 0x0001
    public static let serialNumber: UInt32 = 0x0001

    /// CoreGraphics can reject re-creating a virtual display with an identity that was
    /// just removed in the same process. Each new display gets a fresh serial number.
    private static let serialLock = NSLock()
    private static var serialCounter: UInt32 = 0
    private static func nextSerialNumber() -> UInt32 {
        serialLock.lock(); defer { serialLock.unlock() }
        serialCounter &+= 1
        return serialNumber &+ serialCounter
    }

    private let logger = Logger(subsystem: "app.fluentdisplay.host", category: "VirtualDisplay")
    private let configuration: VirtualDisplayConfiguration
    private let queue: DispatchQueue
    private var handle: FDVirtualDisplayHandle?
    public private(set) var displayID: CGDirectDisplayID?
    public private(set) var didReceiveTermination = false

    public init(configuration: VirtualDisplayConfiguration, queue: DispatchQueue = DispatchQueue.main) {
        self.configuration = configuration
        self.queue = queue
    }

    public static var isSupported: Bool {
        FDVirtualDisplayHandle.isSupported()
    }

    public static var availabilityDescription: String {
        FDVirtualDisplayHandle.availabilityDescription()
    }

    /// Waits briefly while keeping the main run loop responsive when called on the main thread
    /// (CoreDisplay delivers display removal notifications through the run loop in-process).
    private static func waitBriefly() {
        if Thread.isMainThread {
            RunLoop.current.run(until: Date().addingTimeInterval(0.02))
        } else {
            usleep(20_000)
        }
    }

    private static func isDisplayOnline(_ id: CGDirectDisplayID) -> Bool {
        var ids = [CGDirectDisplayID](repeating: 0, count: 32)
        var count: UInt32 = 0
        CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
        return ids.prefix(Int(count)).contains(id)
    }

    /// Creates the virtual display and waits until CoreGraphics reports it online.
    ///
    /// macOS processes virtual display removal/creation asynchronously in CoreDisplay.
    /// When a display was just removed, creation with the same identity can be rejected
    /// transiently, so we retry a few times before giving up.
    @discardableResult
    public func create() throws -> CGDirectDisplayID {
        if let existing = displayID, handle != nil {
            return existing
        }
        guard VirtualDisplayController.isSupported else {
            throw VirtualDisplayError.apiUnavailable(VirtualDisplayController.availabilityDescription)
        }
        let config = configuration
        guard config.width >= 640, config.width <= 7680,
              config.height >= 360, config.height <= 4320,
              config.refreshRate >= 24, config.refreshRate <= 240 else {
            throw VirtualDisplayError.invalidConfiguration(
                "width=\(config.width) height=\(config.height) refresh=\(config.refreshRate)")
        }

        let scale = config.hiDPI ? 2 : 1
        let maxWide = UInt32(config.width * scale)
        let maxHigh = UInt32(config.height * scale)

        let modes = Self.buildModes(for: config)
        guard !modes.isEmpty else {
            throw VirtualDisplayError.invalidConfiguration("no display modes")
        }
        var specs = modes.map { mode -> FDVirtualDisplayModeSpec in
            FDVirtualDisplayModeSpec(
                width: UInt32(mode.width),
                height: UInt32(mode.height),
                refreshRate: mode.refreshRate,
                transferFunction: 0
            )
        }

        var lastFailure: VirtualDisplayError = .creationFailed("unknown error")
        let maxAttempts = 8
        for attempt in 1...maxAttempts {
            let newHandle: FDVirtualDisplayHandle? = FDVirtualDisplayHandle(
                name: config.name,
                maxPixelsWide: maxWide,
                maxPixelsHigh: maxHigh,
                sizeInMillimeters: config.sizeInMillimeters,
                vendorID: VirtualDisplayController.vendorID,
                productID: VirtualDisplayController.productID,
                serialNum: VirtualDisplayController.nextSerialNumber(),
                queue: queue,
                terminationHandler: nil
            )
            guard let handle = newHandle else {
                lastFailure = .creationFailed("CGVirtualDisplay could not be created (private API rejected the descriptor)")
                if attempt < maxAttempts { usleep(150_000) }
                continue
            }
            let applied: Bool = specs.withUnsafeMutableBufferPointer { buffer in
                handle.applySettings(withHiDPI: UInt32(config.hiDPI ? 1 : 0), modes: buffer.baseAddress, count: UInt(buffer.count))
            }
            guard applied else {
                lastFailure = .applySettingsFailed(handle.lastError?.localizedDescription ?? "applySettings returned NO")
                handle.invalidate()
                if attempt < maxAttempts { usleep(150_000) }
                continue
            }
            let newID = handle.displayID
            guard newID != 0 else {
                lastFailure = .creationFailed("displayID is 0 after applySettings")
                handle.invalidate()
                if attempt < maxAttempts { usleep(150_000) }
                continue
            }

            // Wait for CoreGraphics to report the display online (usually < 200 ms).
            let deadline = Date().addingTimeInterval(3.0)
            while Date() < deadline && !VirtualDisplayController.isDisplayOnline(newID) {
                VirtualDisplayController.waitBriefly()
            }
            guard VirtualDisplayController.isDisplayOnline(newID) else {
                handle.invalidate()
                lastFailure = .displayDidNotComeOnline(newID)
                if attempt < maxAttempts { usleep(150_000) }
                continue
            }

            self.handle = handle
            self.displayID = newID
            self.didReceiveTermination = false
            logger.info("Virtual display created: id=\(newID, privacy: .public) \(config.width)x\(config.height)@\(config.refreshRate) hiDPI=\(config.hiDPI) modes=\(modes.count) mirror=\(CGDisplayIsInMirrorSet(newID)) attempt=\(attempt)")
            return newID
        }
        throw lastFailure
    }

    /// Releases the display and waits until CoreGraphics reports it offline, so a
    /// subsequent create() (e.g. resolution change) does not race with removal.
    public func destroy() {
        var id: CGDirectDisplayID = 0
        if let handle = self.handle {
            id = handle.displayID
            handle.invalidate()
            self.handle = nil
            self.displayID = nil
        }
        guard id != 0 else { return }
        // Wait only after all strong references to the handle (and therefore to the
        // CGVirtualDisplay object) have gone out of scope; otherwise macOS keeps the
        // display alive until this function returns.
        let deadline = Date().addingTimeInterval(1.0)
        while Date() < deadline && VirtualDisplayController.isDisplayOnline(id) {
            VirtualDisplayController.waitBriefly()
        }
        let removed = !VirtualDisplayController.isDisplayOnline(id)
        logger.info("Virtual display destroyed: id=\(id, privacy: .public) removed=\(removed)")
    }

    deinit {
        handle?.invalidate()
    }

    // MARK: - Modes

    struct ModeDescription: Equatable, Sendable {
        let width: Int
        let height: Int
        let refreshRate: Double
    }

    /// Builds the list of modes offered to macOS: the requested mode first, then
    /// standard resolutions that fit within the configured maximum.
    static func buildModes(for config: VirtualDisplayConfiguration) -> [ModeDescription] {
        var result: [ModeDescription] = []
        var seen = Set<String>()
        func add(_ w: Int, _ h: Int, _ r: Double) {
            let key = "\(w)x\(h)@\(Int(r.rounded()))"
            if seen.insert(key).inserted {
                result.append(ModeDescription(width: w, height: h, refreshRate: r))
            }
        }
        add(config.width, config.height, config.refreshRate)
        let candidates: [(Int, Int)] = [
            (1280, 720), (1366, 768), (1600, 900), (1920, 1080),
            (1920, 1200), (2560, 1440), (2560, 1600), (3840, 2160),
        ]
        for (w, h) in candidates where w <= config.width && h <= config.height {
            add(w, h, config.refreshRate)
            if config.refreshRate != 60 { add(w, h, 60) }
            if config.refreshRate != 30 { add(w, h, 30) }
        }
        // Always allow the requested mode at a lower refresh rate for compatibility.
        if config.refreshRate != 60 {
            add(config.width, config.height, 60)
        }
        return result
    }
}
