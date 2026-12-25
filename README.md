# d435-avsr-spike (Zero-Python Native macOS Spike)

Standalone **zero-Python** macOS Apple Silicon building block combining:

- **Intel RealSense D435i (`librealsense2` v2.59.2 C++20)** — aligned `1280×720` RGB + `848×480` `Z16` depth (above `MinZ = 19.5 cm`), emitter toggle, timestamp domain telemetry (`GLOBAL_TIME` / `SYSTEM_TIME` / `HARDWARE_CLOCK`), and live IMU (`first_motion_sensor()`).
- **Google `MediaPipeTasksVision 1.5.0`** via SwiftPM `.xcframework` (`FaceLandmarker` in `.video` mode, 478 landmarks + 52 blendshapes, **no Bazel, no Python**).
- **Minimal OpenCV 4.14.0 C++** (5 modules + native Cocoa HighGUI) via a C-ABI bridge (`CRSOpenCVBridge`): `Z16` foreground slab masking (`0.25–0.75 m`), visor-resilient 3-point lower-face **4-DOF similarity warp** (`cv::estimateAffinePartial2D` on pts `61`, `291`, `4` onto canonical `20words_mean_face` → `256×256` → **`96×96` → `88×88` grayscale AVSR mouth ROI**).

## Build & Run

```bash
mise install   # pins cmake 3.31 for vendored OpenCV
swift build -c release
sudo .build/release/D435AvsrSpike models/face_landmarker.task
```

## Controls

| Key | Action |
|---|---|
| `q` / ESC | Quit |
| `m` | Toggle full 478-pt face mesh |
| `s` | Toggle `0.25–0.75 m` Z16 depth slab masking |
| `e` | Toggle IR projector emitter (`0` / `1`) |
| `w` | Save clean `96×96` grayscale mouth ROI + full UI PNG |

## Vendored Dependencies (gitignored)

- `Vendor/librealsense/` — headers + `librealsense2.2.59.2.dylib` from `jborkowski/librealsense@fix-macos-build-d435`
- `Vendor/opencv/` — minimal OpenCV 4.14.0 (`core,imgproc,imgcodecs,highgui,calib3d`, Cocoa HighGUI, no Qt/VTK/FFmpeg)
- `models/face_landmarker.task` — official MediaPipe float16 FaceLandmarker bundle
