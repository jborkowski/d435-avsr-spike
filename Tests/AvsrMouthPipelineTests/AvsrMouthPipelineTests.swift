import AvsrMouthPipeline
import CAvsrMouthMath
import Foundation
import Testing

private struct Vec3 {
    var x: Float
    var y: Float
    var z: Float

    static func + (a: Vec3, b: Vec3) -> Vec3 { Vec3(x: a.x + b.x, y: a.y + b.y, z: a.z + b.z) }
    static func - (a: Vec3, b: Vec3) -> Vec3 { Vec3(x: a.x - b.x, y: a.y - b.y, z: a.z - b.z) }
    static func * (a: Vec3, s: Float) -> Vec3 { Vec3(x: a.x * s, y: a.y * s, z: a.z * s) }
    func dot(_ b: Vec3) -> Float { x * b.x + y * b.y + z * b.z }
    func cross(_ b: Vec3) -> Vec3 {
        Vec3(x: y * b.z - z * b.y, y: z * b.x - x * b.z, z: x * b.y - y * b.x)
    }
    func norm() -> Float { sqrt(dot(self)) }
    func normalized() -> Vec3 {
        let l = norm()
        return l > 1e-6 ? self * (1.0 / l) : Vec3(x: 0, y: 0, z: 0)
    }
}

private let kWidth = 1280
private let kHeight = 720
private let kDepthScale: Float = 0.001
private let kIntrinsics = CameraIntrinsics(fx: 920, fy: 920, ppx: 640, ppy: 360, width: kWidth, height: kHeight)

private let kOuterLipIndices = [
    61, 185, 40, 39, 37, 0, 267, 269, 270, 409,
    291, 375, 321, 405, 314, 17, 84, 181, 91, 146
]

private struct SyntheticScene {
    var rgb: [UInt8]
    var z16: [UInt16]
    var landmarks: [LandmarkPoint]
    var nosePx: (Int, Int)
    var mouthCenterPx: (Int, Int)
}

private func planeBasis(yawDeg: Float, pitchDeg: Float) -> (ex: Vec3, ey: Vec3, n: Vec3) {
    let yawRad = yawDeg * .pi / 180.0
    let pitchRad = pitchDeg * .pi / 180.0
    let n = Vec3(x: tan(yawRad), y: -tan(pitchRad), z: -1.0).normalized()
    let exRaw = Vec3(x: 1, y: 0, z: 0) - n * n.x
    let ex = exRaw.normalized()
    let ey = ex.cross(n).normalized()
    return (ex, ey, n)
}

private func project(_ p: Vec3, intr: CameraIntrinsics = kIntrinsics) -> (Float, Float) {
    (intr.fx * p.x / p.z + intr.ppx, intr.fy * p.y / p.z + intr.ppy)
}

private func renderLowerFacePlane(
    centerZ: Float,
    yawDeg: Float,
    pitchDeg: Float,
    mouthWidthM: Float = 0.050,
    injectCavityAndNose: Bool = false,
    mouthOpenHalfHeightM: Float = 0.018
) -> SyntheticScene {
    var rgb = [UInt8](repeating: 0, count: kWidth * kHeight * 3)
    var z16 = [UInt16](repeating: 0, count: kWidth * kHeight)

    let center = Vec3(x: 0, y: 0, z: centerZ)
    let (ex, ey, n) = planeBasis(yawDeg: yawDeg, pitchDeg: pitchDeg)
    let d = n.dot(center)

    let nose3D = center + ey * (-0.022)
    let noseProj = project(nose3D)
    let mL3D = center + ex * (-mouthWidthM * 0.5)
    let mR3D = center + ex * (mouthWidthM * 0.5)
    let mLProj = project(mL3D)
    let mRProj = project(mR3D)
    let mcProj = project(center)

    // Bounding scan window in image space
    for v in 120..<600 {
        let ry = (Float(v) - kIntrinsics.ppy) / kIntrinsics.fy
        for u in 320..<960 {
            let rx = (Float(u) - kIntrinsics.ppx) / kIntrinsics.fx
            let r = Vec3(x: rx, y: ry, z: 1.0)
            let denom = n.dot(r)
            if denom >= -0.05 { continue }
            let t = d / denom
            if t <= 0.1 || t >= 2.0 { continue }
            let p = r * t
            let rel = p - center
            let s = rel.dot(ex)
            let y = rel.dot(ey)
            if abs(s) > 0.14 || abs(y) > 0.14 { continue }

            var depthM = p.z
            if injectCavityAndNose {
                // Open mouth cavity: deep offset + sparse Z==0 dropout holes
                let mx = s / 0.026
                let my = y / max(0.008, mouthOpenHalfHeightM)
                if mx * mx + my * my <= 1.0 {
                    depthM = ((u + v) % 3 == 0) ? 0.0 : (p.z + 0.12)
                }
                // Protruding nose tip cone (4 cm closer)
                let nd = hypot(s, y + 0.022)
                if nd <= 0.013 {
                    depthM = p.z - 0.040 * (1.0 - nd / 0.013)
                }
            }

            if depthM > 0 {
                z16[v * kWidth + u] = UInt16(clamping: Int((depthM / kDepthScale).rounded()))
            }

            // Smooth multi-frequency texture tied to physical plane coordinates (meters)
            // so homography frontalization recovers an identical crop across scale/tilt/pucker.
            let gx = sin(s * 2.0 * .pi / 0.026)
            let gy = sin(y * 2.0 * .pi / 0.024)
            let gdiag = cos((s + y) * 2.0 * .pi / 0.045)
            let lumaF = 128.0 + 55.0 * gx + 35.0 * gy + 25.0 * gdiag
            let val = UInt8(clamping: Int(lumaF.rounded()))
            let idx = (v * kWidth + u) * 3
            rgb[idx] = val
            rgb[idx + 1] = val
            rgb[idx + 2] = val
        }
    }

    // Build 478-pt landmark array with accurate lower-face anchors & outer lip polygon
    var landmarks = [LandmarkPoint](repeating: LandmarkPoint(x: 0.5, y: 0.5, z: 0), count: 478)
    landmarks[61] = LandmarkPoint(x: mLProj.0 / Float(kWidth), y: mLProj.1 / Float(kHeight), z: 0)
    landmarks[291] = LandmarkPoint(x: mRProj.0 / Float(kWidth), y: mRProj.1 / Float(kHeight), z: 0)
    landmarks[4] = LandmarkPoint(x: noseProj.0 / Float(kWidth), y: noseProj.1 / Float(kHeight), z: 0)

    for (k, lmIdx) in kOuterLipIndices.enumerated() {
        let ang = Float(k) * (2.0 * .pi / Float(kOuterLipIndices.count)) + .pi
        let lx = cos(ang) * (mouthWidthM * 0.5)
        let ly = sin(ang) * mouthOpenHalfHeightM
        let pt = project(center + ex * lx + ey * ly)
        landmarks[lmIdx] = LandmarkPoint(x: pt.0 / Float(kWidth), y: pt.1 / Float(kHeight), z: 0)
    }

    return SyntheticScene(
        rgb: rgb,
        z16: z16,
        landmarks: landmarks,
        nosePx: (Int(noseProj.0.rounded()), Int(noseProj.1.rounded())),
        mouthCenterPx: (Int(mcProj.0.rounded()), Int(mcProj.1.rounded()))
    )
}

private func meanAbsDiff(_ a: [UInt8], _ b: [UInt8]) -> Float {
    precondition(a.count == b.count && !a.isEmpty)
    var sum: Float = 0
    for i in 0..<a.count {
        sum += abs(Float(a[i]) - Float(b[i]))
    }
    return sum / Float(a.count)
}

private func normalizedCrossCorrelation(_ a: [UInt8], _ b: [UInt8]) -> Float {
    precondition(a.count == b.count && !a.isEmpty)
    let n = Float(a.count)
    var ma: Float = 0
    var mb: Float = 0
    for i in 0..<a.count {
        ma += Float(a[i])
        mb += Float(b[i])
    }
    ma /= n
    mb /= n
    var num: Float = 0
    var da: Float = 0
    var db: Float = 0
    for i in 0..<a.count {
        let xa = Float(a[i]) - ma
        let xb = Float(b[i]) - mb
        num += xa * xb
        da += xa * xa
        db += xb * xb
    }
    let denom = sqrt(da * db)
    return denom > 1e-6 ? num / denom : 0
}

@Test("Z16 depth slab masks background faces before detection and closes small interior holes")
func depthSlabGatingMasksBackgroundAndClosesHoles() {
    var rgb = [UInt8](repeating: 0, count: kWidth * kHeight * 3)
    var z16 = [UInt16](repeating: 0, count: kWidth * kHeight)
    var outRgba = [UInt8](repeating: 0, count: kWidth * kHeight * 4)

    // Foreground face patch at 0.45 m
    for y in 200..<400 {
        for x in 450..<650 {
            let idx = (y * kWidth + x) * 3
            rgb[idx] = 180; rgb[idx + 1] = 120; rgb[idx + 2] = 90
            z16[y * kWidth + x] = 450
        }
    }
    // Small 6x6 interior stereo dropout hole (Z == 0) inside foreground
    for y in 295..<301 {
        for x in 545..<551 {
            z16[y * kWidth + x] = 0
        }
    }
    // Background face/monitor patch at 1.50 m
    for y in 200..<400 {
        for x in 900..<1100 {
            let idx = (y * kWidth + x) * 3
            rgb[idx] = 220; rgb[idx + 1] = 210; rgb[idx + 2] = 200
            z16[y * kWidth + x] = 1500
        }
    }
    // Far background Z==0 patch
    for y in 50..<150 {
        for x in 50..<150 {
            let idx = (y * kWidth + x) * 3
            rgb[idx] = 250; rgb[idx + 1] = 40; rgb[idx + 2] = 40
            z16[y * kWidth + x] = 0
        }
    }

    let fgRatio = rgb.withUnsafeBufferPointer { rgbBuf in
        z16.withUnsafeBufferPointer { zBuf in
            outRgba.withUnsafeMutableBufferPointer { dstBuf in
                MouthGeometryEngine.buildDetectionRGBA(
                    rgb: rgbBuf.baseAddress!,
                    width: kWidth,
                    height: kHeight,
                    rgbStride: kWidth * 3,
                    z16: zBuf.baseAddress!,
                    z16StrideBytes: kWidth * 2,
                    depthScale: kDepthScale,
                    slabMinM: 0.25,
                    slabMaxM: 0.75,
                    slabGatingEnabled: true,
                    holeClosePx: 15,
                    outRGBA: dstBuf.baseAddress!
                )
            }
        }
    }

    #expect(fgRatio > 0.03 && fgRatio < 0.06)

    // Foreground pixel preserved
    let fgOff = (250 * kWidth + 500) * 4
    #expect(outRgba[fgOff] == 180 && outRgba[fgOff + 1] == 120 && outRgba[fgOff + 2] == 90 && outRgba[fgOff + 3] == 255)

    // Small interior hole bridged by morphological closing
    let holeOff = (298 * kWidth + 548) * 4
    #expect(outRgba[holeOff] == 180 && outRgba[holeOff + 1] == 120 && outRgba[holeOff + 2] == 90)

    // Background 1.50 m face strictly zeroed
    let bgOff = (300 * kWidth + 1000) * 4
    #expect(outRgba[bgOff] == 0 && outRgba[bgOff + 1] == 0 && outRgba[bgOff + 2] == 0 && outRgba[bgOff + 3] == 255)

    // Background Z==0 patch strictly zeroed
    let z0Off = (100 * kWidth + 100) * 4
    #expect(outRgba[z0Off] == 0 && outRgba[z0Off + 1] == 0 && outRgba[z0Off + 2] == 0)

    // With slab gating disabled, background 1.50 m face passes through unchanged
    rgb.withUnsafeBufferPointer { rgbBuf in
        z16.withUnsafeBufferPointer { zBuf in
            outRgba.withUnsafeMutableBufferPointer { dstBuf in
                _ = MouthGeometryEngine.buildDetectionRGBA(
                    rgb: rgbBuf.baseAddress!,
                    width: kWidth,
                    height: kHeight,
                    rgbStride: kWidth * 3,
                    z16: zBuf.baseAddress!,
                    z16StrideBytes: kWidth * 2,
                    depthScale: kDepthScale,
                    slabMinM: 0.25,
                    slabMaxM: 0.75,
                    slabGatingEnabled: false,
                    holeClosePx: 15,
                    outRGBA: dstBuf.baseAddress!
                )
            }
        }
    }
    #expect(outRgba[bgOff] == 220 && outRgba[bgOff + 1] == 210 && outRgba[bgOff + 2] == 200)
}

@Test("Rigid cheek/chin plane fit excludes open mouth cavity and protruding nose tip")
func rigidPlaneFitExcludesCavityAndNose() {
    var cfg = AvsrPipelineConfig()
    cfg.anchorEmaTauSec = 0
    cfg.planeEmaTauSec = 0
    let engine = MouthGeometryEngine(config: cfg)

    let scene = renderLowerFacePlane(
        centerZ: 0.45,
        yawDeg: 12.0,
        pitchDeg: -8.0,
        injectCavityAndNose: true,
        mouthOpenHalfHeightM: 0.020
    )

    let out = scene.rgb.withUnsafeBufferPointer { rgbBuf in
        scene.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!,
                width: kWidth,
                height: kHeight,
                rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!,
                z16StrideBytes: kWidth * 2,
                depthScale: kDepthScale,
                intrinsics: kIntrinsics,
                landmarks: scene.landmarks,
                dtSec: 0.033,
                capturePlaneSampleMask: true
            )
        }
    }
    let result = out.result
    let mask = out.planeSampleMask

    #expect(result.has_pose == 1)
    #expect(result.pose_ok == 1)
    #expect(abs(result.yaw_deg - 12.0) < 1.5)
    #expect(abs(result.pitch_deg - (-8.0)) < 1.5)
    #expect(result.warp_mode == WarpMode.homography3D.rawValue)

    if let m = mask {
        // Mouth center and nose tip must be strictly excluded from plane sampling
        #expect(m[scene.mouthCenterPx.1 * kWidth + scene.mouthCenterPx.0] == 0)
        #expect(m[scene.nosePx.1 * kWidth + scene.nosePx.0] == 0)
    } else {
        Issue.record("Expected plane sample mask to be populated")
    }

    // Off-axis yaw = +35 deg must fail pose gate
    engine.reset()
    let offAxis = renderLowerFacePlane(centerZ: 0.45, yawDeg: 35.0, pitchDeg: 0.0, injectCavityAndNose: true)
    let offOut = offAxis.rgb.withUnsafeBufferPointer { rgbBuf in
        offAxis.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!,
                width: kWidth,
                height: kHeight,
                rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!,
                z16StrideBytes: kWidth * 2,
                depthScale: kDepthScale,
                intrinsics: kIntrinsics,
                landmarks: offAxis.landmarks,
                dtSec: 0.033
            )
        }
    }
    let offResult = offOut.result
    #expect(offResult.has_pose == 1)
    #expect(offResult.pose_ok == 0)
    #expect(offResult.yaw_deg > 32.0)
}

@Test("3D planar homography eliminates lip-puckering scale breathing and distance/tilt drift")
func homographyKillsScaleBreathingAndDistanceDrift() {
    var cfg = AvsrPipelineConfig()
    cfg.anchorEmaTauSec = 0
    cfg.planeEmaTauSec = 0
    let engine = MouthGeometryEngine(config: cfg)

    let rest = renderLowerFacePlane(centerZ: 0.45, yawDeg: 0, pitchDeg: 0, mouthWidthM: 0.050)
    let restOut = rest.rgb.withUnsafeBufferPointer { rgbBuf in
        rest.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!, z16StrideBytes: kWidth * 2, depthScale: kDepthScale,
                intrinsics: kIntrinsics, landmarks: rest.landmarks, dtSec: 0.033
            )
        }
    }
    let restRes = restOut.result

    // Puckered mouth (40% narrower corners on exact same 3D face plane)
    engine.reset()
    let puckered = renderLowerFacePlane(centerZ: 0.45, yawDeg: 0, pitchDeg: 0, mouthWidthM: 0.030)
    let puckOut = puckered.rgb.withUnsafeBufferPointer { rgbBuf in
        puckered.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!, z16StrideBytes: kWidth * 2, depthScale: kDepthScale,
                intrinsics: kIntrinsics, landmarks: puckered.landmarks, dtSec: 0.033
            )
        }
    }
    let puckRes = puckOut.result

    #expect(restRes.warp_mode == WarpMode.homography3D.rawValue)
    #expect(puckRes.warp_mode == WarpMode.homography3D.rawValue)

    let scale2DJump = abs(puckRes.scale_2d - restRes.scale_2d) / restRes.scale_2d
    let scale3DJump = abs(puckRes.scale_3d - restRes.scale_3d) / restRes.scale_3d
    #expect(scale2DJump > 0.25)
    #expect(scale3DJump < 0.02)

    let mad = meanAbsDiff(restOut.roi96x96Gray, puckOut.roi96x96Gray)
    #expect(mad < 2.0)

    // Move closer/further and tilt: 0.35 m -> 0.55 m with yaw=18, pitch=-12
    engine.reset()
    let tiltedFar = renderLowerFacePlane(centerZ: 0.55, yawDeg: 18.0, pitchDeg: -12.0, mouthWidthM: 0.050)
    let farOut = tiltedFar.rgb.withUnsafeBufferPointer { rgbBuf in
        tiltedFar.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!, z16StrideBytes: kWidth * 2, depthScale: kDepthScale,
                intrinsics: kIntrinsics, landmarks: tiltedFar.landmarks, dtSec: 0.033
            )
        }
    }
    let farRes = farOut.result

    #expect(farRes.warp_mode == WarpMode.homography3D.rawValue)
    let ncc = normalizedCrossCorrelation(restOut.roi96x96Gray, farOut.roi96x96Gray)
    #expect(ncc > 0.95)
}

@Test("Closed-form 3-point 2D similarity recovers exact scale and roll without LMEDS jitter")
func closedFormSimilarityFallbackIsExactAndDeterministic() {
    var cfg = AvsrPipelineConfig()
    cfg.anchorEmaTauSec = 0
    let engine = MouthGeometryEngine(config: cfg)

    // Canonical mean lower-face coords:
    //   mL = (107.168, 157.196), mR = (152.193, 156.987), nose = (128.870, 137.303)
    // Apply inverse similarity: scale_src = 2.0 (so recovered scale_2d = 0.5), roll = +15 deg (image->canonical)
    let targetPts: [(Float, Float)] = [
        (107.168, 157.196),
        (152.193, 156.987),
        (128.870, 137.303),
    ]
    let desiredScale: Float = 0.5
    let desiredRollDeg: Float = 15.0
    let invScale = 1.0 / desiredScale
    let invAngle = -desiredRollDeg * .pi / 180.0
    let c = cos(invAngle)
    let s = sin(invAngle)
    let offsetX: Float = 640.0
    let offsetY: Float = 360.0

    let anchors: [LandmarkPoint] = targetPts.map { (qx, qy) in
        let dx = qx - 129.0
        let dy = qy - 150.0
        let px = offsetX + invScale * (c * dx - s * dy)
        let py = offsetY + invScale * (s * dx + c * dy)
        return LandmarkPoint(x: px / Float(kWidth), y: py / Float(kHeight), z: 0)
    }

    let rgb = [UInt8](repeating: 120, count: kWidth * kHeight * 3)
    let r1 = rgb.withUnsafeBufferPointer { rgbBuf in
        engine.process(
            rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
            z16: nil, z16StrideBytes: 0, depthScale: kDepthScale,
            intrinsics: nil, landmarks: anchors, dtSec: 0.033
        ).result
    }
    let r2 = rgb.withUnsafeBufferPointer { rgbBuf in
        engine.process(
            rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
            z16: nil, z16StrideBytes: 0, depthScale: kDepthScale,
            intrinsics: nil, landmarks: anchors, dtSec: 0.033
        ).result
    }

    #expect(r1.warp_mode == WarpMode.similarity2D.rawValue)
    #expect(abs(r1.scale_2d - desiredScale) < 0.005)
    #expect(abs(r1.roll_deg - desiredRollDeg) < 0.2)
    #expect(r1.scale_2d == r2.scale_2d)
    #expect(r1.roll_deg == r2.roll_deg)
}

@Test("88x88 float32 tensor matches CenterCrop(88) and mean=0.421, std=0.165 normalization")
func tensorNormalizationMatchesContract() {
    var cfg = AvsrPipelineConfig()
    cfg.anchorEmaTauSec = 0
    cfg.planeEmaTauSec = 0
    let engine = MouthGeometryEngine(config: cfg)
    let scene = renderLowerFacePlane(centerZ: 0.45, yawDeg: 0, pitchDeg: 0)

    let out = scene.rgb.withUnsafeBufferPointer { rgbBuf in
        scene.z16.withUnsafeBufferPointer { zBuf in
            engine.process(
                rgb: rgbBuf.baseAddress!, width: kWidth, height: kHeight, rgbStride: kWidth * 3,
                z16: zBuf.baseAddress!, z16StrideBytes: kWidth * 2, depthScale: kDepthScale,
                intrinsics: kIntrinsics, landmarks: scene.landmarks, dtSec: 0.033
            )
        }
    }

    let roi96 = out.roi96x96Gray
    let tensor88 = out.tensor88x88
    #expect(roi96.count == 9216)
    #expect(tensor88.count == 7744)

    for r in 0..<88 {
        for c in 0..<88 {
            let px = roi96[(r + 4) * 96 + (c + 4)]
            let expected = (Float(px) / 255.0 - 0.421) / 0.165
            #expect(abs(tensor88[r * 88 + c] - expected) < 1e-5)
        }
    }
}

@Test("FrameRatePacer outputs 25 fps from 30 fps input and SensorClockTracker stays strictly monotonic")
func pacerAndSensorClockTrackerBehavior() {
    var pacer = FrameRatePacer(targetFps: 25.0, sourceFps: 30.0)
    var emitted = 0
    let srcStepNs: UInt64 = 33_333_333
    for i in 0..<300 {
        let tNs = UInt64(i) * srcStepNs
        if case .emit = pacer.step(timestampNs: tNs) {
            emitted += 1
        }
    }
    #expect(abs(emitted - 250) <= 1)

    var clock = SensorClockTracker()
    var prev = -1
    let inputs: [(Double, UInt64)] = [
        (1000.0, 10_000_000),
        (1033.3, 43_300_000),
        (1033.3, 76_600_000), // duplicate sensor ts
        (1066.6, 110_000_000),
        (5.0, 143_300_000),    // simulated wrap / backward jump
        (38.3, 176_600_000),
    ]
    for (cMs, hNs) in inputs {
        let ts = clock.nextTimestampMs(colorTimestampMs: cMs, hostMonotonicNs: hNs)
        #expect(ts > prev)
        prev = ts
    }

    // Verify zero cumulative rounding drift at ideal 30 fps (33.3333 ms/frame)
    var driftClock = SensorClockTracker()
    var lastTs = -1
    for i in 0..<60 {
        let ts = driftClock.nextTimestampMs(
            colorTimestampMs: Double(i) * (1000.0 / 30.0),
            hostMonotonicNs: UInt64(i) * 33_333_333
        )
        #expect(ts > lastTs)
        lastTs = ts
    }
    #expect(abs(lastTs - 1967) <= 1)

    // Verify stall handling reports exact missed slots and avoids catch-up bursts
    var stallPacer = FrameRatePacer(targetFps: 25.0, sourceFps: 30.0)
    #expect(stallPacer.step(timestampNs: 0) == .emit(droppedSlots: 0))
    #expect(stallPacer.step(timestampNs: 200_000_000) == .emit(droppedSlots: 4))
    #expect(stallPacer.step(timestampNs: 210_000_000) == .skip)
}

private final class StubFrameSource: RgbdFrameSource {
    private var frames: [(scene: SyntheticScene, rgba: [UInt8], colorDom: TimestampDomain, depthDom: TimestampDomain, tsMs: Double, hostNs: UInt64)]
    private var idx = 0

    init(frames: [(scene: SyntheticScene, rgba: [UInt8], colorDom: TimestampDomain, depthDom: TimestampDomain, tsMs: Double, hostNs: UInt64)]) {
        self.frames = frames
    }

    func grabFrame(timeoutMs: Int) throws -> RawRgbdFrame? {
        guard idx < frames.count else { return nil }
        let item = frames[idx]
        idx += 1
        return item.scene.rgb.withUnsafeBufferPointer { rgbBuf in
            item.scene.z16.withUnsafeBufferPointer { zBuf in
                item.rgba.withUnsafeBufferPointer { rgbaBuf in
                    RawRgbdFrame(
                        rgbData: rgbBuf.baseAddress!,
                        rgbStride: kWidth * 3,
                        z16Data: zBuf.baseAddress!,
                        z16StrideBytes: kWidth * 2,
                        width: kWidth,
                        height: kHeight,
                        depthScale: kDepthScale,
                        detectionRgbaData: rgbaBuf.baseAddress!,
                        detectionRgbaBytes: item.rgba.count,
                        foregroundRatio: 0.25,
                        intrinsics: kIntrinsics,
                        hostMonotonicNs: item.hostNs,
                        colorTimestampMs: item.tsMs,
                        colorTimestampDomain: item.colorDom,
                        depthTimestampMs: item.tsMs,
                        depthTimestampDomain: item.depthDom,
                        timestampDomainMismatch: item.colorDom != item.depthDom,
                        emitterEnabled: true,
                        slabGatingEnabled: true,
                        imu: nil
                    )
                }
            }
        }
    }

    @discardableResult
    func setEmitterEnabled(_ enabled: Bool) -> Bool { true }
    func setSlabGatingEnabled(_ enabled: Bool, slabMinM: Float, slabMaxM: Float, holeClosePx: Int) {}
}

private final class StubDetector: FaceLandmarkDetecting {
    var landmarks: [LandmarkPoint] = []
    func detect(rgbaData: [UInt8], width: Int, height: Int, timestampMs: Int) throws -> FaceDetectionOutput {
        FaceDetectionOutput(landmarks: landmarks)
    }
}

@Test("AvsrMouthPipeline defaults emitter=true and dropOffAxis, flags domain mismatch, and serves RingBuffer")
func pipelineEndToEndPoseGatingAndRingBuffer() throws {
    var cfg = AvsrPipelineConfig()
    #expect(cfg.emitterEnabled == true)
    #expect(cfg.poseGatePolicy == .dropOffAxis)
    cfg.anchorEmaTauSec = 0
    cfg.planeEmaTauSec = 0

    let onAxisScene = renderLowerFacePlane(centerZ: 0.45, yawDeg: 5.0, pitchDeg: 0.0)
    let offAxisScene = renderLowerFacePlane(centerZ: 0.45, yawDeg: 35.0, pitchDeg: 0.0)
    let rgba = [UInt8](repeating: 0, count: kWidth * kHeight * 4)

    let stubSource = StubFrameSource(frames: [
        (onAxisScene, rgba, .globalTime, .globalTime, 1000.0, 0),
        (onAxisScene, rgba, .globalTime, .systemTime, 1050.0, 50_000_000),
        (offAxisScene, rgba, .globalTime, .globalTime, 1100.0, 100_000_000),
    ])
    let detector = StubDetector()
    detector.landmarks = onAxisScene.landmarks

    let pipeline = AvsrMouthPipeline(config: cfg, source: stubSource, detector: detector)

    // Frame 1: on-axis, matching domains -> emitted
    let step1 = try pipeline.step(timeoutMs: 100)
    #expect(step1?.step.emittedFrame != nil)
    #expect(step1?.step.emittedFrame?.poseOk == true)
    #expect(step1?.step.emittedFrame?.timestampDomainMismatch == false)

    // Frame 2: on-axis, mismatched domains -> emitted with mismatch flag recorded
    let step2 = try pipeline.step(timeoutMs: 100)
    #expect(step2?.step.emittedFrame != nil)
    #expect(step2?.step.emittedFrame?.timestampDomainMismatch == true)

    // Frame 3: off-axis yaw=35 -> dropped by .dropOffAxis policy
    detector.landmarks = offAxisScene.landmarks
    let step3 = try pipeline.step(timeoutMs: 100)
    #expect(step3?.step.emittedFrame == nil)

    let stats = pipeline.stats
    #expect(stats.capturedFrames == 3)
    #expect(stats.emittedFrames == 2)
    #expect(stats.droppedOffAxis == 1)
    #expect(stats.timestampMismatchFrames == 1)

    let window = pipeline.recentFrames(fromMonotonicNs: 0, toMonotonicNs: 60_000_000)
    #expect(window.count == 2)
    #expect(window[0].tensor88x88.count == 7744)
    #expect(window[0].roi96x96Gray.count == 9216)
}
