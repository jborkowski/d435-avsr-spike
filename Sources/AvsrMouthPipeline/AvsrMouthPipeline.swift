import CAvsrMouthMath
import Foundation

/// Reusable AVSR mouth-tracking pipeline combining depth-slab-gated detection,
/// rigid lower-face 3D plane-normal pose gating, 3D planar homography frontalization
/// (110 mm x 110 mm -> 96x96 -> 88x88 float32), and 25 fps output pacing.
public final class AvsrMouthPipeline {
    public private(set) var config: AvsrPipelineConfig
    public let source: RgbdFrameSource
    public let detector: FaceLandmarkDetecting
    public let ringBuffer: RingBuffer<MouthRoiFrame>

    private let geometry: MouthGeometryEngine
    private var pacer: FrameRatePacer
    private var clockTracker = SensorClockTracker()
    private var rgbaScratch: [UInt8] = []
    private var lastFrameNs: UInt64?

    private let stateLock = NSLock()
    private var _stats = PipelineStats()

    // FPS tracking
    private var captureFpsWindowStartNs: UInt64 = 0
    private var captureFpsFrames: Int = 0
    private var captureFps: Float = 0
    private var outputFpsWindowStartNs: UInt64 = 0
    private var outputFpsFrames: Int = 0
    private var outputFps: Float = 0

    public init(
        config: AvsrPipelineConfig = AvsrPipelineConfig(),
        source: RgbdFrameSource,
        detector: FaceLandmarkDetecting
    ) {
        self.config = config
        self.source = source
        self.detector = detector
        self.geometry = MouthGeometryEngine(config: config)
        self.pacer = FrameRatePacer(targetFps: config.targetOutputFps, sourceFps: Double(config.captureFps))
        self.ringBuffer = RingBuffer<MouthRoiFrame>(capacity: max(1, config.ringBufferCapacity))
    }

    public var stats: PipelineStats {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _stats
    }

    public func recentFrames(fromMonotonicNs startNs: UInt64, toMonotonicNs endNs: UInt64) -> [MouthRoiFrame] {
        ringBuffer.frames(fromMonotonicNs: startNs, toMonotonicNs: endNs)
    }

    @discardableResult
    public func setEmitterEnabled(_ enabled: Bool) -> Bool {
        let ok = source.setEmitterEnabled(enabled)
        if ok {
            config.emitterEnabled = enabled
        }
        return ok
    }

    public func setSlabGatingEnabled(_ enabled: Bool) {
        config.slabGatingEnabled = enabled
        source.setSlabGatingEnabled(
            enabled,
            slabMinM: config.slabMinM,
            slabMaxM: config.slabMaxM,
            holeClosePx: config.holeClosePx
        )
    }

    /// Grabs one frame from `source`, runs slab-gated detection, 3D plane-normal pose gating,
    /// homography frontalization, and 25 fps pacing.
    /// Returns nil on capture timeout.
    public func step(
        timeoutMs: Int = 5000,
        captureDiagnostics: Bool = false
    ) throws -> (rawFrame: RawRgbdFrame, step: PipelineStepResult)? {
        guard let raw = try source.grabFrame(timeoutMs: timeoutMs) else {
            return nil
        }

        let stepResult = try processFrame(raw, captureDiagnostics: captureDiagnostics)
        return (raw, stepResult)
    }

    /// Processes an already-grabbed `RawRgbdFrame`.
    public func processFrame(
        _ raw: RawRgbdFrame,
        captureDiagnostics: Bool = false
    ) throws -> PipelineStepResult {
        updateCaptureFps(raw.hostMonotonicNs)
        let dtSec: Float
        if let prev = lastFrameNs, raw.hostMonotonicNs >= prev {
            dtSec = Float(raw.hostMonotonicNs - prev) / 1_000_000_000.0
        } else {
            dtSec = Float(1.0 / max(1.0, Double(config.captureFps)))
        }
        lastFrameNs = raw.hostMonotonicNs

        // Copy slab-gated RGBA buffer prepared in CRSCapture.
        let neededBytes = raw.detectionRgbaBytes
        if rgbaScratch.count != neededBytes {
            rgbaScratch = [UInt8](repeating: 0, count: neededBytes)
        }
        rgbaScratch.withUnsafeMutableBufferPointer { dst in
            guard let dstBase = dst.baseAddress else { return }
            memcpy(dstBase, raw.detectionRgbaData, neededBytes)
        }

        let mpTimestampMs = clockTracker.nextTimestampMs(
            colorTimestampMs: raw.colorTimestampMs,
            hostMonotonicNs: raw.hostMonotonicNs
        )

        let detection = try detector.detect(
            rgbaData: rgbaScratch,
            width: raw.width,
            height: raw.height,
            timestampMs: mpTimestampMs
        )

        let geom = geometry.process(
            rgb: raw.rgbData,
            width: raw.width,
            height: raw.height,
            rgbStride: raw.rgbStride,
            z16: raw.z16Data,
            z16StrideBytes: raw.z16StrideBytes,
            depthScale: raw.depthScale,
            intrinsics: raw.intrinsics.fx > 1.0 ? raw.intrinsics : nil,
            landmarks: detection.landmarks,
            dtSec: dtSec,
            capturePlaneSampleMask: captureDiagnostics
        )
        let mathResult = geom.result

        let hasRoi = mathResult.has_roi != 0
        let hasPose = mathResult.has_pose != 0
        let poseOk = mathResult.pose_ok != 0
        let warpMode = WarpMode(rawValue: mathResult.warp_mode) ?? .none

        let gateReason: GateReason
        if !hasRoi {
            gateReason = .noFace
        } else if raw.timestampDomainMismatch && config.gateOnTimestampMismatch {
            gateReason = .timestampDomainMismatch
        } else if !hasPose {
            gateReason = .depthUnavailable
        } else if !poseOk {
            gateReason = .offAxisPose
        } else {
            gateReason = .ok
        }

        stateLock.lock()
        _stats.capturedFrames += 1
        if raw.timestampDomainMismatch {
            _stats.timestampMismatchFrames += 1
        }
        stateLock.unlock()

        // 25 fps pacing decision
        let pacing = pacer.step(timestampNs: raw.hostMonotonicNs)
        var emitted: MouthRoiFrame? = nil
        let pacedOut: Bool

        switch pacing {
        case .skip:
            pacedOut = false
            stateLock.lock()
            _stats.skippedForPacing += 1
            stateLock.unlock()
        case .emit(let droppedSlots):
            pacedOut = true
            if droppedSlots > 0 {
                stateLock.lock()
                _stats.droppedSlotsBehind += droppedSlots
                stateLock.unlock()
            }

            if !hasRoi {
                stateLock.lock()
                _stats.droppedNoFace += 1
                stateLock.unlock()
            } else if raw.timestampDomainMismatch && config.gateOnTimestampMismatch {
                stateLock.lock()
                _stats.droppedTimestampMismatch += 1
                stateLock.unlock()
            } else if config.poseGatePolicy == .dropOffAxis && !poseOk {
                stateLock.lock()
                _stats.droppedOffAxis += 1
                stateLock.unlock()
            } else {
                let frame = makeMouthRoiFrame(
                    raw: raw,
                    geom: geom,
                    warpMode: warpMode,
                    gateReason: gateReason,
                    blendshapes: detection.blendshapes
                )
                ringBuffer.append(frame)
                emitted = frame
                updateOutputFps(raw.hostMonotonicNs)
                stateLock.lock()
                _stats.emittedFrames += 1
                stateLock.unlock()
            }
        }

        let diagnostics: PipelineDiagnostics?
        if captureDiagnostics {
            diagnostics = makeDiagnostics(
                raw: raw,
                detection: detection,
                geom: geom,
                warpMode: warpMode,
                gateReason: gateReason
            )
        } else {
            diagnostics = nil
        }

        return PipelineStepResult(emittedFrame: emitted, diagnostics: diagnostics, pacedOut: pacedOut)
    }

    private func updateCaptureFps(_ nowNs: UInt64) {
        if captureFpsWindowStartNs == 0 {
            captureFpsWindowStartNs = nowNs
            captureFpsFrames = 0
            return
        }
        captureFpsFrames += 1
        let elapsed = nowNs >= captureFpsWindowStartNs ? Double(nowNs - captureFpsWindowStartNs) / 1e9 : 0
        if elapsed >= 0.5 {
            captureFps = Float(Double(captureFpsFrames) / elapsed)
            captureFpsFrames = 0
            captureFpsWindowStartNs = nowNs
        }
    }

    private func updateOutputFps(_ nowNs: UInt64) {
        if outputFpsWindowStartNs == 0 {
            outputFpsWindowStartNs = nowNs
            outputFpsFrames = 0
            return
        }
        outputFpsFrames += 1
        let elapsed = nowNs >= outputFpsWindowStartNs ? Double(nowNs - outputFpsWindowStartNs) / 1e9 : 0
        if elapsed >= 0.5 {
            outputFps = Float(Double(outputFpsFrames) / elapsed)
            outputFpsFrames = 0
            outputFpsWindowStartNs = nowNs
        }
    }

    private func makeMouthRoiFrame(
        raw: RawRgbdFrame,
        geom: MouthGeometryOutput,
        warpMode: WarpMode,
        gateReason: GateReason,
        blendshapes: [BlendshapeScore]
    ) -> MouthRoiFrame {
        let r = geom.result
        return MouthRoiFrame(
            roi96x96Gray: geom.roi96x96Gray,
            roi2d96x96Gray: geom.roi2d96x96Gray,
            tensor88x88: geom.tensor88x88,
            hostMonotonicNs: raw.hostMonotonicNs,
            colorTimestampMs: raw.colorTimestampMs,
            colorTimestampDomain: raw.colorTimestampDomain,
            depthTimestampMs: raw.depthTimestampMs,
            depthTimestampDomain: raw.depthTimestampDomain,
            timestampDomainMismatch: raw.timestampDomainMismatch,
            warpMode: warpMode,
            hasPose: r.has_pose != 0,
            poseOk: r.pose_ok != 0,
            gateReason: gateReason,
            yawDeg: r.yaw_deg,
            pitchDeg: r.pitch_deg,
            rollDeg: r.roll_deg,
            noseDepthM: r.anchor_z_m.2,
            planeCenterDepthM: r.plane_center_z_m,
            planeInlierCount: Int(r.plane_inlier_count),
            scale3D: r.scale_3d,
            scale2D: r.scale_2d,
            emitterEnabled: raw.emitterEnabled,
            slabGatingEnabled: raw.slabGatingEnabled,
            foregroundRatio: raw.foregroundRatio,
            imu: raw.imu,
            blendshapes: blendshapes
        )
    }

    private func makeDiagnostics(
        raw: RawRgbdFrame,
        detection: FaceDetectionOutput,
        geom: MouthGeometryOutput,
        warpMode: WarpMode,
        gateReason: GateReason
    ) -> PipelineDiagnostics {
        var r = geom.result
        let anchors = withUnsafeBytes(of: &r.smoothed_anchors_px) { Array($0.bindMemory(to: Float.self)) }
        let quad = withUnsafeBytes(of: &r.quad_3d_px) { Array($0.bindMemory(to: Float.self)) }
        return PipelineDiagnostics(
            width: raw.width,
            height: raw.height,
            rgbStride: raw.rgbStride,
            z16StrideBytes: raw.z16StrideBytes,
            depthScale: raw.depthScale,
            foregroundRatio: raw.foregroundRatio,
            emitterEnabled: raw.emitterEnabled,
            slabGatingEnabled: raw.slabGatingEnabled,
            colorTimestampDomain: raw.colorTimestampDomain,
            depthTimestampDomain: raw.depthTimestampDomain,
            timestampDomainMismatch: raw.timestampDomainMismatch,
            captureFps: captureFps,
            outputFps: outputFps,
            imu: raw.imu,
            landmarks: detection.landmarks,
            blendshapes: detection.blendshapes,
            hasRoi: r.has_roi != 0,
            has2dRoi: r.has_2d_roi != 0,
            hasPose: r.has_pose != 0,
            poseOk: r.pose_ok != 0,
            hasQuad3d: r.has_quad_3d != 0,
            warpMode: warpMode,
            gateReason: gateReason,
            yawDeg: r.yaw_deg,
            pitchDeg: r.pitch_deg,
            rollDeg: r.roll_deg,
            scale3D: r.scale_3d,
            scale2D: r.scale_2d,
            planeInlierCount: Int(r.plane_inlier_count),
            anchorDepthM: r.anchor_z_m,
            planeNormal: r.plane_normal,
            smoothedAnchorsPx: anchors,
            quad3dPx: quad,
            rawMathResult: geom.result,
            roi96x96Gray: geom.roi96x96Gray,
            roi2d96x96Gray: geom.roi2d96x96Gray,
            planeSampleMask: geom.planeSampleMask
        )
    }
}
