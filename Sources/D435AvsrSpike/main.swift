import AvsrMouthPipeline
import CAvsrMouthMath
import CRSPreviewUI
import Foundation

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

private struct CliOptions {
    var modelPath = "models/face_landmarker.task"
    var headless = false
    var emitterEnabled = true
    var slabGatingEnabled = true
    var dropOffAxis = true
    var outputFps: Double = 25.0
}

private func parseArgs(_ args: [String]) -> CliOptions {
    var opts = CliOptions()
    var i = 1
    while i < args.count {
        let arg = args[i]
        switch arg {
        case "--headless":
            opts.headless = true
        case "--no-slab":
            opts.slabGatingEnabled = false
        case "--drop-off-axis":
            opts.dropOffAxis = true
        case "--annotate-only":
            opts.dropOffAxis = false
        case "--emitter":
            if i + 1 < args.count {
                i += 1
                opts.emitterEnabled = (args[i] != "0" && args[i].lowercased() != "false")
            }
        case "--output-fps":
            if i + 1 < args.count, let v = Double(args[i + 1]) {
                i += 1
                opts.outputFps = max(1.0, v)
            }
        case "--model":
            if i + 1 < args.count {
                i += 1
                opts.modelPath = args[i]
            }
        default:
            if !arg.hasPrefix("-") {
                opts.modelPath = arg
            }
        }
        i += 1
    }
    return opts
}

private func makePreviewBlendshape(_ bs: BlendshapeScore) -> RSPreviewBlendshape {
    var entry = RSPreviewBlendshape(
        name: (0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0),
        score: bs.score
    )
    let utf8 = Array(bs.name.utf8.prefix(31))
    withUnsafeMutableBytes(of: &entry.name) { raw in
        for (i, b) in utf8.enumerated() {
            raw[i] = b
        }
    }
    return entry
}

@main
struct D435AvsrSpikeApp {
    static func main() {
        let opts = parseArgs(CommandLine.arguments)
        signal(SIGINT) { _ in shouldQuit.set() }

        var config = AvsrPipelineConfig()
        config.emitterEnabled = opts.emitterEnabled
        config.slabGatingEnabled = opts.slabGatingEnabled
        config.targetOutputFps = opts.outputFps
        config.poseGatePolicy = opts.dropOffAxis ? .dropOffAxis : .annotateOnly

        let detector: MediaPipeLandmarkDetector
        do {
            detector = try MediaPipeLandmarkDetector(modelPath: opts.modelPath)
        } catch {
            fputs("ERROR: \(error.localizedDescription)\n", stderr)
            exit(1)
        }

        let source: RealSenseFrameSource
        do {
            source = try RealSenseFrameSource(config: config)
        } catch {
            fputs("ERROR: \(error.localizedDescription)\n", stderr)
            fputs("Hint: run with sudo on macOS 12+ for raw USB access via libusb.\n", stderr)
            exit(1)
        }

        let pipeline = AvsrMouthPipeline(config: config, source: source, detector: detector)

        let previewUI: OpaquePointer? = opts.headless
            ? nil
            : rs_preview_create("D435i AVSR Mouth Pipeline")
        defer {
            if let ui = previewUI {
                rs_preview_destroy(ui)
            }
        }

        print(
            "Running D435i AVSR pipeline (1280x720 RGB8 + 848x480 Z16 @ \(config.captureFps)fps -> " +
            "\(Int(config.targetOutputFps))fps, emitter=\(config.emitterEnabled ? 1 : 0), " +
            "slabGate=\(config.slabGatingEnabled ? 1 : 0), headless=\(opts.headless))"
        )
        if !opts.headless {
            print("Controls: q/ESC quit, s slab gate, e emitter, p plane mask, m mesh, w save 3D/2D PNGs")
        }
        fflush(stdout)

        var lastLogNs: UInt64 = 0
        var loggedFaceLock = false

        while !shouldQuit.get() {
            do {
                guard let (raw, stepResult) = try pipeline.step(
                    timeoutMs: 5000,
                    captureDiagnostics: previewUI != nil
                ) else {
                    continue
                }

                if !loggedFaceLock, let diag = stepResult.diagnostics, diag.hasRoi {
                    loggedFaceLock = true
                    print("Locked: \(diag.landmarks.count) landmarks, warp=\(diag.warpMode), noseZ=\(String(format: "%.1f", diag.anchorDepthM.2 * 100))cm")
                    fflush(stdout)
                }

                if opts.headless {
                    if let emitted = stepResult.emittedFrame,
                       lastLogNs == 0 || emitted.hostMonotonicNs &- lastLogNs >= 1_000_000_000 {
                        lastLogNs = emitted.hostMonotonicNs
                        let s = pipeline.stats
                        print(
                            "emitted=\(s.emittedFrames) cap=\(s.capturedFrames) skip=\(s.skippedForPacing) " +
                            "dropPose=\(s.droppedOffAxis) warp=\(emitted.warpMode) poseOk=\(emitted.poseOk) " +
                            "yaw=\(String(format: "%+.1f", emitted.yawDeg)) pitch=\(String(format: "%+.1f", emitted.pitchDeg)) " +
                            "s3d=\(String(format: "%.3f", emitted.scale3D)) s2d=\(String(format: "%.3f", emitted.scale2D)) " +
                            "mismatch=\(emitted.timestampDomainMismatch)"
                        )
                        fflush(stdout)
                    }
                    continue
                }

                guard let ui = previewUI, let diag = stepResult.diagnostics else { continue }

                var mouthCopy = diag.rawMathResult
                let cLandmarks = diag.landmarks.map { AvsrLandmark2D(x: $0.x, y: $0.y, z: $0.z) }
                let cBlendshapes = diag.blendshapes.map { makePreviewBlendshape($0) }

                let key: Int32 = withUnsafePointer(to: &mouthCopy) { mouthPtr in
                    diag.roi96x96Gray.withUnsafeBufferPointer { r3dBuf in
                        diag.roi2d96x96Gray.withUnsafeBufferPointer { r2dBuf in
                            cLandmarks.withUnsafeBufferPointer { lmBuf in
                                cBlendshapes.withUnsafeBufferPointer { bsBuf in
                                    let render: (UnsafePointer<UInt8>?) -> Int32 = { maskPtr in
                                        var input = RSPreviewInput(
                                            rgb_data: raw.rgbData,
                                            rgb_stride: Int32(raw.rgbStride),
                                            z16_data: raw.z16Data,
                                            z16_stride_bytes: Int32(raw.z16StrideBytes),
                                            width: Int32(raw.width),
                                            height: Int32(raw.height),
                                            depth_scale: raw.depthScale,
                                            slab_min_m: pipeline.config.slabMinM,
                                            slab_max_m: pipeline.config.slabMaxM,
                                            slab_gating_enabled: raw.slabGatingEnabled ? 1 : 0,
                                            emitter_enabled: raw.emitterEnabled ? 1 : 0,
                                            foreground_ratio: raw.foregroundRatio,
                                            mouth: mouthPtr,
                                            roi_96x96: r3dBuf.baseAddress,
                                            roi_2d_96x96: r2dBuf.baseAddress,
                                            plane_sample_mask: maskPtr,
                                            landmarks: lmBuf.baseAddress,
                                            num_landmarks: Int32(lmBuf.count),
                                            blendshapes: bsBuf.baseAddress,
                                            num_blendshapes: Int32(bsBuf.count),
                                            capture_fps: diag.captureFps,
                                            output_fps: diag.outputFps,
                                            color_timestamp_domain: raw.colorTimestampDomain.rawValue,
                                            depth_timestamp_domain: raw.depthTimestampDomain.rawValue,
                                            timestamp_domain_mismatch: raw.timestampDomainMismatch ? 1 : 0,
                                            pose_gate_enforced: pipeline.config.poseGatePolicy == .dropOffAxis ? 1 : 0,
                                            imu_valid: raw.imu != nil ? 1 : 0,
                                            ax: raw.imu?.ax ?? 0,
                                            ay: raw.imu?.ay ?? 0,
                                            az: raw.imu?.az ?? 0,
                                            gx: raw.imu?.gx ?? 0,
                                            gy: raw.imu?.gy ?? 0,
                                            gz: raw.imu?.gz ?? 0,
                                            imu_count: Int32(raw.imu?.count ?? 0)
                                        )
                                        return rs_preview_render(ui, &input)
                                    }
                                    if let mask = diag.planeSampleMask {
                                        return mask.withUnsafeBufferPointer { render($0.baseAddress) }
                                    } else {
                                        return render(nil)
                                    }
                                }
                            }
                        }
                    }
                }

                switch key {
                case Int32(Character("q").asciiValue!), 27:
                    return
                case Int32(Character("s").asciiValue!):
                    pipeline.setSlabGatingEnabled(!pipeline.config.slabGatingEnabled)
                case Int32(Character("e").asciiValue!):
                    pipeline.setEmitterEnabled(!pipeline.config.emitterEnabled)
                case Int32(Character("m").asciiValue!):
                    rs_preview_toggle_mesh(ui)
                case Int32(Character("p").asciiValue!):
                    rs_preview_toggle_plane_mask(ui)
                case Int32(Character("w").asciiValue!):
                    var msgBuf = [CChar](repeating: 0, count: 512)
                    if rs_preview_save_snapshot(ui, &msgBuf, Int32(msgBuf.count)) != 0 {
                        let msg = msgBuf.withUnsafeBufferPointer { ptr in
                            ptr.baseAddress.map { String(cString: $0) } ?? ""
                        }
                        print(msg)
                        fflush(stdout)
                    }
                default:
                    break
                }
            } catch {
                fputs("ERROR: \(error.localizedDescription)\n", stderr)
                break
            }
        }
    }
}
