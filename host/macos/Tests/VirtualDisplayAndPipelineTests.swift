import XCTest
import CoreGraphics
import CoreMedia
import CoreVideo
import VideoToolbox
@testable import VirtualDisplay
@testable import VideoEncoder
@testable import Capture

/// Tests that require the physical Mac (WindowServer session + Screen Recording permission).
/// They are skipped automatically when the environment lacks the private API or permission.
final class VirtualDisplayTests: XCTestCase {
    func testCapabilityCheck() throws {
        // On macOS 13+ this should be supported; the test documents the state of the host.
        if !VirtualDisplayController.isSupported {
            throw XCTSkip("CGVirtualDisplay not available on this macOS version")
        }
        XCTAssertTrue(VirtualDisplayController.isSupported)
    }

    func testCreateAndDestroyVirtualDisplay() throws {
        try XCTSkipUnless(VirtualDisplayController.isSupported, "CGVirtualDisplay unavailable")
        let controller = VirtualDisplayController(
            configuration: VirtualDisplayConfiguration(width: 1280, height: 720, refreshRate: 60, name: "Fluent Test Display"),
            queue: .main
        )
        let id = try controller.create()
        XCTAssertNotEqual(id, 0)
        XCTAssertTrue(CGDisplayIsOnline(id) != 0)
        XCTAssertTrue(CGDisplayIsActive(id) != 0)
        XCTAssertTrue(CGDisplayIsInMirrorSet(id) == 0)
        let bounds = CGDisplayBounds(id)
        XCTAssertEqual(Int(bounds.width), 1280)
        XCTAssertEqual(Int(bounds.height), 720)
        XCTAssertNotNil(controller.displayID)

        controller.destroy()
        XCTAssertNil(controller.displayID)
        var isGone = false
        for _ in 0..<100 {
            var ids = [CGDirectDisplayID](repeating: 0, count: 32)
            var count: UInt32 = 0
            CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
            if !ids.prefix(Int(count)).contains(id) { isGone = true; break }
            RunLoop.main.run(until: Date().addingTimeInterval(0.02))
        }
        XCTAssertTrue(isGone, "Display should be removed after destroy()")
    }

    func testEncoderHardwareCapabilities() {
        XCTAssertTrue(VideoEncoder.isHardwareEncoderAvailable(for: .h264), "Apple Silicon must provide a hardware H.264 encoder")
        // HEVC is expected on Apple Silicon but not strictly required by tests.
        print("HEVC hardware encoder available: \(VideoEncoder.isHardwareEncoderAvailable(for: .hevc))")
    }
}

final class PipelineIntegrationTests: XCTestCase {
    func testVirtualDisplayCaptureEncode() throws {
        try XCTSkipUnless(VirtualDisplayController.isSupported, "CGVirtualDisplay unavailable")
        try XCTSkipUnless(ScreenCaptureSession.hasPermission, "Screen Recording permission not granted")
        try XCTSkipUnless(VideoEncoder.isHardwareEncoderAvailable(for: .h264), "No hardware H.264 encoder")

        let width = 1280, height = 720
        let display = VirtualDisplayController(
            configuration: VirtualDisplayConfiguration(width: width, height: height, refreshRate: 60, name: "Fluent Test Display"),
            queue: .main
        )
        let displayID = try display.create()
        defer { display.destroy() }

        let capture = ScreenCaptureSession(configuration: ScreenCaptureConfiguration(displayID: displayID, width: width, height: height, fps: 60))
        var frameCount = 0
        var encodedCount = 0
        var keyframes = 0
        let lock = NSLock()

        let encoder = VideoEncoder(configuration: EncoderConfiguration(width: width, height: height, fps: 60, bitrateKbps: 8000, codec: .h264)) { unit in
            lock.lock()
            encodedCount += 1
            if unit.isKeyframe { keyframes += 1 }
            lock.unlock()
        }

        capture.onFrame = { frame in
            lock.lock(); frameCount += 1; lock.unlock()
            encoder.encode(pixelBuffer: frame.pixelBuffer, presentationTime: frame.presentationTime)
        }

        try encoder.start()
        let started = expectation(description: "capture started")
        let startSemaphore = DispatchSemaphore(value: 0)
        final class Box { var error: Error? }
        let box = Box()
        Task.detached {
            do { try await capture.start() } catch { box.error = error }
            startSemaphore.signal()
        }
        XCTAssertEqual(startSemaphore.wait(timeout: .now() + 10), .success)
        started.fulfill()
        if let error = box.error { XCTFail("Capture start failed: \(error)"); return }

        let deadline = Date().addingTimeInterval(10)
        while Date() < deadline {
            lock.lock()
            let n = encodedCount
            lock.unlock()
            if n >= 20 { break }
            RunLoop.current.run(until: Date().addingTimeInterval(0.05))
        }

        let stopSemaphore = DispatchSemaphore(value: 0)
        Task.detached {
            await capture.stop()
            stopSemaphore.signal()
        }
        _ = stopSemaphore.wait(timeout: .now() + 5)
        encoder.invalidate()

        lock.lock()
        let frames = frameCount
        let encoded = encodedCount
        let key = keyframes
        lock.unlock()

        XCTAssertGreaterThan(frames, 10, "Expected captured frames from the virtual display")
        XCTAssertGreaterThan(encoded, 10, "Expected encoded frames")
        XCTAssertGreaterThan(key, 0, "Expected at least one keyframe")
        XCTAssertTrue(encoder.usingHardwareEncoder, "H.264 encoder must be hardware accelerated")
        waitForExpectations(timeout: 1)
    }
}
