import CRSCapture
import Foundation

public enum CaptureError: Error, LocalizedError {
    case initializationFailed(String)
    case grabFailed(String)

    public var errorDescription: String? {
        switch self {
        case .initializationFailed(let msg): return "RealSense init failed: \(msg)"
        case .grabFailed(let msg): return "RealSense grab failed: \(msg)"
        }
    }
}

public protocol RgbdFrameSource {
    /// Returns a frame view (valid until next call to grabFrame), or nil on timeout.
    func grabFrame(timeoutMs: Int) throws -> RawRgbdFrame?
    @discardableResult
    func setEmitterEnabled(_ enabled: Bool) -> Bool
    func setSlabGatingEnabled(_ enabled: Bool, slabMinM: Float, slabMaxM: Float, holeClosePx: Int)
}

public final class RealSenseFrameSource: RgbdFrameSource {
    private let handle: OpaquePointer

    public init(config: AvsrPipelineConfig = AvsrPipelineConfig()) throws {
        var errBuf = [CChar](repeating: 0, count: 512)
        guard let h = rs_cap_create(
            Int32(config.colorWidth),
            Int32(config.colorHeight),
            Int32(config.depthWidth),
            Int32(config.depthHeight),
            Int32(config.captureFps),
            config.emitterEnabled ? 1 : 0,
            config.slabGatingEnabled ? 1 : 0,
            config.slabMinM,
            config.slabMaxM,
            Int32(config.holeClosePx),
            &errBuf,
            Int32(errBuf.count)
        ) else {
            let msg = errBuf.withUnsafeBufferPointer { ptr in
                ptr.baseAddress.map { String(cString: $0) } ?? "unknown error"
            }
            throw CaptureError.initializationFailed(msg)
        }
        self.handle = h
    }

    deinit {
        rs_cap_destroy(handle)
    }

    public func grabFrame(timeoutMs: Int = 5000) throws -> RawRgbdFrame? {
        var cFrame = RSCapturedFrameView()
        var errBuf = [CChar](repeating: 0, count: 512)
        let rc = rs_cap_grab_frame(handle, &cFrame, Int32(timeoutMs), &errBuf, Int32(errBuf.count))
        if rc == 1 {
            return nil // timeout
        }
        if rc != 0 {
            let msg = errBuf.withUnsafeBufferPointer { ptr in
                ptr.baseAddress.map { String(cString: $0) } ?? "unknown error"
            }
            throw CaptureError.grabFailed(msg)
        }
        guard let rgbPtr = cFrame.rgb_data, let rgbaPtr = cFrame.detection_rgba_data else {
            return nil
        }

        let imu: ImuSample? = cFrame.imu_valid != 0
            ? ImuSample(
                ax: cFrame.ax, ay: cFrame.ay, az: cFrame.az,
                gx: cFrame.gx, gy: cFrame.gy, gz: cFrame.gz,
                count: Int(cFrame.imu_count)
            )
            : nil

        return RawRgbdFrame(
            rgbData: rgbPtr,
            rgbStride: Int(cFrame.rgb_stride),
            z16Data: cFrame.z16_data,
            z16StrideBytes: Int(cFrame.z16_stride_bytes),
            width: Int(cFrame.width),
            height: Int(cFrame.height),
            depthScale: cFrame.depth_scale,
            detectionRgbaData: rgbaPtr,
            detectionRgbaBytes: Int(cFrame.detection_rgba_bytes),
            foregroundRatio: cFrame.foreground_ratio,
            intrinsics: CameraIntrinsics(cValue: cFrame.intrinsics),
            hostMonotonicNs: cFrame.host_monotonic_ns,
            colorTimestampMs: cFrame.color_timestamp_ms,
            colorTimestampDomain: TimestampDomain(rawValue: cFrame.color_timestamp_domain) ?? .unknown,
            depthTimestampMs: cFrame.depth_timestamp_ms,
            depthTimestampDomain: TimestampDomain(rawValue: cFrame.depth_timestamp_domain) ?? .unknown,
            timestampDomainMismatch: cFrame.timestamp_domain_mismatch != 0,
            emitterEnabled: cFrame.emitter_enabled != 0,
            slabGatingEnabled: cFrame.slab_gating_enabled != 0,
            imu: imu
        )
    }

    @discardableResult
    public func setEmitterEnabled(_ enabled: Bool) -> Bool {
        rs_cap_set_emitter(handle, enabled ? 1 : 0) != 0
    }

    public func setSlabGatingEnabled(_ enabled: Bool, slabMinM: Float, slabMaxM: Float, holeClosePx: Int) {
        rs_cap_set_slab_gating(handle, enabled ? 1 : 0, slabMinM, slabMaxM, Int32(holeClosePx))
    }
}
