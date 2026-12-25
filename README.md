# d435-avsr-spike

Modular macOS Apple Silicon Swift/C++20 AVSR mouth-tracking library (`AvsrMouthPipeline`) and optional diagnostic CLI (`D435AvsrSpike`) built on `librealsense2`, `MediaPipeTasksVision 1.5.0`, and minimal OpenCV 4.14.0.

## Package Targets

| Target | Role |
|---|---|
| `CAvsrMouthMath` | C++20 geometry engine: `Z16` slab masking + morphological closing + SIMD RGB→RGBA, closed-form 3-point 4-DOF similarity solver, rigid cheek/chin/upper-lip-base 3D plane fit (excluding mouth cavity & nose tip), `110 mm × 110 mm` 3D planar homography frontalization, `88×88` normalized `float32` tensor (`mean=0.421, std=0.165`) |
| `CRSCapture` | Headless `librealsense2` D435i capture (`emitter=1` default for RGB+Z16), dual color+depth timestamp domain checks, slab-gated RGBA preparation in C++ prior to detection, IMU callback |
| `AvsrMouthPipeline` | Reusable Swift library (no GUI dependency) exposing `MouthRoiFrame`, `FrameRatePacer` (`25 fps`), `SensorClockTracker`, `RingBuffer`, `PoseGatePolicy`, and runtime emitter/slab toggles |
| `CRSPreviewUI` | Optional OpenCV HighGUI diagnostic viewer showing RGB + 3D quad + plane sample mask, aligned `Z16` depth, side-by-side `3D Frontal (110mm)` vs `2D Similarity Only` `96×96` crops, clock domain sync status, IMU, and blendshapes |
| `D435AvsrSpike` | Thin CLI consumer (`--headless`, `--emitter 0|1`, `--no-slab`, `--drop-off-axis`, `--output-fps <fps>`) |

## Build, Test & Run

If Xcode's license has not been accepted, prefix `swift` commands with `DEVELOPER_DIR=/Library/Developer/CommandLineTools`.

```bash
DEVELOPER_DIR=/Library/Developer/CommandLineTools swift test
DEVELOPER_DIR=/Library/Developer/CommandLineTools swift build -c release
sudo .build/release/D435AvsrSpike models/face_landmarker.task
```

Headless mode (emits periodic stats at `25 fps` without opening a window):

```bash
sudo .build/release/D435AvsrSpike --headless --drop-off-axis models/face_landmarker.task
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

## Local Dependencies (gitignored)

Place prebuilt local artifacts under:
- `Vendor/librealsense/` — `include/` and `lib/librealsense2*.dylib`
- `Vendor/opencv/` — `include/opencv4/` and `lib/libopencv_*.dylib` (`core,imgproc,imgcodecs,highgui,calib3d`)
- `models/face_landmarker.task` — MediaPipe FaceLandmarker model bundle
