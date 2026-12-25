// swift-tools-version: 6.0

import PackageDescription

let package = Package(
    name: "D435AvsrSpike",
    platforms: [
        .macOS(.v14),
    ],
    products: [
        .executable(name: "D435AvsrSpike", targets: ["D435AvsrSpike"]),
    ],
    targets: [
        // Official Google MediaPipe Tasks Vision 1.5.0 macOS/iOS binary xcframeworks (no Bazel, no Python)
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
        .target(
            name: "CRSOpenCVBridge",
            path: "Sources/CRSOpenCVBridge",
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("../../Vendor/librealsense/include"),
                .headerSearchPath("../../Vendor/opencv/include/opencv4"),
                .unsafeFlags(["-std=c++20"]),
            ],
            linkerSettings: [
                .unsafeFlags([
                    "-LVendor/librealsense/lib",
                    "-LVendor/opencv/lib",
                    "-Xlinker", "-rpath", "-Xlinker", "@executable_path/../../Vendor/librealsense/lib",
                    "-Xlinker", "-rpath", "-Xlinker", "@executable_path/../../Vendor/opencv/lib",
                    "-Xlinker", "-rpath", "-Xlinker", "/Volumes/T5/repos/d435-avsr-spike/Vendor/librealsense/lib",
                    "-Xlinker", "-rpath", "-Xlinker", "/Volumes/T5/repos/d435-avsr-spike/Vendor/opencv/lib",
                ]),
                .linkedLibrary("realsense2"),
                .linkedLibrary("opencv_core"),
                .linkedLibrary("opencv_imgproc"),
                .linkedLibrary("opencv_imgcodecs"),
                .linkedLibrary("opencv_highgui"),
                .linkedLibrary("opencv_calib3d"),
                .linkedLibrary("c++"),
                .linkedFramework("CoreFoundation"),
                .linkedFramework("IOKit"),
                .linkedFramework("Cocoa"),
            ]
        ),
        .executableTarget(
            name: "D435AvsrSpike",
            dependencies: [
                "CRSOpenCVBridge",
                "MediaPipeTasksVision",
                "MediaPipeTasksCommonBinary",
                "MediaPipeTasksRuntime",
                "MediaPipeTasksGpuRuntime",
                "MediaPipeTasksGraphRuntime",
            ],
            path: "Sources/D435AvsrSpike",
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
    ]
)
