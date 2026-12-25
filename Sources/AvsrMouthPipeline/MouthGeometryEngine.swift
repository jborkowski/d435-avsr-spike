import CAvsrMouthMath
import Foundation

public struct MouthGeometryOutput: Sendable {
    public let result: AvsrMouthResult
    public let roi96x96Gray: [UInt8]
    public let roi2d96x96Gray: [UInt8]
    public let tensor88x88: [Float]
    public let planeSampleMask: [UInt8]?
}

/// Safe Swift wrapper around the C++20 `CAvsrMouthMath` geometry & preprocessing engine.
public final class MouthGeometryEngine {
    private var handle: OpaquePointer

    public init(config: AvsrPipelineConfig = AvsrPipelineConfig()) {
        var cCfg = config.mathConfig
        guard let h = avsr_math_create(&cCfg) else {
            fatalError("avsr_math_create returned nil")
        }
        self.handle = h
    }

    deinit {
        avsr_math_destroy(handle)
    }

    public func reset() {
        avsr_math_reset(handle)
    }

    public func updateConfig(_ config: AvsrPipelineConfig) {
        var cCfg = config.mathConfig
        avsr_math_update_config(handle, &cCfg)
    }

    /// Builds a depth-slab-gated RGBA buffer via C++ SIMD RGB->RGBA conversion.
    @discardableResult
    public static func buildDetectionRGBA(
        rgb: UnsafePointer<UInt8>,
        width: Int,
        height: Int,
        rgbStride: Int,
        z16: UnsafePointer<UInt16>?,
        z16StrideBytes: Int,
        depthScale: Float,
        slabMinM: Float,
        slabMaxM: Float,
        slabGatingEnabled: Bool,
        holeClosePx: Int,
        outRGBA: UnsafeMutablePointer<UInt8>
    ) -> Float {
        avsr_build_detection_rgba(
            rgb,
            Int32(width),
            Int32(height),
            Int32(rgbStride),
            z16,
            Int32(z16StrideBytes),
            depthScale,
            slabMinM,
            slabMaxM,
            slabGatingEnabled ? 1 : 0,
            Int32(holeClosePx),
            outRGBA
        )
    }

    public func process(
        rgb: UnsafePointer<UInt8>,
        width: Int,
        height: Int,
        rgbStride: Int,
        z16: UnsafePointer<UInt16>?,
        z16StrideBytes: Int,
        depthScale: Float,
        intrinsics: CameraIntrinsics?,
        landmarks: [LandmarkPoint],
        dtSec: Float,
        capturePlaneSampleMask: Bool = false
    ) -> MouthGeometryOutput {
        var result = AvsrMouthResult()
        var roi96 = [UInt8](repeating: 0, count: 96 * 96)
        var roi2d96 = [UInt8](repeating: 0, count: 96 * 96)
        var tensor88 = [Float](repeating: 0, count: 88 * 88)
        var mask: [UInt8]? = capturePlaneSampleMask ? [UInt8](repeating: 0, count: width * height) : nil

        var cIntrinsics = intrinsics?.cValue ?? AvsrIntrinsics()
        let hasIntrinsics = (intrinsics != nil)
        let cLandmarks = landmarks.map { AvsrLandmark2D(x: $0.x, y: $0.y, z: $0.z) }

        let invoke: (UnsafeMutablePointer<UInt8>?) -> Void = { maskPtr in
            cLandmarks.withUnsafeBufferPointer { lmBuf in
                roi96.withUnsafeMutableBufferPointer { r96Buf in
                    roi2d96.withUnsafeMutableBufferPointer { r2dBuf in
                        tensor88.withUnsafeMutableBufferPointer { t88Buf in
                            if hasIntrinsics {
                                withUnsafePointer(to: &cIntrinsics) { intrPtr in
                                    _ = avsr_process_mouth(
                                        self.handle,
                                        rgb,
                                        Int32(width),
                                        Int32(height),
                                        Int32(rgbStride),
                                        z16,
                                        Int32(z16StrideBytes),
                                        depthScale,
                                        intrPtr,
                                        lmBuf.baseAddress,
                                        Int32(lmBuf.count),
                                        dtSec,
                                        &result,
                                        r96Buf.baseAddress,
                                        r2dBuf.baseAddress,
                                        t88Buf.baseAddress,
                                        maskPtr
                                    )
                                }
                            } else {
                                _ = avsr_process_mouth(
                                    self.handle,
                                    rgb,
                                    Int32(width),
                                    Int32(height),
                                    Int32(rgbStride),
                                    z16,
                                    Int32(z16StrideBytes),
                                    depthScale,
                                    nil,
                                    lmBuf.baseAddress,
                                    Int32(lmBuf.count),
                                    dtSec,
                                    &result,
                                    r96Buf.baseAddress,
                                    r2dBuf.baseAddress,
                                    t88Buf.baseAddress,
                                    maskPtr
                                )
                            }
                        }
                    }
                }
            }
        }

        if mask != nil {
            mask?.withUnsafeMutableBufferPointer { buf in
                invoke(buf.baseAddress)
            }
        } else {
            invoke(nil)
        }

        return MouthGeometryOutput(
            result: result,
            roi96x96Gray: roi96,
            roi2d96x96Gray: roi2d96,
            tensor88x88: tensor88,
            planeSampleMask: mask
        )
    }
}
