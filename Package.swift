// swift-tools-version: 6.3
import PackageDescription

let webrtcRoot = "/Users/hifzur/Projects/webrtc-audio-processing/pre_install"

let package = Package(
    name: "Walkie",
    platforms: [
        .macOS(.v13),
        .iOS(.v16),
    ],
    products: [
        .library(name: "WalkieCore", targets: ["WalkieCore"]),
        .executable(name: "Walkie", targets: ["Walkie"]),
    ],
    targets: [
        .target(
            name: "AudioProcessingCpp",
            path: "Sources/AudioProcessingCpp",
            publicHeadersPath: "include",
            cxxSettings: [
                .unsafeFlags([
                    "-std=c++17",
                    "-I", "\(webrtcRoot)/mac/arm64/include/webrtc-audio-processing-1",
                    "-I", "\(webrtcRoot)/mac/arm64/include",
                ], .when(platforms: [.macOS])),
                .unsafeFlags([
                    "-std=c++17",
                    "-I", "\(webrtcRoot)/ios/arm64/include/webrtc-audio-processing-1",
                    "-I", "\(webrtcRoot)/ios/arm64/include",
                ], .when(platforms: [.iOS])),
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation"),
                .unsafeFlags([
                    "-L", "\(webrtcRoot)/mac/arm64/lib",
                    "-lwebrtc-audio-processing-1",
                ], .when(platforms: [.macOS])),
                .unsafeFlags([
                    "-L", "\(webrtcRoot)/ios/arm64/lib",
                    "-lwebrtc-audio-processing-1",
                ], .when(platforms: [.iOS])),
            ]
        ),
        .target(
            name: "WalkieCore",
            dependencies: ["AudioProcessingCpp"],
            swiftSettings: [
                .interoperabilityMode(.Cxx)
            ]
        ),
        .executableTarget(
            name: "Walkie",
            dependencies: ["WalkieCore"],
            swiftSettings: [
                .interoperabilityMode(.Cxx)
            ]
        ),
        .executableTarget(
            name: "AudioProcessingTests",
            dependencies: ["AudioProcessingCpp"],
            path: "Tests/AudioProcessingTests",
            cxxSettings: [
                .unsafeFlags(["-std=c++17"])
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation")
            ]
        ),
        // Benchmarks: see Benchmarks/README.md. Run with -c release.
        .executableTarget(
            name: "CoreBenchmarks",
            dependencies: ["AudioProcessingCpp"],
            path: "Benchmarks/Core",
            cxxSettings: [
                .unsafeFlags(["-std=c++17"])
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation")
            ]
        ),
        .executableTarget(
            name: "BoundaryBenchmarks",
            dependencies: ["AudioProcessingCpp"],
            path: "Benchmarks/Boundary",
            swiftSettings: [
                .interoperabilityMode(.Cxx)
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation")
            ]
        ),
        .executableTarget(
            name: "CallSimulator",
            dependencies: ["AudioProcessingCpp"],
            path: "Benchmarks/Call",
            cxxSettings: [
                .unsafeFlags(["-std=c++17"])
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation")
            ]
        ),
    ],
    swiftLanguageModes: [.v6],
)
