// swift-tools-version: 6.0

import Foundation
import PackageDescription

let packageDir = URL(fileURLWithPath: #filePath).deletingLastPathComponent().path
let rsLibDir = "\(packageDir)/Vendor/librealsense/lib"
let cvLibDir = "\(packageDir)/Vendor/opencv/lib"

let relativeRpaths: [String] = [
    "@executable_path/../Frameworks",
    "@executable_path/../../Vendor/librealsense/lib",
    "@executable_path/../../Vendor/opencv/lib",
    "@executable_path/../../../../Vendor/librealsense/lib",
    "@executable_path/../../../../Vendor/opencv/lib",
    "@loader_path/../../../../../../../Vendor/librealsense/lib",
    "@loader_path/../../../../../../../Vendor/opencv/lib",
]

func rpathFlags() -> [String] {
    relativeRpaths.flatMap { ["-Xlinker", "-rpath", "-Xlinker", $0] }
}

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
            path: "Sources/CAvsrMouthMath",
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("../../Vendor/opencv/include/opencv4"),
                .unsafeFlags(["-std=c++20"]),
            ],
            linkerSettings: [
                .unsafeFlags(["-L\(cvLibDir)"]),
                .linkedLibrary("opencv_core"),
                .linkedLibrary("opencv_imgproc"),
                .linkedLibrary("opencv_calib3d"),
                .linkedLibrary("c++"),
            ]
        ),
        // Headless RealSense D435i capture + C++ slab-gated RGBA preparation (no HighGUI)
        .target(
            name: "CRSCapture",
            dependencies: ["CAvsrMouthMath"],
            path: "Sources/CRSCapture",
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("../../Vendor/librealsense/include"),
                .unsafeFlags(["-std=c++20"]),
            ],
            linkerSettings: [
                .unsafeFlags(["-L\(rsLibDir)"]),
                .linkedLibrary("realsense2"),
                .linkedLibrary("c++"),
                .linkedFramework("CoreFoundation"),
                .linkedFramework("IOKit"),
            ]
        ),
        // Optional OpenCV HighGUI diagnostic preview renderer (used only by D435AvsrSpike)
        .target(
            name: "CRSPreviewUI",
            dependencies: ["CAvsrMouthMath"],
            path: "Sources/CRSPreviewUI",
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("../../Vendor/opencv/include/opencv4"),
                .unsafeFlags(["-std=c++20"]),
            ],
            linkerSettings: [
                .unsafeFlags(["-L\(cvLibDir)"]),
                .linkedLibrary("opencv_core"),
                .linkedLibrary("opencv_imgproc"),
                .linkedLibrary("opencv_imgcodecs"),
                .linkedLibrary("opencv_highgui"),
                .linkedLibrary("c++"),
                .linkedFramework("Cocoa"),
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
                .unsafeFlags(["-Xlinker", "-ObjC"]),
            ]
        ),
        // Thin optional preview / headless CLI consumer
        .executableTarget(
            name: "D435AvsrSpike",
            dependencies: [
                "AvsrMouthPipeline",
                "CRSPreviewUI",
            ],
            path: "Sources/D435AvsrSpike",
            linkerSettings: [
                .unsafeFlags(["-Xlinker", "-ObjC"] + rpathFlags()),
            ]
        ),
        .testTarget(
            name: "AvsrMouthPipelineTests",
            dependencies: [
                "AvsrMouthPipeline",
                "CAvsrMouthMath",
            ],
            path: "Tests/AvsrMouthPipelineTests",
            linkerSettings: [
                .unsafeFlags(["-Xlinker", "-ObjC"] + rpathFlags()),
            ]
        ),
    ]
)
