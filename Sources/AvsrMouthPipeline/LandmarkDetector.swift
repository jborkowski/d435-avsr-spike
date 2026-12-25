import Foundation
import MediaPipeTasksCommon
import MediaPipeTasksVision

public struct FaceDetectionOutput: Sendable {
    public let landmarks: [LandmarkPoint]
    public let blendshapes: [BlendshapeScore]

    public init(landmarks: [LandmarkPoint], blendshapes: [BlendshapeScore] = []) {
        self.landmarks = landmarks
        self.blendshapes = blendshapes
    }
}

public protocol FaceLandmarkDetecting {
    func detect(
        rgbaData: [UInt8],
        width: Int,
        height: Int,
        timestampMs: Int
    ) throws -> FaceDetectionOutput
}

/// Derives strictly monotonically increasing integer millisecond timestamps for MediaPipe VIDEO mode
/// from the RealSense sensor clock (color_timestamp_ms), falling back cleanly on clock wraps or jumps.
public struct SensorClockTracker: Sendable {
    private var lastColorTimestampMs: Double?
    private var lastHostMonotonicNs: UInt64?
    private var lastEmittedMs: Int = -1
    private var cumulativeMs: Double = 0.0

    public init() {}

    public mutating func reset() {
        lastColorTimestampMs = nil
        lastHostMonotonicNs = nil
        lastEmittedMs = -1
        cumulativeMs = 0.0
    }

    public mutating func nextTimestampMs(colorTimestampMs: Double, hostMonotonicNs: UInt64) -> Int {
        var deltaMs: Double = 0.0
        if let prevColor = lastColorTimestampMs {
            let colorDelta = colorTimestampMs - prevColor
            if colorDelta > 0.0 && colorDelta < 5000.0 {
                deltaMs = colorDelta
            } else if let prevHost = lastHostMonotonicNs, hostMonotonicNs >= prevHost {
                deltaMs = Double(hostMonotonicNs - prevHost) / 1_000_000.0
            } else {
                deltaMs = 1.0
            }
        } else {
            cumulativeMs = 0.0
            deltaMs = 0.0
        }

        lastColorTimestampMs = colorTimestampMs
        lastHostMonotonicNs = hostMonotonicNs

        cumulativeMs += max(0.0, deltaMs)
        var candidate = Int(cumulativeMs.rounded())
        if candidate <= lastEmittedMs {
            candidate = lastEmittedMs + 1
            cumulativeMs = Double(candidate)
        }
        lastEmittedMs = candidate
        return candidate
    }
}

public final class MediaPipeLandmarkDetector: FaceLandmarkDetecting {
    private let landmarker: FaceLandmarker

    public init(
        modelPath: String,
        minDetectionConfidence: Float = 0.3,
        minPresenceConfidence: Float = 0.3,
        minTrackingConfidence: Float = 0.3
    ) throws {
        guard FileManager.default.fileExists(atPath: modelPath) else {
            throw NSError(
                domain: "AvsrMouthPipeline",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "FaceLandmarker model not found at \(modelPath)"]
            )
        }
        let baseOptions = BaseOptions(modelAssetPath: modelPath, delegate: .cpu)
        let options = FaceLandmarkerOptions(
            baseOptions: baseOptions,
            runningMode: .video,
            numFaces: 1,
            minFaceDetectionConfidence: minDetectionConfidence,
            minFacePresenceConfidence: minPresenceConfidence,
            minTrackingConfidence: minTrackingConfidence,
            outputFaceBlendshapes: true,
            outputFacialTransformationMatrixes: false
        )
        self.landmarker = try FaceLandmarker(options: options)
    }

    public func detect(
        rgbaData: [UInt8],
        width: Int,
        height: Int,
        timestampMs: Int
    ) throws -> FaceDetectionOutput {
        let mpImage = try MPImage(rgbaData: rgbaData, width: width, height: height)
        let result = try landmarker.detect(videoFrame: mpImage, timestampInMilliseconds: timestampMs)

        let landmarks: [LandmarkPoint]
        if let firstFace = result.faceLandmarks.first {
            landmarks = firstFace.map { LandmarkPoint(x: $0.x, y: $0.y, z: $0.z) }
        } else {
            landmarks = []
        }

        let blendshapes: [BlendshapeScore]
        if let firstBS = result.faceBlendshapes.first {
            blendshapes = firstBS.categories.compactMap { cat in
                guard let name = cat.categoryName else { return nil }
                return BlendshapeScore(name: name, score: cat.score)
            }
        } else {
            blendshapes = []
        }

        return FaceDetectionOutput(landmarks: landmarks, blendshapes: blendshapes)
    }
}
