# d435-avsr-spike

Modular, self-contained macOS Apple Silicon (`arm64`) Swift/C++20 AVSR mouth-tracking library (`AvsrMouthPipeline`) and optional diagnostic CLI (`D435AvsrSpike`) built on `librealsense2`, `MediaPipeTasksVision 1.5.0`, and minimal OpenCV 4.14.0.

## Requirements

- macOS on Apple Silicon (`arm64`), deployment target macOS 14+
- Swift 6.0+ (SwiftPM or Xcode)
- `just` for repository task recipes
- Intel RealSense D435i with `sudo` on macOS 12+ for raw USB access via `LibUSB`

## Package Targets

| Target | Role |
|---|---|
| `CAvsrMouthMath` | C++20 geometry engine: `Z16` slab masking + morphological closing + SIMD RGB→RGBA, closed-form 3-point 4-DOF similarity solver, rigid cheek/chin/upper-lip-base 3D plane fit (excluding mouth cavity & nose tip), `110 mm × 110 mm` 3D planar homography frontalization, `88×88` normalized `float32` tensor (`mean=0.421, std=0.165`) |
| `CRSCapture` | Headless `librealsense2` D435i capture (`emitter=1` default for RGB+Z16), dual color+depth timestamp domain checks, slab-gated RGBA preparation in C++ prior to detection, IMU callback |
| `AvsrMouthPipeline` | Reusable Swift library (no GUI dependency; does not link `OpenCVImgCodecs` or `OpenCVHighGUI`) |
| `CRSPreviewUI` | Optional OpenCV HighGUI diagnostic viewer showing RGB + 3D quad + plane sample mask, aligned `Z16` depth, side-by-side `3D Frontal (110mm)` vs `2D Similarity Only` `96×96` crops, clock domain sync status, IMU, and blendshapes |
| `D435AvsrSpike` | Thin CLI consumer (`--headless`, `--emitter 0|1`, `--no-slab`, `--drop-off-axis`, `--output-fps <fps>`) |

## Using `AvsrMouthPipeline` in Another Project

`Package.swift` has zero `.unsafeFlags`, zero manual `-rpath` flags, and bundles all native macOS `arm64` dependencies as XCFrameworks under `Frameworks/`. Other SwiftPM and Xcode projects can consume it directly without extra linker settings:

```swift
dependencies: [
    // Local checkout:
    .package(path: "/path/to/d435-avsr-spike"),
    // Or remote Git URL:
    // .package(url: "https://github.com/jborkowski/d435-avsr-spike.git", from: "0.1.0"),
],
targets: [
    .target(
        name: "YourApp",
        dependencies: [
            .product(name: "AvsrMouthPipeline", package: "d435-avsr-spike"),
        ]
    ),
]
```

Minimal usage:

```swift
import AvsrMouthPipeline

let config = AvsrPipelineConfig()
let source = try RealSenseFrameSource(config: config)
let detector = try MediaPipeLandmarkDetector(modelPath: "/path/to/face_landmarker.task")
let pipeline = AvsrMouthPipeline(config: config, source: source, detector: detector)

if let (_, result) = try pipeline.step(), let frame = result.emittedFrame {
    // frame.tensor88x88: [Float] (7744 elements, normalized with mean=0.421, std=0.165)
    // frame.roi96x96Gray: [UInt8] (9216 elements)
}
```

The library is headless (`OpenCVImgCodecs` and `OpenCVHighGUI` are only linked by `CRSPreviewUI`). The MediaPipe model bundle (`face_landmarker.task`) is not bundled inside the library and must be provided by the host app at runtime.

## Public API Overview

| Type | Role |
|---|---|
| `AvsrMouthPipeline` | End-to-end pipeline orchestrating capture, slab-gated detection, 3D pose gating, homography frontalization, `25 fps` pacing, and ring-buffer storage |
| `AvsrPipelineConfig` | Stream dimensions, frame rates, emitter/slab defaults, pose-gate policy, EMA time constants, and tensor normalization parameters |
| `MouthRoiFrame` | Emitted output frame containing `roi96x96Gray`, `roi2d96x96Gray`, `tensor88x88`, pose/warp metadata, timestamp domains, IMU sample, and blendshapes |
| `RealSenseFrameSource` / `RgbdFrameSource` | `librealsense2` D435i frame source implementation and protocol for custom RGB-D sources |
| `MediaPipeLandmarkDetector` / `FaceLandmarkDetecting` | MediaPipe `FaceLandmarker` wrapper (VIDEO mode) and protocol for custom landmark detectors |
| `MouthGeometryEngine` | Safe Swift wrapper over `CAvsrMouthMath` for direct slab gating, plane fitting, homography warping, and tensor normalization |
| `RingBuffer` | Thread-safe fixed-capacity ring buffer with monotonic nanosecond window queries (`frames(fromMonotonicNs:toMonotonicNs:)`) |
| `FrameRatePacer` | Nearest-slot monotonic frame-rate pacer (e.g., `30 fps` capture → `25 fps` output) reporting skipped/dropped slots |
| `SensorClockTracker` | Produces strictly monotonically increasing millisecond timestamps for MediaPipe VIDEO mode across sensor clock wraps or jumps |

## Build, Test & Run

If Xcode's license has not been accepted, prefix `just test` / `just build` with `DEVELOPER_DIR=/Library/Developer/CommandLineTools`. Regenerating XCFrameworks with `just package-frameworks` requires Xcode (`xcodebuild`).

```bash
just test
just build
just run models/face_landmarker.task
```

Headless mode (emits periodic stats at `25 fps` without opening a window):

```bash
just run --headless --drop-off-axis models/face_landmarker.task
```

Verify standalone external SwiftPM consumption (builds and runs a temporary package outside this repo with zero extra flags):

```bash
just verify-consumer
```

## Preview Controls

| Key | Action |
|---|---|
| `q` / ESC | Quit |
| `s` | Toggle `Z16` foreground slab gating applied before MediaPipe detection |
| `e` | Toggle IR projector emitter (`1` / `0`) |
| `p` | Toggle rigid cheek/chin plane-sample mask overlay |
| `m` | Toggle full 478-point face mesh |
| `w` | Save `mouth_3d_96x96_*.png`, `mouth_2d_96x96_*.png`, and `preview_frame_*.png` |

## Bundled Frameworks & Local Inputs

Prebuilt macOS `arm64` XCFrameworks bundled locally under `Frameworks/`:
- `LibUSB.xcframework`, `librealsense2.xcframework` — RealSense capture & USB transport (no Homebrew path dependency)
- `opencv2.xcframework`, `OpenCVImgProc.xcframework` — minimal OpenCV core & image processing used by `CAvsrMouthMath`
- `OpenCVImgCodecs.xcframework`, `OpenCVHighGUI.xcframework` — optional preview UI dependencies (used only by `CRSPreviewUI`)

Remote Google MediaPipe Tasks Vision `1.5.0` XCFrameworks fetched automatically by SwiftPM:
- `MediaPipeTasksCommonBinary` (`MediaPipeTasksCommon-1.5.0.xcframework.zip`)
- `MediaPipeTasksRuntime` (`MediaPipeTasksRuntime-1.5.0.xcframework.zip`)
- `MediaPipeTasksGpuRuntime` (`MediaPipeTasksGpuRuntime-1.5.0.xcframework.zip`)
- `MediaPipeTasksGraphRuntime` (`MediaPipeTasksGraphRuntime-1.5.0.xcframework.zip`)
- `MediaPipeTasksVision` (`MediaPipeTasksVision-1.5.0.xcframework.zip`)

The gitignored `Vendor/` directory is only needed if regenerating `Frameworks/` via `just package-frameworks`:
- `Vendor/librealsense/` — `include/` and `lib/librealsense2*.dylib`
- `Vendor/opencv/` — `include/opencv4/` and `lib/libopencv_*.dylib` (`core,imgproc,imgcodecs,highgui`)

Place the MediaPipe model bundle at `models/face_landmarker.task` (gitignored) to run the CLI or the MediaPipe runtime test.
