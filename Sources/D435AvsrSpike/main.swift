import CoreGraphics
import CRSOpenCVBridge
import Foundation
import MediaPipeTasksCommon
import MediaPipeTasksVision

private final class AtomicFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false
    func set() {
        lock.lock()
        value = true
        lock.unlock()
    }
    func get() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return value
    }
}

private let shouldQuit = AtomicFlag()

private func makeCGImageFromRGB(
    rgbData: UnsafePointer<UInt8>,
    width: Int,
    height: Int,
    stride: Int,
    rgbaBuffer: inout [UInt8]
) -> CGImage? {
    let needed = width * height * 4
    if rgbaBuffer.count != needed {
        rgbaBuffer = [UInt8](repeating: 255, count: needed)
    }

    rgbaBuffer.withUnsafeMutableBufferPointer { dst in
        guard let dstBase = dst.baseAddress else { return }
        for y in 0..<height {
            let srcRow = rgbData.advanced(by: y * stride)
            var dstIdx = y * width * 4
            for x in 0..<width {
                let s = x * 3
                dstBase[dstIdx] = srcRow[s]
                dstBase[dstIdx + 1] = srcRow[s + 1]
                dstBase[dstIdx + 2] = srcRow[s + 2]
                dstBase[dstIdx + 3] = 255
                dstIdx += 4
            }
        }
    }

    let data = Data(rgbaBuffer)
    guard let provider = CGDataProvider(data: data as CFData) else { return nil }
    return CGImage(
        width: width,
        height: height,
        bitsPerComponent: 8,
        bitsPerPixel: 32,
        bytesPerRow: width * 4,
        space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
        provider: provider,
        decode: nil,
        shouldInterpolate: false,
        intent: .defaultIntent
    )
}

@main
struct D435AvsrSpikeApp {
    static func main() {
        let modelPath = CommandLine.arguments.count > 1
            ? CommandLine.arguments[1]
            : "models/face_landmarker.task"

        guard FileManager.default.fileExists(atPath: modelPath) else {
            fputs("ERROR: FaceLandmarker model not found at \(modelPath)\n", stderr)
            exit(1)
        }

        // Handle Ctrl-C cleanly
        signal(SIGINT) { _ in
            shouldQuit.set()
        }

        print("Initializing MediaPipeTasksVision 1.5.0 FaceLandmarker...")
        let baseOptions = BaseOptions(modelAssetPath: modelPath, delegate: .cpu)
        let options = FaceLandmarkerOptions(
            baseOptions: baseOptions,
            runningMode: .video,
            numFaces: 1,
            minFaceDetectionConfidence: 0.5,
            minFacePresenceConfidence: 0.5,
            minTrackingConfidence: 0.5,
            outputFaceBlendshapes: true,
            outputFacialTransformationMatrixes: false
        )

        let landmarker: FaceLandmarker
        do {
            landmarker = try FaceLandmarker(options: options)
        } catch {
            fputs("ERROR: Failed to create FaceLandmarker: \(error)\n", stderr)
            exit(1)
        }

        print("Starting RealSense D435i (1280x720 RGB8 + 848x480 Z16 @ 30fps, emitter=0)...")
        var errBuf = [CChar](repeating: 0, count: 512)
        guard let handle = rs_cv_create(1280, 720, 848, 480, 30, 0, &errBuf, Int32(errBuf.count)) else {
            let msg = errBuf.withUnsafeBufferPointer { ptr in
                ptr.baseAddress.map { String(cString: $0) } ?? "unknown error"
            }
            fputs("ERROR: rs_cv_create failed: \(msg)\n", stderr)
            fputs("Hint: run with sudo on macOS 12+ for raw USB access via libusb.\n", stderr)
            exit(1)
        }
        defer { rs_cv_destroy(handle) }

        print("Spike running! Controls: q/ESC quit, m mesh, s depth slab, e emitter, w save 96x96 PNG")
        fflush(stdout)

        var frame = RSFrameView()
        var rgbaBuffer = [UInt8]()
        var landmarkBuf = [RSLandmark2D]()
        var blendshapeBuf = [RSBlendshape]()
        var lastTimestampMs: Int = -1
        let startMono = DispatchTime.now().uptimeNanoseconds

        while !shouldQuit.get() {
            let rc = rs_cv_grab_frame(handle, &frame, 5000, &errBuf, Int32(errBuf.count))
            if rc == 1 {
                continue // timeout
            }
            if rc != 0 {
                let msg = errBuf.withUnsafeBufferPointer { ptr in
                    ptr.baseAddress.map { String(cString: $0) } ?? "unknown error"
                }
                fputs("ERROR: rs_cv_grab_frame failed: \(msg)\n", stderr)
                break
            }

            // Strictly monotonically increasing integer ms required by MediaPipe VIDEO mode
            var tsMs = Int((DispatchTime.now().uptimeNanoseconds - startMono) / 1_000_000)
            if tsMs <= lastTimestampMs {
                tsMs = lastTimestampMs + 1
            }
            lastTimestampMs = tsMs

            landmarkBuf.removeAll(keepingCapacity: true)
            blendshapeBuf.removeAll(keepingCapacity: true)

            if let rgbPtr = frame.rgb_data,
               let cgImage = makeCGImageFromRGB(
                   rgbData: rgbPtr,
                   width: Int(frame.width),
                   height: Int(frame.height),
                   stride: Int(frame.stride),
                   rgbaBuffer: &rgbaBuffer
               )
            {
                do {
                    let mpImage = try MPImage(cgImage: cgImage)
                    let result = try landmarker.detect(videoFrame: mpImage, timestampInMilliseconds: tsMs)
                    if let firstFace = result.faceLandmarks.first {
                        landmarkBuf.reserveCapacity(firstFace.count)
                        for lm in firstFace {
                            landmarkBuf.append(RSLandmark2D(x: lm.x, y: lm.y, z: lm.z))
                        }
                    }
                    if let firstBS = result.faceBlendshapes.first {
                        blendshapeBuf.reserveCapacity(firstBS.categories.count)
                        for cat in firstBS.categories {
                            var entry = RSBlendshape(name: (0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0), score: cat.score)
                            if let cname = cat.categoryName {
                                let utf8 = Array(cname.utf8.prefix(31))
                                withUnsafeMutableBytes(of: &entry.name) { raw in
                                    for (i, b) in utf8.enumerated() {
                                        raw[i] = b
                                    }
                                }
                            }
                            blendshapeBuf.append(entry)
                        }
                    }
                } catch {
                    fputs("WARN: MediaPipe detect failed: \(error)\n", stderr)
                }
            }

            var key: Int32 = 0
            let quit = landmarkBuf.withUnsafeBufferPointer { lmPtr in
                blendshapeBuf.withUnsafeBufferPointer { bsPtr in
                    rs_cv_process_and_show(
                        handle,
                        lmPtr.baseAddress, Int32(lmPtr.count),
                        bsPtr.baseAddress, Int32(bsPtr.count),
                        &key
                    )
                }
            }
            if quit != 0 {
                break
            }
        }
    }
}
