import Foundation

public enum PacingDecision: Sendable, Equatable {
    case emit(droppedSlots: Int)
    case skip
}

/// Nearest-slot monotonic frame-rate pacer (e.g. 30 fps source -> 25 fps output).
public struct FrameRatePacer: Sendable {
    public let targetFps: Double
    public let sourceFps: Double
    private let periodNs: UInt64
    private let halfSourcePeriodNs: UInt64
    private var nextTargetNs: UInt64?

    public init(targetFps: Double = 25.0, sourceFps: Double = 30.0) {
        let clampedTarget = max(1.0, targetFps)
        let clampedSource = max(1.0, sourceFps)
        self.targetFps = clampedTarget
        self.sourceFps = clampedSource
        self.periodNs = UInt64((1_000_000_000.0 / clampedTarget).rounded())
        self.halfSourcePeriodNs = UInt64((500_000_000.0 / clampedSource).rounded())
    }

    public mutating func reset() {
        nextTargetNs = nil
    }

    public mutating func step(timestampNs: UInt64) -> PacingDecision {
        guard let target = nextTargetNs else {
            nextTargetNs = timestampNs &+ periodNs
            return .emit(droppedSlots: 0)
        }

        // Handle unexpected non-monotonic timestamp safely.
        if timestampNs &+ halfSourcePeriodNs < target {
            return .skip
        }

        if timestampNs >= target &+ periodNs {
            let behind = timestampNs - target
            let dropped = Int(behind / periodNs)
            nextTargetNs = timestampNs &+ periodNs
            return .emit(droppedSlots: dropped)
        }

        nextTargetNs = target &+ periodNs
        return .emit(droppedSlots: 0)
    }
}
