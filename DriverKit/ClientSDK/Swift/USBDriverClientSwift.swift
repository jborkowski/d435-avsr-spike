public enum USBDriverError: Error, CustomStringConvertible {
    case io(operation: String, code: IOReturn)
    case invalidResponse(String)
    case invalidArgument(String)
    case frameInUse

    public var description: String {
        switch self {
        case let .io(operation, code):
            let message = code == kIOReturnNotFound ? "service not found" : "I/O failure"
            return "\(operation) failed (\(message), 0x\(String(UInt32(bitPattern: code), radix: 16)))"
        case .invalidResponse(let message), .invalidArgument(let message):
            return message
        case .frameInUse:
            return "Finish reading the current frame before changing the stream."
        }
    }

    public var errorDescription: String? { description }
}

private func check(_ result: IOReturn, _ operation: String = #function) throws {
    guard result == kIOReturnSuccess else {
        throw USBDriverError.io(operation: operation, code: result)
    }
}

/// A borrowed slot. The pointer is valid only inside the withNextFrame closure.
public struct USBDriverFrameView: ~Copyable {
    public let streamIndex: UInt32
    public let slotIndex: UInt32
    public let byteLength: UInt32
    public let status: Int32
    public let flags: UInt32
    public let sequence: UInt64
    public let hostMonotonicNs: UInt64
    public let pointer: UnsafePointer<UInt8>

    fileprivate init(_ record: USBDriverCompletionRecord, pointer: UnsafePointer<UInt8>) {
        streamIndex = record.stream_index
        slotIndex = record.slot_index
        byteLength = record.byte_length
        status = record.status
        flags = record.flags
        sequence = record.sequence
        hostMonotonicNs = record.host_monotonic_ns
        self.pointer = pointer
    }

    public var bytes: UnsafeBufferPointer<UInt8> {
        UnsafeBufferPointer(start: pointer, count: Int(byteLength))
    }

    public func copyBytes() -> [UInt8] { Array(bytes) }
}

public final class USBDriverHotplugMonitor {
    public typealias Handler = @Sendable (io_service_t) -> Void

    private final class Handlers {
        let arrival: Handler
        let removal: Handler

        init(_ arrival: @escaping Handler, _ removal: @escaping Handler) {
            self.arrival = arrival
            self.removal = removal
        }
    }

    private let handlers: Handlers
    private var handle: OpaquePointer?

    /// Services are borrowed for the callback, which runs on a private serial queue.
    public init(serviceClassName: String = kUSBDriverServiceClassName,
                onArrival: @escaping Handler, onRemoval: @escaping Handler) throws {
        handlers = Handlers(onArrival, onRemoval)
        let context = Unmanaged.passUnretained(handlers).toOpaque()
        try check(usb_driver_hotplug_start(serviceClassName, { service, arrived, context in
            guard let context else { return }
            let handlers = Unmanaged<Handlers>.fromOpaque(context).takeUnretainedValue()
            (arrived ? handlers.arrival : handlers.removal)(service)
        }, context, &handle), "Monitor USB services")
    }

    public func stop() {
        guard let current = handle else { return }
        handle = nil
        withExtendedLifetime(handlers) { usb_driver_hotplug_stop(current) }
    }

    deinit { stop() }
}

/// Use each client from a single serial context. All streams share one completion queue.
public final class USBDriverClient {
    private let handle: OpaquePointer
    private var borrowedStream: UInt32?
    private var stopAfterRelease = false

    public init(service: io_service_t? = nil) throws {
        var connection: OpaquePointer?
        let result = if let service {
            usb_driver_client_open(service, &connection)
        } else {
            usb_driver_client_open_default(&connection)
        }
        try check(result, "Open USB session")
        guard let connection else { throw USBDriverError.invalidResponse("Missing session handle.") }
        handle = connection
    }

    deinit { usb_driver_client_close(handle) }

    public func deviceInfo() throws -> USBDriverDeviceInfo {
        var info = USBDriverDeviceInfo()
        try check(usb_driver_get_device_info(handle, &info))
        return info
    }

    public func descriptors() throws -> [USBDriverEndpointDescriptorInfo] {
        var endpoints = [USBDriverEndpointDescriptorInfo](repeating: .init(), count: Int(kUSBDriverMaxEndpoints))
        var count: UInt32 = 0
        try check(usb_driver_get_descriptors(handle, &endpoints, kUSBDriverMaxEndpoints, &count))
        return Array(endpoints.prefix(Int(count)))
    }

    public func submitControl(_ request: USBDriverControlRequest, sending payload: [UInt8] = []) throws {
        guard payload.count <= kUSBDriverMaxControlPayload else {
            throw USBDriverError.invalidArgument("Control payload exceeds the protocol limit.")
        }
        var request = request
        try check(usb_driver_submit_control(handle, &request, payload, UInt32(payload.count)))
    }

    public func readControl() throws -> USBDriverControlResult? {
        var response = USBDriverControlResult()
        let status = usb_driver_read_control(handle, &response)
        if status == kIOReturnBusy { return nil }
        try check(status)
        try check(response.status)
        return response
    }

    public func controlTransfer(_ request: USBDriverControlRequest, sending payload: [UInt8] = [])
        throws -> (transferred: UInt32, data: [UInt8]) {
        guard payload.count <= kUSBDriverMaxControlPayload, request.w_length <= kUSBDriverMaxControlPayload else {
            throw USBDriverError.invalidArgument("Control payload exceeds the protocol limit.")
        }
        var request = request
        let capacity = request.bm_request_type & 0x80 == 0 ? 0 : UInt32(request.w_length)
        var response = [UInt8](repeating: 0, count: Int(capacity))
        var transferred: UInt32 = 0
        try check(usb_driver_control_transfer(handle, &request, payload, UInt32(payload.count),
                                              &response, capacity, &transferred))
        return (transferred, Array(response.prefix(Int(transferred))))
    }

    public func configureStream(_ config: USBDriverStreamConfig) throws {
        var config = config
        try check(usb_driver_configure_stream(handle, &config))
    }

    public func startStream(_ index: UInt32) throws {
        try check(usb_driver_start_stream(handle, index))
    }

    public func stopStream(_ index: UInt32) throws {
        guard borrowedStream != index else { throw USBDriverError.frameInUse }
        try check(usb_driver_stop_stream(handle, index))
    }

    public func resetPipe(_ index: UInt32) throws {
        guard borrowedStream != index else { throw USBDriverError.frameInUse }
        try check(usb_driver_reset_pipe(handle, index))
    }

    public func stats(_ index: UInt32) throws -> USBDriverStreamStats {
        var stats = USBDriverStreamStats()
        try check(usb_driver_get_stats(handle, index, &stats))
        return stats
    }

    fileprivate func deferStopIfBorrowed(_ index: UInt32) -> Bool {
        guard borrowedStream == index else { return false }
        stopAfterRelease = true
        return true
    }

    @discardableResult
    public func mapStreamRing(_ index: UInt32) throws -> (base: UnsafeMutablePointer<UInt8>, size: UInt64) {
        var base: UnsafeMutablePointer<UInt8>?
        var size: UInt64 = 0
        try check(usb_driver_map_stream_ring(handle, index, &base, &size))
        guard let base else { throw USBDriverError.invalidResponse("Missing stream ring.") }
        return (base, size)
    }

    public func unmapStreamRing(_ index: UInt32) throws {
        guard borrowedStream != index else { throw USBDriverError.frameInUse }
        try check(usb_driver_unmap_stream_ring(handle, index))
    }

    /// May be called from another thread while waiting for a frame.
    public func cancelWait() { usb_driver_cancel_wait(handle) }

    /// Returns false on timeout. A successful dequeue borrows and releases exactly one slot.
    @discardableResult
    public func withNextFrame(timeoutMs: UInt32,
                              _ consume: (borrowing USBDriverFrameView) throws -> Void) throws -> Bool {
        guard borrowedStream == nil else { throw USBDriverError.frameInUse }
        var record = USBDriverCompletionRecord()
        let result = usb_driver_dequeue_completion(handle, &record, timeoutMs)
        if result == kIOReturnTimeout && record.flags == 0 { return false }
        try check(result, "Dequeue completion")
        // The SDK keeps this record pending until release advances the ring.
        let ring = try mapStreamRing(record.stream_index)
        var pointer: UnsafePointer<UInt8>?
        var capacity: UInt32 = 0
        try check(usb_driver_ring_read_slot(ring.base, ring.size, &record, &pointer, &capacity),
                  "Read ring slot")
        borrowedStream = record.stream_index
        defer {
            borrowedStream = nil
            if stopAfterRelease {
                stopAfterRelease = false
                try? stopStream(record.stream_index)
                try? unmapStreamRing(record.stream_index)
            }
        }
        do {
            guard let pointer, record.byte_length <= capacity else {
                throw USBDriverError.invalidResponse("Completion exceeds the mapped slot.")
            }
            try consume(USBDriverFrameView(record, pointer: pointer))
        } catch {
            usb_driver_ring_release_slot(ring.base, ring.size, &record)
            throw error
        }
        try check(usb_driver_ring_release_slot(ring.base, ring.size, &record), "Release ring slot")
        return true
    }
}

public final class USBDriverStreamSession {
    public let client: USBDriverClient
    public let streamIndex: UInt32
    private var running = false
    private var mapped = false

    public init(client: USBDriverClient, config: USBDriverStreamConfig) throws {
        self.client = client
        streamIndex = config.stream_index
        try client.configureStream(config)
        try client.mapStreamRing(streamIndex)
        mapped = true
        try client.startStream(streamIndex)
        running = true
    }

    public func stop() throws {
        if running {
            try client.stopStream(streamIndex)
            running = false
        }
        if mapped {
            try client.unmapStreamRing(streamIndex)
            mapped = false
        }
    }

    deinit {
        if !running || !client.deferStopIfBorrowed(streamIndex) { try? stop() }
    }
}
