// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "FluentDisplayHost",
    platforms: [
        .macOS(.v15)
    ],
    products: [
        .executable(name: "FluentDisplayHost", targets: ["FluentDisplayApp"]),
        .executable(name: "fluent-display-cli", targets: ["fluent-display-cli"]),
        .library(name: "HostCore", targets: ["HostCore"]),
    ],
    targets: [
        .target(
            name: "VirtualDisplayBridge",
            path: "VirtualDisplay/Bridge",
            publicHeadersPath: "include",
            linkerSettings: [
                // CGVirtualDisplay is a private CoreGraphics class; resolve its class
                // symbols at runtime instead of linking against them at build time.
                .unsafeFlags(["-Xlinker", "-undefined", "-Xlinker", "dynamic_lookup"]),
                .linkedFramework("CoreGraphics"),
                .linkedFramework("Foundation"),
            ]
        ),
        .target(
            name: "VirtualDisplay",
            dependencies: ["VirtualDisplayBridge"],
            path: "VirtualDisplay",
            exclude: ["Bridge"]
        ),
        .target(
            name: "Capture",
            dependencies: ["VirtualDisplay"],
            path: "Capture",
            linkerSettings: [
                .linkedFramework("ScreenCaptureKit"),
                .linkedFramework("CoreMedia"),
                .linkedFramework("CoreVideo"),
                .linkedFramework("CoreGraphics"),
            ]
        ),
        .target(
            name: "VideoEncoder",
            path: "Encoder",
            linkerSettings: [
                .linkedFramework("VideoToolbox"),
                .linkedFramework("CoreMedia"),
                .linkedFramework("CoreVideo"),
            ]
        ),
        .target(
            name: "HostNetwork",
            dependencies: ["VideoEncoder"],
            path: "Network",
            linkerSettings: [
                .linkedFramework("Network"),
            ]
        ),
        .target(
            name: "HostCore",
            dependencies: ["VirtualDisplay", "Capture", "VideoEncoder", "HostNetwork"],
            path: "Core",
            linkerSettings: [
                .linkedFramework("AppKit"),
                .linkedFramework("IOKit"),
                .linkedFramework("ApplicationServices"),
            ]
        ),
        .executableTarget(
            name: "FluentDisplayApp",
            dependencies: ["HostCore", "VirtualDisplay", "Capture", "VideoEncoder", "HostNetwork"],
            path: "App"
        ),
        .executableTarget(
            name: "fluent-display-cli",
            dependencies: ["HostCore", "VirtualDisplay", "Capture", "VideoEncoder", "HostNetwork"],
            path: "CLI"
        ),
        .testTarget(
            name: "FluentDisplayHostTests",
            dependencies: ["HostCore", "HostNetwork", "VideoEncoder", "VirtualDisplay", "Capture"],
            path: "Tests"
        ),
    ],
    swiftLanguageModes: [.v5]
)
