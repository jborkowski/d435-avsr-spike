set shell := ["bash", "-euo", "pipefail", "-c"]

repo_dir := justfile_directory()
frameworks_dir := repo_dir + "/Frameworks"

# Run the SwiftPM test suite
test:
    swift test

# Build the release executable
build:
    swift build -c release

# Run the D435AvsrSpike CLI (requires sudo on macOS 12+ for USB access)
run *args:
    sudo .build/release/D435AvsrSpike {{args}}

# Package vendored native dylibs into self-contained macOS arm64 XCFrameworks under Frameworks/
package-frameworks:
    #!/usr/bin/env bash
    set -euo pipefail
    stage="$(mktemp -d)"
    trap 'rm -rf "$stage"' EXIT

    libusb_src="${LIBUSB_DYLIB:-/opt/jbrew/opt/libusb/lib/libusb-1.0.0.dylib}"
    rs_lib="{{repo_dir}}/Vendor/librealsense/lib/librealsense2.2.59.2.dylib"
    rs_inc="{{repo_dir}}/Vendor/librealsense/include/librealsense2"
    cv_lib="{{repo_dir}}/Vendor/opencv/lib"
    cv_inc="{{repo_dir}}/Vendor/opencv/include/opencv4/opencv2"

    for req in "$libusb_src" "$rs_lib" "$rs_inc" \
        "$cv_lib/libopencv_core.4.14.0.dylib" \
        "$cv_lib/libopencv_imgproc.4.14.0.dylib" \
        "$cv_lib/libopencv_imgcodecs.4.14.0.dylib" \
        "$cv_lib/libopencv_highgui.4.14.0.dylib" \
        "$cv_inc"; do
        if [[ ! -e "$req" ]]; then
            echo "ERROR: missing required input: $req" >&2
            exit 1
        fi
    done

    mkdir -p "{{frameworks_dir}}"

    write_plist() {
        local plist_path="$1" name="$2" bundle_id="$3" version="$4"
        cat > "$plist_path" <<EOF
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0">
    <dict>
        <key>CFBundleExecutable</key>
        <string>${name}</string>
        <key>CFBundleIdentifier</key>
        <string>${bundle_id}</string>
        <key>CFBundleInfoDictionaryVersion</key>
        <string>6.0</string>
        <key>CFBundleName</key>
        <string>${name}</string>
        <key>CFBundlePackageType</key>
        <string>FMWK</string>
        <key>CFBundleShortVersionString</key>
        <string>${version}</string>
        <key>CFBundleSupportedPlatforms</key>
        <array>
            <string>MacOSX</string>
        </array>
        <key>CFBundleVersion</key>
        <string>${version}</string>
        <key>LSMinimumSystemVersion</key>
        <string>14.0</string>
    </dict>
    </plist>
    EOF
    }

    make_framework() {
        local name="$1" src_dylib="$2" bundle_id="$3" version="$4" has_headers="$5"
        local fw="$stage/${name}.framework"
        mkdir -p "$fw/Versions/A/Resources"
        cp "$src_dylib" "$fw/Versions/A/${name}"
        chmod 755 "$fw/Versions/A/${name}"
        install_name_tool -id "@rpath/${name}.framework/Versions/A/${name}" "$fw/Versions/A/${name}"
        write_plist "$fw/Versions/A/Resources/Info.plist" "$name" "$bundle_id" "$version"
        ln -s A "$fw/Versions/Current"
        ln -s "Versions/Current/${name}" "$fw/${name}"
        ln -s "Versions/Current/Resources" "$fw/Resources"
        if [[ "$has_headers" == "1" ]]; then
            mkdir -p "$fw/Versions/A/Headers"
            ln -s "Versions/Current/Headers" "$fw/Headers"
        fi
    }

    # 1. LibUSB
    make_framework "LibUSB" "$libusb_src" "io.libusb.LibUSB" "1.0.0" 0

    # 2. librealsense2 (with headers)
    make_framework "librealsense2" "$rs_lib" "com.intel.librealsense2" "2.59.2" 1
    install_name_tool -change \
        "/opt/jbrew/opt/libusb/lib/libusb-1.0.0.dylib" \
        "@rpath/LibUSB.framework/Versions/A/LibUSB" \
        "$stage/librealsense2.framework/Versions/A/librealsense2"
    cp -R "$rs_inc/." "$stage/librealsense2.framework/Versions/A/Headers/"

    # 3. opencv2 (core + trimmed headers for core, imgproc, imgcodecs, highgui)
    make_framework "opencv2" "$cv_lib/libopencv_core.4.14.0.dylib" "org.opencv.core" "4.14.0" 1
    for item in cvconfig.h opencv_modules.hpp core.hpp core imgproc.hpp imgproc imgcodecs.hpp imgcodecs highgui.hpp highgui; do
        cp -R "$cv_inc/$item" "$stage/opencv2.framework/Versions/A/Headers/"
    done

    # 4. OpenCVImgProc
    make_framework "OpenCVImgProc" "$cv_lib/libopencv_imgproc.4.14.0.dylib" "org.opencv.imgproc" "4.14.0" 0
    install_name_tool -change \
        "@rpath/libopencv_core.414.dylib" \
        "@rpath/opencv2.framework/Versions/A/opencv2" \
        "$stage/OpenCVImgProc.framework/Versions/A/OpenCVImgProc"

    # 5. OpenCVImgCodecs (used only by CRSPreviewUI)
    make_framework "OpenCVImgCodecs" "$cv_lib/libopencv_imgcodecs.4.14.0.dylib" "org.opencv.imgcodecs" "4.14.0" 0
    install_name_tool -change \
        "@rpath/libopencv_core.414.dylib" \
        "@rpath/opencv2.framework/Versions/A/opencv2" \
        "$stage/OpenCVImgCodecs.framework/Versions/A/OpenCVImgCodecs"
    install_name_tool -change \
        "@rpath/libopencv_imgproc.414.dylib" \
        "@rpath/OpenCVImgProc.framework/Versions/A/OpenCVImgProc" \
        "$stage/OpenCVImgCodecs.framework/Versions/A/OpenCVImgCodecs"

    # 6. OpenCVHighGUI (used only by CRSPreviewUI)
    make_framework "OpenCVHighGUI" "$cv_lib/libopencv_highgui.4.14.0.dylib" "org.opencv.highgui" "4.14.0" 0
    install_name_tool -change \
        "@rpath/libopencv_core.414.dylib" \
        "@rpath/opencv2.framework/Versions/A/opencv2" \
        "$stage/OpenCVHighGUI.framework/Versions/A/OpenCVHighGUI"
    install_name_tool -change \
        "@rpath/libopencv_imgproc.414.dylib" \
        "@rpath/OpenCVImgProc.framework/Versions/A/OpenCVImgProc" \
        "$stage/OpenCVHighGUI.framework/Versions/A/OpenCVHighGUI"
    install_name_tool -change \
        "@rpath/libopencv_imgcodecs.414.dylib" \
        "@rpath/OpenCVImgCodecs.framework/Versions/A/OpenCVImgCodecs" \
        "$stage/OpenCVHighGUI.framework/Versions/A/OpenCVHighGUI"

    # Sign every framework and wrap into an XCFramework
    for name in LibUSB librealsense2 opencv2 OpenCVImgProc OpenCVImgCodecs OpenCVHighGUI; do
        fw="$stage/${name}.framework"
        codesign --force --sign - "$fw"
        out="{{frameworks_dir}}/${name}.xcframework"
        rm -rf "$out"
        xcodebuild -create-xcframework -framework "$fw" -output "$out"
    done

    # Verify signatures and linkage hygiene
    echo "Verifying XCFramework signatures and install names..."
    for name in LibUSB librealsense2 opencv2 OpenCVImgProc OpenCVImgCodecs OpenCVHighGUI; do
        fw="{{frameworks_dir}}/${name}.xcframework/macos-arm64/${name}.framework"
        bin="$fw/Versions/A/${name}"
        codesign --verify --deep --strict "$fw"
        deps="$(otool -L "$bin" | tail -n +2 | awk '{print $1}')"
        while IFS= read -r dep; do
            [[ -z "$dep" ]] && continue
            if [[ "$dep" == /opt/* || "$dep" == /usr/local/* || "$dep" == @rpath/lib*.dylib ]]; then
                echo "ERROR: forbidden dependency in ${name}: ${dep}" >&2
                exit 1
            fi
            if [[ "$dep" != /usr/lib/* && "$dep" != /System/Library/Frameworks/* && "$dep" != @rpath/*.framework/Versions/A/* ]]; then
                echo "ERROR: unexpected dependency in ${name}: ${dep}" >&2
                exit 1
            fi
        done <<< "$deps"
        echo "OK: ${name}.xcframework"
    done

# Verify AvsrMouthPipeline works from a standalone external SwiftPM package with zero extra flags
verify-consumer:
    #!/usr/bin/env bash
    set -euo pipefail
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT

    cat > "$tmp/Package.swift" <<EOF
    // swift-tools-version: 6.0
    import PackageDescription

    let package = Package(
        name: "ExternalConsumer",
        platforms: [.macOS(.v14)],
        dependencies: [
            .package(path: "{{repo_dir}}"),
        ],
        targets: [
            .executableTarget(
                name: "ExternalConsumer",
                dependencies: [
                    .product(name: "AvsrMouthPipeline", package: "d435-avsr-spike"),
                ]
            ),
        ]
    )
    EOF

    mkdir -p "$tmp/Sources/ExternalConsumer"
    cat > "$tmp/Sources/ExternalConsumer/main.swift" <<EOF
    import AvsrMouthPipeline
    import Foundation

    let width = 640
    let height = 480
    let rgb = [UInt8](repeating: 128, count: width * height * 3)
    let rgba = [UInt8](repeating: 255, count: width * height * 4)

    let config = AvsrPipelineConfig()
    let engine = MouthGeometryEngine(config: config)
    let out = rgb.withUnsafeBufferPointer { ptr in
        engine.process(
            rgb: ptr.baseAddress!,
            width: width,
            height: height,
            rgbStride: width * 3,
            z16: nil,
            z16StrideBytes: 0,
            depthScale: 0.001,
            intrinsics: nil,
            landmarks: [],
            dtSec: 0.033
        )
    }
    precondition(out.tensor88x88.count == 88 * 88)

    // Reference RealSenseFrameSource type to ensure librealsense2 + LibUSB stay dynamically linked
    let _: RealSenseFrameSource.Type = RealSenseFrameSource.self

    let modelPath = "{{repo_dir}}/models/face_landmarker.task"
    if FileManager.default.fileExists(atPath: modelPath) {
        let detector = try MediaPipeLandmarkDetector(modelPath: modelPath)
        let res = try detector.detect(rgbaData: rgba, width: width, height: height, timestampMs: 0)
        print("Consumer MediaPipe OK: landmarks=\(res.landmarks.count)")
    } else {
        print("Consumer skipped MediaPipe inference (model not found at \(modelPath))")
    }
    print("Consumer OK")
    EOF

    cd "$tmp"
    swift build
    bin="$tmp/.build/debug/ExternalConsumer"
    echo "=== otool -L ExternalConsumer ==="
    otool -L "$bin"
    if otool -L "$bin" | grep -qE '(/opt/|/usr/local/|Vendor/|@rpath/lib[^ ]*\.dylib)'; then
        echo "ERROR: ExternalConsumer has non-portable dynamic library reference!" >&2
        exit 1
    fi
    "$bin"
