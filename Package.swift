// swift-tools-version: 6.0

import PackageDescription

let package = Package(
    name: "D435AvsrSpike",
    platforms: [
        .macOS(.v14),
    ],
    products: [
        .library(name: "AvsrMouthPipeline", targets: ["AvsrMouthPipeline"]),
        .executable(name: "D435AvsrSpike", targets: ["D435AvsrSpike"]),
    ],
    targets: [
        // Bundled macOS arm64 static XCFrameworks (self-contained, built by `just package-frameworks`)
        .binaryTarget(
            name: "LibUSB",
            path: "Frameworks/LibUSB.xcframework"
        ),
        .binaryTarget(
            name: "librealsense2",
            path: "Frameworks/librealsense2.xcframework"
        ),
        .binaryTarget(
            name: "opencv2",
            path: "Frameworks/opencv2.xcframework"
        ),
        .binaryTarget(
            name: "OpenCVImgProc",
            path: "Frameworks/OpenCVImgProc.xcframework"
        ),
        .binaryTarget(
            name: "OpenCVImgCodecs",
            path: "Frameworks/OpenCVImgCodecs.xcframework"
        ),
        .binaryTarget(
            name: "OpenCVHighGUI",
            path: "Frameworks/OpenCVHighGUI.xcframework"
        ),
        // Official Google MediaPipe Tasks Vision 1.5.0 binary xcframeworks
        .binaryTarget(
            name: "MediaPipeTasksCommonBinary",
            url: "https://dl.google.com/cpdc/20261217-205727/MediaPipeTasksCommon-1.5.0.xcframework.zip",
            checksum: "e278678352d660429ffac8b5dd9d3bccb0cbef85cf14b279975a369f8bd264e5"
        ),
        .binaryTarget(
            name: "MediaPipeTasksRuntime",
            url: "https://dl.google.com/cpdc/20261217-205727/MediaPipeTasksRuntime-1.5.0.xcframework.zip",
            checksum: "760ee9162e2952036d58a47f4b0eef55d43024f5641658994ad3af8f3ce10ddf"
        ),
        .binaryTarget(
            name: "MediaPipeTasksGpuRuntime",
            url: "https://dl.google.com/cpdc/20261217-205727/MediaPipeTasksGpuRuntime-1.5.0.xcframework.zip",
            checksum: "4e6adb73d4906aca5d6a6ddb711699d594b4502f5bcffb260138294f9d68386e"
        ),
        .binaryTarget(
            name: "MediaPipeTasksGraphRuntime",
            url: "https://dl.google.com/cpdc/20261217-205727/MediaPipeTasksGraphRuntime-1.5.0.xcframework.zip",
            checksum: "3c33dd9ae200e61ec8d0a93e91ecf46fabc9fe5361e0b32b9f177d3fae15fb06"
        ),
        .binaryTarget(
            name: "MediaPipeTasksVision",
            url: "https://dl.google.com/cpdc/20261217-205727/MediaPipeTasksVision-1.5.0.xcframework.zip",
            checksum: "30b5324bacd2a6eeaf5c60ff48450810f6986e31f3ba1f007ee946cd1d8ed396"
        ),
        // Pure geometry, slab-masking, rigid plane fitting, 3D homography, and tensor normalization (no GUI, no RealSense)
        .target(
            name: "CAvsrMouthMath",
            dependencies: [
                "opencv2",
                "OpenCVImgProc",
            ],
            path: "Sources/CAvsrMouthMath",
            publicHeadersPath: "include",
            linkerSettings: [
                .linkedLibrary("c++"),
                .linkedLibrary("z"),
                .linkedFramework("Accelerate"),
            ]
        ),
        // Headless RealSense D435i capture + C++ slab-gated RGBA preparation (no HighGUI)
        .target(
            name: "CRSCapture",
            dependencies: [
                "CAvsrMouthMath",
                "librealsense2",
                "LibUSB",
            ],
            path: "Sources/CRSCapture",
            publicHeadersPath: "include",
            linkerSettings: [
                .linkedLibrary("c++"),
                .linkedLibrary("objc"),
                .linkedFramework("CoreFoundation"),
                .linkedFramework("IOKit"),
                .linkedFramework("Security"),
            ]
        ),
        // Optional OpenCV HighGUI diagnostic preview renderer (used only by D435AvsrSpike)
        .target(
            name: "CRSPreviewUI",
            dependencies: [
                "CAvsrMouthMath",
                "opencv2",
                "OpenCVImgProc",
                "OpenCVImgCodecs",
                "OpenCVHighGUI",
            ],
            path: "Sources/CRSPreviewUI",
            publicHeadersPath: "include",
            linkerSettings: [
                .linkedLibrary("c++"),
                .linkedLibrary("z"),
                .linkedLibrary("objc"),
                .linkedFramework("Cocoa"),
                .linkedFramework("AppKit"),
                .linkedFramework("CoreFoundation"),
                .linkedFramework("CoreGraphics"),
                .linkedFramework("Foundation"),
                .linkedFramework("QuartzCore"),
            ]
        ),
        // Reusable headless AVSR mouth-tracking library
        .target(
            name: "AvsrMouthPipeline",
            dependencies: [
                "CAvsrMouthMath",
                "CRSCapture",
                "MediaPipeTasksVision",
                "MediaPipeTasksCommonBinary",
                "MediaPipeTasksRuntime",
                "MediaPipeTasksGpuRuntime",
                "MediaPipeTasksGraphRuntime",
            ],
            path: "Sources/AvsrMouthPipeline",
            linkerSettings: [
                .linkedFramework("CoreGraphics"),
                .linkedFramework("AppKit"),
                .linkedFramework("Accelerate"),
                .linkedFramework("Metal"),
                .linkedFramework("CoreVideo"),
                .linkedFramework("AVFoundation"),
                .linkedFramework("CoreMedia"),
                .linkedFramework("Foundation"),
                .linkedLibrary("c++"),
            ]
        ),
        // Thin optional preview / headless CLI consumer
        .executableTarget(
            name: "D435AvsrSpike",
            dependencies: [
                "AvsrMouthPipeline",
                "CRSPreviewUI",
            ],
            path: "Sources/D435AvsrSpike"
        ),
        .testTarget(
            name: "AvsrMouthPipelineTests",
            dependencies: [
                "AvsrMouthPipeline",
                "CAvsrMouthMath",
            ],
            path: "Tests/AvsrMouthPipelineTests"
        ),
    ],
    cxxLanguageStandard: .cxx20
)
