set shell := ["bash", "-euo", "pipefail", "-c"]

repo_dir := justfile_directory()
frameworks_dir := repo_dir + "/Frameworks"

# Run the SwiftPM test suite
test:
    #!/usr/bin/env bash
    set -euo pipefail
    swift build --build-tests
    bin_dir="$(swift build --show-bin-path)"
    mkdir -p "$bin_dir/PackageFrameworks"
    for fw in "$bin_dir"/*.framework; do
        [[ -d "$fw" ]] && ln -sfn "../$(basename "$fw")" "$bin_dir/PackageFrameworks/$(basename "$fw")"
    done
    swift test --skip-build

# Build the release executable
build:
    swift build -c release

# Run the D435AvsrSpike CLI (requires sudo on macOS 12+ for USB access)
run *args:
    sudo "$(swift build -c release --show-bin-path)/D435AvsrSpike" {{args}}

# Build libusb, librealsense2 and OpenCV from source as static archives and wrap them into XCFrameworks under Frameworks/
package-frameworks:
    #!/usr/bin/env bash
    set -euo pipefail
    root="{{repo_dir}}/.build/static-deps"
    export TMPDIR="{{repo_dir}}/.build/tmp"
    export MACOSX_DEPLOYMENT_TARGET=14.0
    mkdir -p "$TMPDIR" "$root/tarballs" "$root/src" "$root/build" "$root/prefix"
    prefix_dir="$root/prefix"
    stage="$root/stage"
    rm -rf "$stage" "$prefix_dir"
    mkdir -p "$stage" "$prefix_dir"
    jobs="$(sysctl -n hw.ncpu)"
    cc="/usr/bin/clang"
    cxx="/usr/bin/clang++"
    sdk="$(xcrun --sdk macosx --show-sdk-path)"
    export SDKROOT="$sdk"

    fetch() {
        local url="$1" name="$2"
        if [[ -s "$root/tarballs/$name" ]] && tar -tf "$root/tarballs/$name" >/dev/null 2>&1; then
            return 0
        fi
        rm -f "$root/tarballs/$name"
        local tmp_dl="$TMPDIR/${name}.part.$$"
        curl -fL --retry 3 "$url" -o "$tmp_dl"
        tar -tf "$tmp_dl" >/dev/null
        mv "$tmp_dl" "$root/tarballs/$name"
    }

    unpack() {
        local name="$1" dir="$2"
        [[ -d "$root/src/$dir" ]] || tar -xf "$root/tarballs/$name" -C "$root/src"
    }

    list_archives() {
        # prints every static archive below the given directories, excluding CMake scratch
        find "$@" -name '*.a' -not -path '*/CMakeFiles/*' 2>/dev/null | sort
    }

    echo ">>> [1/4] Downloading upstream archives..."
    fetch "https://github.com/libusb/libusb/releases/download/v1.0.29/libusb-1.0.29.tar.bz2" libusb-1.0.29.tar.bz2 &
    fetch "https://github.com/IntelRealSense/librealsense/archive/refs/tags/v2.59.2.tar.gz" librealsense-2.59.2.tar.gz &
    fetch "https://github.com/opencv/opencv/archive/refs/tags/4.14.0.tar.gz" opencv-4.14.0.tar.gz &
    wait

    echo ">>> [2/4] Building libusb..."
    unpack libusb-1.0.29.tar.bz2 libusb-1.0.29
    rm -rf "$root/build/libusb" && mkdir -p "$root/build/libusb"
    (
        cd "$root/build/libusb"
        CC="$cc" \
        CFLAGS="-O3 -DNDEBUG -arch arm64 -mmacosx-version-min=14.0 -isysroot $sdk" \
        LDFLAGS="-arch arm64 -mmacosx-version-min=14.0 -isysroot $sdk" \
        "$root/src/libusb-1.0.29/configure" \
            --prefix="$prefix_dir/libusb" \
            --disable-shared --enable-static --disable-dependency-tracking
        make -j"$jobs"
        make install
    )
    cp "$prefix_dir/libusb/lib/libusb-1.0.a" "$stage/libLibUSB.a"

    echo ">>> [3/4] Building librealsense2 (RSUSB backend, no DDS/network)..."
    unpack librealsense-2.59.2.tar.gz librealsense-2.59.2
    rm -rf "$root/build/librealsense"
    mise x -- cmake -S "$root/src/librealsense-2.59.2" -B "$root/build/librealsense" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
        -DCMAKE_OSX_SYSROOT="$sdk" \
        -DCMAKE_C_COMPILER="$cc" \
        -DCMAKE_CXX_COMPILER="$cxx" \
        -DBUILD_SHARED_LIBS=OFF \
        -DFORCE_RSUSB_BACKEND=ON \
        -DBUILD_EXAMPLES=OFF \
        -DBUILD_GRAPHICAL_EXAMPLES=OFF \
        -DBUILD_TOOLS=OFF \
        -DBUILD_UNIT_TESTS=OFF \
        -DBUILD_GLSL_EXTENSIONS=OFF \
        -DBUILD_PC_STITCHING=OFF \
        -DBUILD_WITH_OPENMP=OFF \
        -DBUILD_NETWORK_DEVICE=OFF \
        -DBUILD_WITH_DDS=OFF \
        -DIMPORT_DEPTH_CAM_FW=OFF \
        -DCHECK_FOR_UPDATES=OFF \
        -DENABLE_STATS=OFF \
        -DLIBUSB_INC="$prefix_dir/libusb/include/libusb-1.0" \
        -DLIBUSB_LIB="$prefix_dir/libusb/lib/libusb-1.0.a" \
        -DCMAKE_PREFIX_PATH="$prefix_dir/libusb" \
        -DCMAKE_INSTALL_PREFIX="$prefix_dir/librealsense"
    mise x -- cmake --build "$root/build/librealsense" --config Release -j "$jobs"
    mise x -- cmake --install "$root/build/librealsense" --config Release
    rs_archives=()
    while IFS= read -r a; do rs_archives+=("$a"); done < <(list_archives "$root/build/librealsense")
    /usr/bin/libtool -static -o "$stage/liblibrealsense2.a" "${rs_archives[@]}"

    echo ">>> [4/4] Building OpenCV and packaging XCFrameworks..."
    unpack opencv-4.14.0.tar.gz opencv-4.14.0
    rm -rf "$root/build/opencv"
    mise x -- cmake -S "$root/src/opencv-4.14.0" -B "$root/build/opencv" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
        -DCMAKE_OSX_SYSROOT="$sdk" \
        -DCMAKE_C_COMPILER="$cc" \
        -DCMAKE_CXX_COMPILER="$cxx" \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_LIST=core,imgproc,imgcodecs,highgui \
        -DBUILD_ZLIB=OFF \
        -DBUILD_PNG=ON \
        -DBUILD_JPEG=ON \
        -DWITH_TIFF=OFF \
        -DWITH_WEBP=OFF \
        -DWITH_OPENJPEG=OFF \
        -DWITH_JASPER=OFF \
        -DWITH_OPENEXR=OFF \
        -DWITH_AVIF=OFF \
        -DWITH_JPEGXL=OFF \
        -DWITH_SPNG=OFF \
        -DWITH_GDAL=OFF \
        -DWITH_GDCM=OFF \
        -DWITH_IMGCODEC_HDR=OFF \
        -DWITH_IMGCODEC_SUNRASTER=OFF \
        -DWITH_IMGCODEC_PXM=OFF \
        -DWITH_IMGCODEC_PFM=OFF \
        -DWITH_IMGCODEC_GIF=OFF \
        -DWITH_OPENCL=OFF \
        -DWITH_IPP=OFF \
        -DWITH_TBB=OFF \
        -DWITH_OPENMP=OFF \
        -DWITH_EIGEN=OFF \
        -DWITH_LAPACK=OFF \
        -DWITH_PROTOBUF=OFF \
        -DWITH_QUIRC=OFF \
        -DWITH_ITT=OFF \
        -DCV_TRACE=OFF \
        -DBUILD_TESTS=OFF \
        -DBUILD_PERF_TESTS=OFF \
        -DBUILD_EXAMPLES=OFF \
        -DBUILD_DOCS=OFF \
        -DBUILD_OPENCV_APPS=OFF \
        -DBUILD_JAVA=OFF \
        -DBUILD_OBJC=OFF \
        -DBUILD_PYTHON=OFF \
        -DCMAKE_INSTALL_PREFIX="$prefix_dir/opencv"
    mise x -- cmake --build "$root/build/opencv" --config Release -j "$jobs"
    mise x -- cmake --install "$root/build/opencv" --config Release

    cv_lib="$prefix_dir/opencv/lib"
    cv_3rd="$prefix_dir/opencv/lib/opencv4/3rdparty"
    [[ -d "$cv_3rd" ]] || cv_3rd="$root/build/opencv/3rdparty/lib"
    core_archives=("$cv_lib/libopencv_core.a")
    codec_archives=("$cv_lib/libopencv_imgcodecs.a")
    while IFS= read -r a; do
        case "$(basename "$a")" in
            liblibpng*|liblibjpeg*) codec_archives+=("$a") ;;
            *) core_archives+=("$a") ;;
        esac
    done < <(list_archives "$cv_3rd")
    /usr/bin/libtool -static -o "$stage/libopencv2.a" "${core_archives[@]}"
    cp "$cv_lib/libopencv_imgproc.a" "$stage/libOpenCVImgProc.a"
    /usr/bin/libtool -static -o "$stage/libOpenCVImgCodecs.a" "${codec_archives[@]}"
    cp "$cv_lib/libopencv_highgui.a" "$stage/libOpenCVHighGUI.a"

    for a in "$stage"/lib*.a; do
        strip -S "$a"
    done

    # Headers: -create-xcframework -library exposes <slice>/Headers as an include root
    mkdir -p "$stage/rs-headers/librealsense2" "$stage/cv-headers/opencv2"
    cp -R "$prefix_dir/librealsense/include/librealsense2/." "$stage/rs-headers/librealsense2/"
    cv_inc="$prefix_dir/opencv/include/opencv4/opencv2"
    for item in cvconfig.h opencv_modules.hpp core.hpp core imgproc.hpp imgproc imgcodecs.hpp imgcodecs highgui.hpp highgui; do
        cp -R "$cv_inc/$item" "$stage/cv-headers/opencv2/"
    done

    mkdir -p "{{frameworks_dir}}"
    wrap() {
        local name="$1" archive="$2" headers="${3:-}"
        rm -rf "{{frameworks_dir}}/${name}.xcframework"
        if [[ -n "$headers" ]]; then
            xcodebuild -create-xcframework -library "$archive" -headers "$headers" -output "{{frameworks_dir}}/${name}.xcframework"
        else
            xcodebuild -create-xcframework -library "$archive" -output "{{frameworks_dir}}/${name}.xcframework"
        fi
    }
    wrap LibUSB "$stage/libLibUSB.a"
    wrap librealsense2 "$stage/liblibrealsense2.a" "$stage/rs-headers"
    wrap opencv2 "$stage/libopencv2.a" "$stage/cv-headers"
    wrap OpenCVImgProc "$stage/libOpenCVImgProc.a"
    wrap OpenCVImgCodecs "$stage/libOpenCVImgCodecs.a"
    wrap OpenCVHighGUI "$stage/libOpenCVHighGUI.a"

    echo "Verifying static XCFrameworks..."
    for name in LibUSB librealsense2 opencv2 OpenCVImgProc OpenCVImgCodecs OpenCVHighGUI; do
        lib="$(find "{{frameworks_dir}}/${name}.xcframework" -name '*.a' | head -n 1)"
        file "$lib" | grep -q "current ar archive" || { echo "ERROR: ${name} is not a static archive" >&2; exit 1; }
        ls -lh "$lib"
    done
    if find "{{frameworks_dir}}" \( -name '*.dylib' -o -name '*.framework' \) | grep -q .; then
        echo "ERROR: dynamic artifacts remain under Frameworks/" >&2
        exit 1
    fi

# Verify AvsrMouthPipeline works from a standalone external SwiftPM package with zero extra flags
verify-consumer:
    #!/usr/bin/env bash
    set -euo pipefail
    export TMPDIR="{{repo_dir}}/.build/tmp"
    mkdir -p "$TMPDIR"
    tmp="$(mktemp -d "$TMPDIR/consumer.XXXXXX")"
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

    // Reference RealSenseFrameSource type to ensure librealsense2 + LibUSB stay linked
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
    bin_dir="$(swift build --show-bin-path)"
    mkdir -p "$bin_dir/PackageFrameworks"
    for fw in "$bin_dir"/*.framework; do
        [[ -d "$fw" ]] && ln -sfn "../$(basename "$fw")" "$bin_dir/PackageFrameworks/$(basename "$fw")"
    done
    bin="$bin_dir/ExternalConsumer"
    echo "=== otool -L ExternalConsumer ==="
    otool -L "$bin"
    if otool -L "$bin" | grep -qE '(opencv2\.framework|OpenCVImgProc\.framework|librealsense2\.framework|LibUSB\.framework|/opt/|/usr/local/|Vendor/|@rpath/lib[^ ]*\.dylib)'; then
        echo "ERROR: ExternalConsumer dynamically links a library that must be static!" >&2
        exit 1
    fi
    "$bin"
