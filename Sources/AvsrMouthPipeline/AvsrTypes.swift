import CAvsrMouthMath
import Foundation

public enum PoseGatePolicy: Sendable, Equatable {
    case dropOffAxis
    case annotateOnly
}

public enum WarpMode: Int32, Sendable, Equatable {
    case none = 0
    case homography3D = 1
    case metricScale2D = 2
    case similarity2D = 3
}

public enum TimestampDomain: Int32, Sendable, Equatable {
    case unknown = -1
    case hardwareClock = 0
    case systemTime = 1
    case globalTime = 2
}

public enum GateReason: Sendable, Equatable {
    case ok
    case noFace
    case depthUnavailable
    case offAxisPose
    case timestampDomainMismatch
}

public struct CameraIntrinsics: Sendable, Equatable {
    public var fx: Float
    public var fy: Float
    public var ppx: Float
    public var ppy: Float
    public var width: Int
    public var height: Int

    public init(fx: Float, fy: Float, ppx: Float, ppy: Float, width: Int, height: Int) {
        self.fx = fx
        self.fy = fy
        self.ppx = ppx
        self.ppy = ppy
        self.width = width
        self.height = height
    }

    public init(cValue: AvsrIntrinsics) {
        self.fx = cValue.fx
        self.fy = cValue.fy
        self.ppx = cValue.ppx
        self.ppy = cValue.ppy
        self.width = Int(cValue.width)
        self.height = Int(cValue.height)
    }

    public var cValue: AvsrIntrinsics {
        AvsrIntrinsics(
            fx: fx,
            fy: fy,
            ppx: ppx,
            ppy: ppy,
            width: Int32(width),
            height: Int32(height)
        )
    }
}

public struct ImuSample: Sendable, Equatable {
    public var ax: Float
    public var ay: Float
    public var az: Float
    public var gx: Float
    public var gy: Float
    public var gz: Float
    public var count: Int

    public init(ax: Float, ay: Float, az: Float, gx: Float, gy: Float, gz: Float, count: Int) {
        self.ax = ax
        self.ay = ay
        self.az = az
        self.gx = gx
        self.gy = gy
        self.gz = gz
        self.count = count
    }
}

public struct LandmarkPoint: Sendable, Equatable {
    public var x: Float
    public var y: Float
    public var z: Float

    public init(x: Float, y: Float, z: Float = 0) {
        self.x = x
        self.y = y
        self.z = z
    }

    public var cValue: AvsrLandmark2D {
        AvsrLandmark2D(x: x, y: y, z: z)
    }
}

public struct BlendshapeScore: Sendable, Equatable {
    public var name: String
    public var score: Float

    public init(name: String, score: Float) {
        self.name = name
        self.score = score
    }
}

public struct AvsrPipelineConfig: Sendable, Equatable {
    public var colorWidth: Int = 1280
    public var colorHeight: Int = 720
    public var depthWidth: Int = 848
    public var depthHeight: Int = 480
    public var captureFps: Int = 30
    public var targetOutputFps: Double = 25.0
    public var emitterEnabled: Bool = true
    public var slabGatingEnabled: Bool = true
    public var slabMinM: Float = 0.25
    public var slabMaxM: Float = 0.75
    public var holeClosePx: Int = 15
    public var metricCropSizeM: Float = 0.110
    public var restMouthWidthM: Float = 0.0516
    public var maxYawDeg: Float = 25.0
    public var maxPitchDeg: Float = 25.0
    public var anchorEmaTauSec: Float = 0.06
    public var planeEmaTauSec: Float = 0.20
    public var planeHoldGraceSec: Float = 0.25
    public var normMean: Float = 0.421
    public var normStd: Float = 0.165
    public var poseGatePolicy: PoseGatePolicy = .dropOffAxis
    public var gateOnTimestampMismatch: Bool = false
    public var ringBufferCapacity: Int = 512

    public init() {}

    public var mathConfig: AvsrMathConfig {
        AvsrMathConfig(
            slab_min_m: slabMinM,
            slab_max_m: slabMaxM,
            hole_close_px: Int32(holeClosePx),
            metric_crop_size_m: metricCropSizeM,
            rest_mouth_width_m: restMouthWidthM,
            max_yaw_deg: maxYawDeg,
            max_pitch_deg: maxPitchDeg,
            anchor_ema_tau_sec: anchorEmaTauSec,
            plane_ema_tau_sec: planeEmaTauSec,
            plane_hold_grace_sec: planeHoldGraceSec,
            norm_mean: normMean,
            norm_std: normStd
        )
    }
}

public struct MouthRoiFrame: Sendable {
    public let roi96x96Gray: [UInt8]
    public let roi2d96x96Gray: [UInt8]
    public let tensor88x88: [Float]
    public let hostMonotonicNs: UInt64
    public let colorTimestampMs: Double
    public let colorTimestampDomain: TimestampDomain
    public let depthTimestampMs: Double
    public let depthTimestampDomain: TimestampDomain
    public let timestampDomainMismatch: Bool
    public let warpMode: WarpMode
    public let hasPose: Bool
    public let poseOk: Bool
    public let gateReason: GateReason
    public let yawDeg: Float
    public let pitchDeg: Float
    public let rollDeg: Float
    public let noseDepthM: Float
    public let planeCenterDepthM: Float
    public let planeInlierCount: Int
    public let scale3D: Float
    public let scale2D: Float
    public let emitterEnabled: Bool
    public let slabGatingEnabled: Bool
    public let foregroundRatio: Float
    public let imu: ImuSample?
    public let blendshapes: [BlendshapeScore]
}

public struct PipelineDiagnostics: Sendable {
    public let width: Int
    public let height: Int
    public let rgbStride: Int
    public let z16StrideBytes: Int
    public let depthScale: Float
    public let foregroundRatio: Float
    public let emitterEnabled: Bool
    public let slabGatingEnabled: Bool
    public let colorTimestampDomain: TimestampDomain
    public let depthTimestampDomain: TimestampDomain
    public let timestampDomainMismatch: Bool
    public let captureFps: Float
    public let outputFps: Float
    public let imu: ImuSample?
    public let landmarks: [LandmarkPoint]
    public let blendshapes: [BlendshapeScore]
    public let hasRoi: Bool
    public let has2dRoi: Bool
    public let hasPose: Bool
    public let poseOk: Bool
    public let hasQuad3d: Bool
    public let warpMode: WarpMode
    public let gateReason: GateReason
    public let yawDeg: Float
    public let pitchDeg: Float
    public let rollDeg: Float
    public let scale3D: Float
    public let scale2D: Float
    public let planeInlierCount: Int
    public let anchorDepthM: (Float, Float, Float)
    public let planeNormal: (Float, Float, Float)
    public let smoothedAnchorsPx: [Float]
    public let quad3dPx: [Float]
    public let rawMathResult: AvsrMouthResult
    public let roi96x96Gray: [UInt8]
    public let roi2d96x96Gray: [UInt8]
    public let planeSampleMask: [UInt8]?
}

public struct PipelineStats: Sendable, Equatable {
    public var capturedFrames: Int = 0
    public var emittedFrames: Int = 0
    public var skippedForPacing: Int = 0
    public var droppedNoFace: Int = 0
    public var droppedOffAxis: Int = 0
    public var droppedTimestampMismatch: Int = 0
    public var droppedSlotsBehind: Int = 0
    public var timestampMismatchFrames: Int = 0

    public init() {}
}

public struct PipelineStepResult: Sendable {
    public let emittedFrame: MouthRoiFrame?
    public let diagnostics: PipelineDiagnostics?
    public let pacedOut: Bool
}

public struct RawRgbdFrame {
    public let rgbData: UnsafePointer<UInt8>
    public let rgbStride: Int
    public let z16Data: UnsafePointer<UInt16>?
    public let z16StrideBytes: Int
    public let width: Int
    public let height: Int
    public let depthScale: Float
    public let detectionRgbaData: UnsafePointer<UInt8>
    public let detectionRgbaBytes: Int
    public let foregroundRatio: Float
    public let intrinsics: CameraIntrinsics
    public let hostMonotonicNs: UInt64
    public let colorTimestampMs: Double
    public let colorTimestampDomain: TimestampDomain
    public let depthTimestampMs: Double
    public let depthTimestampDomain: TimestampDomain
    public let timestampDomainMismatch: Bool
    public let emitterEnabled: Bool
    public let slabGatingEnabled: Bool
    public let imu: ImuSample?

    public init(
        rgbData: UnsafePointer<UInt8>,
        rgbStride: Int,
        z16Data: UnsafePointer<UInt16>?,
        z16StrideBytes: Int,
        width: Int,
        height: Int,
        depthScale: Float,
        detectionRgbaData: UnsafePointer<UInt8>,
        detectionRgbaBytes: Int,
        foregroundRatio: Float,
        intrinsics: CameraIntrinsics,
        hostMonotonicNs: UInt64,
        colorTimestampMs: Double,
        colorTimestampDomain: TimestampDomain,
        depthTimestampMs: Double,
        depthTimestampDomain: TimestampDomain,
        timestampDomainMismatch: Bool,
        emitterEnabled: Bool,
        slabGatingEnabled: Bool,
        imu: ImuSample?
    ) {
        self.rgbData = rgbData
        self.rgbStride = rgbStride
        self.z16Data = z16Data
        self.z16StrideBytes = z16StrideBytes
        self.width = width
        self.height = height
        self.depthScale = depthScale
        self.detectionRgbaData = detectionRgbaData
        self.detectionRgbaBytes = detectionRgbaBytes
        self.foregroundRatio = foregroundRatio
        self.intrinsics = intrinsics
        self.hostMonotonicNs = hostMonotonicNs
        self.colorTimestampMs = colorTimestampMs
        self.colorTimestampDomain = colorTimestampDomain
        self.depthTimestampMs = depthTimestampMs
        self.depthTimestampDomain = depthTimestampDomain
        self.timestampDomainMismatch = timestampDomainMismatch
        self.emitterEnabled = emitterEnabled
        self.slabGatingEnabled = slabGatingEnabled
        self.imu = imu
    }
}
