import Foundation

/// Thread-safe fixed-capacity ring buffer for real-time frame consumers.
public final class RingBuffer<Element: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var storage: [Element?]
    private var writeIndex = 0
    private var storedCount = 0

    public let capacity: Int

    public init(capacity: Int) {
        precondition(capacity > 0, "RingBuffer capacity must be positive")
        self.capacity = capacity
        self.storage = Array(repeating: nil, count: capacity)
    }

    public func append(_ element: Element) {
        lock.lock()
        storage[writeIndex] = element
        writeIndex = (writeIndex + 1) % capacity
        if storedCount < capacity {
            storedCount += 1
        }
        lock.unlock()
    }

    public var count: Int {
        lock.lock()
        defer { lock.unlock() }
        return storedCount
    }

    public func snapshot() -> [Element] {
        lock.lock()
        defer { lock.unlock() }
        guard storedCount > 0 else { return [] }
        var out: [Element] = []
        out.reserveCapacity(storedCount)
        let start = (writeIndex - storedCount + capacity) % capacity
        for i in 0..<storedCount {
            if let item = storage[(start + i) % capacity] {
                out.append(item)
            }
        }
        return out
    }

    public func clear() {
        lock.lock()
        storage = Array(repeating: nil, count: capacity)
        writeIndex = 0
        storedCount = 0
        lock.unlock()
    }
}

extension RingBuffer where Element == MouthRoiFrame {
    /// Returns all buffered frames whose hostMonotonicNs falls within [startNs, endNs].
    public func frames(fromMonotonicNs startNs: UInt64, toMonotonicNs endNs: UInt64) -> [MouthRoiFrame] {
        guard endNs >= startNs else { return [] }
        return snapshot().filter { $0.hostMonotonicNs >= startNs && $0.hostMonotonicNs <= endNs }
    }
}
