import AppKit

extension USBDriverError: LocalizedError {}

private let usage = """
Usage: USBDriverHost [--activate | --deactivate | --status | --smoke-test | --monitor |
       --resilience-stream [--kill-during-ep0] [--seconds N] [--interface I] [--endpoint E]]
Endpoint addresses accept decimal or hexadecimal (e.g. 0x81).
"""

private func report(_ message: String) {
    FileHandle.standardOutput.write(Data((message + "\n").utf8))
}

private func describe(_ info: USBDriverDeviceInfo) -> String {
    String(format: "USB %04x:%04x, configuration %u, %u interfaces, %u endpoints",
           info.vendor_id, info.product_id, info.active_configuration, info.num_interfaces, info.num_endpoints)
}

private func describe(_ endpoint: USBDriverEndpointDescriptorInfo) -> String {
    String(format: "Interface %u alt %u endpoint 0x%02x type %u max packet %u",
           endpoint.interface_number, endpoint.alternate_setting, endpoint.endpoint_address,
           endpoint.transfer_type, endpoint.max_packet_size)
}

private func smokeTest() throws {
    let client = try USBDriverClient()
    let info = try client.deviceInfo()
    report(describe(info))
    let endpoints = try client.descriptors()
    for endpoint in endpoints { report(describe(endpoint)) }

    var request = USBDriverControlRequest()
    request.protocol_version = kUSBDriverProtocolVersion
    request.bm_request_type = 0x80  // Standard device IN
    request.b_request = 6         // GET_DESCRIPTOR
    request.w_value = 0x0100      // Device descriptor, index zero
    request.w_length = 18
    request.timeout_ms = 2000
    let response = try client.controlTransfer(request)
    let bytes = response.data
    guard bytes.count == 18, bytes[0] == 18, bytes[1] == 1,
          UInt16(bytes[8]) | UInt16(bytes[9]) << 8 == info.vendor_id,
          UInt16(bytes[10]) | UInt16(bytes[11]) << 8 == info.product_id else {
        throw USBDriverError.invalidResponse("EP0 returned an invalid or mismatched device descriptor.")
    }
    report("GET_DESCRIPTOR returned \(response.transferred) bytes matching the device ID.")
}

private struct StreamOptions {
    var killDuringControl = false
    var seconds: UInt32 = 30
    var interface: UInt8?
    var endpoint: UInt8?

    init(_ arguments: ArraySlice<String>) throws {
        var iterator = arguments.makeIterator()
        var seen = Set<String>()
        while let option = iterator.next() {
            guard seen.insert(option).inserted else { throw USBDriverError.invalidArgument(usage) }
            if option == "--kill-during-ep0" {
                killDuringControl = true
                continue
            }
            guard let text = iterator.next() else {
                throw USBDriverError.invalidArgument(usage)
            }
            let hex = text.lowercased().hasPrefix("0x")
            guard let value = UInt32(text.dropFirst(hex ? 2 : 0), radix: hex ? 16 : 10) else {
                throw USBDriverError.invalidArgument("Invalid value for \(option).")
            }
            switch option {
            case "--seconds" where value > 0:
                seconds = value
            case "--interface" where value < kUSBDriverMaxInterfaces:
                interface = UInt8(value)
            case "--endpoint" where (0x81...0x8f).contains(value):
                endpoint = UInt8(value)
            default:
                throw USBDriverError.invalidArgument(usage)
            }
        }
    }
}

// D435i video streaming interfaces advertise bulk IN with uncompressed
// frames. Use the frame descriptor's default interval for the selected mode.
private struct VideoMode {
    let endpoint: USBDriverEndpointDescriptorInfo
    let format: UInt8
    let frame: UInt8
    let interval: [UInt8]
    let controlLength: Int

    static func select(_ bytes: [UInt8], endpoints: [USBDriverEndpointDescriptorInfo],
                       options: StreamOptions) throws -> VideoMode {
        var offset = 0
        var controlLength = 26
        var subclass: UInt8 = 0
        var interface: UInt8 = 0
        var alternate: UInt8 = 0
        var format: UInt8 = 0
        var endpoint: USBDriverEndpointDescriptorInfo?
        while offset + 2 <= bytes.count {
            let length = Int(bytes[offset])
            guard length >= 2, length <= bytes.count - offset else { break }
            let d = Array(bytes[offset..<(offset + length)])
            offset += length
            if d[1] == 4 {
                guard length >= 9 else { break }
                interface = d[2]
                alternate = d[3]
                subclass = d[5] == 14 ? d[6] : 0
                endpoint = nil
                format = 0
                continue
            }
            guard d[1] == 0x24, length >= 3 else { continue }
            if subclass == 1, d[2] == 1, length >= 12 {
                let version = UInt16(d[3]) | UInt16(d[4]) << 8
                controlLength = version >= 0x150 ? 48 : version >= 0x110 ? 34 : 26
            }
            guard subclass == 2 else { continue }
            switch d[2] {
            case 1 where length >= 13: // VS_INPUT_HEADER
                endpoint = endpoints.first {
                    $0.interface_number == interface && $0.alternate_setting == alternate &&
                    $0.endpoint_address == d[6] && d[6] & 0x80 != 0 &&
                    $0.transfer_type == kUSBDriverTransferBulk.rawValue && $0.max_packet_size > 0 &&
                    (options.interface == nil || options.interface == interface) &&
                    (options.endpoint == nil || options.endpoint == d[6])
                }
            case 4 where length >= 27: // VS_FORMAT_UNCOMPRESSED
                format = d[3]
            case 5 where length >= 26 && format != 0 && d[3] != 0:
                guard let endpoint, d[21...24].contains(where: { $0 != 0 }),
                      length >= (d[25] == 0 ? 38 : 26 + 4 * Int(d[25])) else { continue }
                return VideoMode(endpoint: endpoint, format: format, frame: d[3],
                                 interval: Array(d[21...24]), controlLength: controlLength)
            default: continue
            }
        }
        throw USBDriverError.invalidResponse("No matching UVC bulk video mode in the configuration descriptor.")
    }

    static func negotiate(_ client: USBDriverClient, options: StreamOptions) throws -> (VideoMode, UInt32) {
        func transfer(_ type: UInt8, _ request: UInt8, _ value: UInt16, _ index: UInt16,
                      _ length: Int, _ data: [UInt8] = []) throws -> [UInt8] {
            var r = USBDriverControlRequest()
            r.protocol_version = kUSBDriverProtocolVersion
            r.bm_request_type = type
            r.b_request = request
            r.w_value = value
            r.w_index = index
            r.w_length = UInt16(length)
            r.timeout_ms = 3000
            r.data_length = UInt32(data.count)
            let response = try client.controlTransfer(r, sending: data)
            guard response.transferred == length else {
                throw USBDriverError.invalidResponse("Short UVC control transfer.")
            }
            return response.data
        }
        let header = try transfer(0x80, 6, 0x0200, 0, 9)
        let total = Int(header[2]) | Int(header[3]) << 8
        guard header[0] == 9, header[1] == 2, total >= 9,
              header[5] == (try client.deviceInfo()).active_configuration else {
            throw USBDriverError.invalidResponse("Unexpected USB configuration.")
        }
        let bytes = try transfer(0x80, 6, 0x0200, 0, min(total, Int(kUSBDriverMaxControlPayload)))
        let mode = try select(bytes, endpoints: client.descriptors(), options: options)
        let index = UInt16(mode.endpoint.interface_number)
        let length = mode.controlLength
        var probe = [UInt8](repeating: 0, count: length)
        probe[0] = 1 // fixed frame interval
        probe[2] = mode.format
        probe[3] = mode.frame
        probe.replaceSubrange(4...7, with: mode.interval)
        _ = try transfer(0x21, 1, 0x0100, index, length, probe) // SET_CUR VS_PROBE_CONTROL
        let accepted = try transfer(0xa1, 0x81, 0x0100, index, length)
        let payload = accepted[22...25].reversed().reduce(UInt32(0)) { ($0 << 8) | UInt32($1) }
        guard accepted[2...7] == probe[2...7], payload > 0, payload <= kUSBDriverMaxSlotSize else {
            throw USBDriverError.invalidResponse("Camera rejected the requested UVC mode or payload size.")
        }
        _ = try transfer(0x21, 1, 0x0200, index, length, accepted) // SET_CUR VS_COMMIT_CONTROL
        let packet = UInt32(mode.endpoint.max_packet_size)
        return (mode, ((payload + packet - 1) / packet) * packet)
    }
}

private func killDuringControl(_ client: USBDriverClient) throws {
    var request = USBDriverControlRequest()
    request.protocol_version = kUSBDriverProtocolVersion
    request.bm_request_type = 0x80
    request.b_request = 6
    request.w_value = 0x0200
    request.w_length = UInt16(kUSBDriverMaxControlPayload)
    request.timeout_ms = 30000
    for _ in 0..<32 {
        try client.submitControl(request)
        if try client.readControl() == nil {
            kill(getpid(), SIGKILL)
            break
        }
    }
    throw USBDriverError.invalidResponse("Could not interrupt a pending EP0 request.")
}

private func resilienceStream(_ options: StreamOptions) throws {
    let client = try USBDriverClient()
    let (mode, slotSize) = try VideoMode.negotiate(client, options: options)
    let endpoint = mode.endpoint
    report(describe(endpoint))
    var config = USBDriverStreamConfig()
    config.protocol_version = kUSBDriverProtocolVersion
    config.interface_number = endpoint.interface_number
    config.alternate_setting = endpoint.alternate_setting
    config.endpoint_address = endpoint.endpoint_address
    config.transfer_type = endpoint.transfer_type
    config.slot_count = 32
    config.slot_size = slotSize
    while UInt64(config.slot_count) * UInt64(slotSize) >= kUSBDriverMaxRingBytes {
        config.slot_count /= 2
    }
    config.max_in_flight = min(4, config.slot_count - 1)
    let session = try USBDriverStreamSession(client: client, config: config)
    defer { try? session.stop() }

    let start = DispatchTime.now().uptimeNanoseconds
    let duration = UInt64(options.seconds) * 1_000_000_000
    var elapsed: UInt64 = 0
    var lastReport: UInt64 = 0
    var lastBytes: UInt64 = 0
    var previous: UInt64?
    var gaps: UInt64 = 0
    var frames: UInt64 = 0
    var bytes: UInt64 = 0
    report("Streaming for \(options.seconds) seconds (pid \(getpid())).")
    while elapsed < duration {
        let waitMs = UInt32(min(500, (duration - elapsed + 999_999) / 1_000_000))
        try client.withNextFrame(timeoutMs: waitMs) { frame in
            guard frame.streamIndex == session.streamIndex, frame.status == 0 else {
                throw USBDriverError.invalidResponse("Unexpected completion on stream \(frame.streamIndex), status \(frame.status).")
            }
            if let previous {
                let step = frame.sequence &- previous
                guard step > 0, step <= UInt64.max / 2 else {
                    throw USBDriverError.invalidResponse("Sequence went from \(previous) to \(frame.sequence).")
                }
                gaps += step - 1
            }
            previous = frame.sequence
            bytes += UInt64(frame.bytes.count)
            if frame.byteLength > 0 { frames += 1 }
        }
        elapsed = DispatchTime.now().uptimeNanoseconds - start
        if elapsed - lastReport >= 1_000_000_000 || elapsed >= duration {
            let stats = try client.stats(session.streamIndex)
            let rate = Double(bytes) * 1e9 / Double(elapsed) / 1_048_576
            report(String(format: "%.2f MiB/s", rate) +
                   " frames=\(frames) bytes=\(bytes) drops=\(stats.frames_dropped) gaps=\(gaps) errors=\(stats.error_count)")
            guard stats.active != 0, stats.error_count == 0, gaps == 0 else {
                throw USBDriverError.invalidResponse("Stream failed (last error \(stats.last_error_code)).")
            }
            if options.killDuringControl && lastBytes > 0 && bytes > lastBytes {
                try killDuringControl(client)
            }
            lastBytes = bytes
            lastReport = elapsed
        }
    }
    try session.stop()
    guard frames > 0, bytes > 0 else { throw USBDriverError.invalidResponse("No completions received.") }
}

@MainActor
private final class MenuHost: NSObject, NSApplicationDelegate {
    private var item: NSStatusItem?
    private lazy var controller = SystemExtensionController(report: { [weak self] in self?.show($0) })

    func applicationDidFinishLaunching(_ notification: Notification) {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        item.button?.title = "USB"
        let menu = NSMenu()
        menu.addItem(withTitle: "Activate Extension", action: #selector(activate), keyEquivalent: "").target = self
        menu.addItem(withTitle: "Deactivate Extension", action: #selector(deactivate), keyEquivalent: "").target = self
        menu.addItem(.separator())
        menu.addItem(withTitle: "Device Info", action: #selector(deviceInfo), keyEquivalent: "").target = self
        menu.addItem(withTitle: "Quit", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        item.menu = menu
        self.item = item
    }

    private func show(_ text: String) {
        let alert = NSAlert()
        alert.messageText = "USBDriverHost"
        alert.informativeText = text
        NSApp.activate()
        alert.runModal()
    }

    @objc private func activate() { controller.activate() }
    @objc private func deactivate() { controller.deactivate() }
    @objc private func deviceInfo() {
        do {
            let client = try USBDriverClient()
            let details = try [describe(client.deviceInfo())] + client.descriptors().map(describe)
            show(details.joined(separator: "\n"))
        } catch {
            show(error.localizedDescription)
        }
    }
}

@MainActor
private func run(_ arguments: ArraySlice<String>) throws -> Int32 {
    guard let command = arguments.first else {
        let app = NSApplication.shared
        let host = MenuHost()
        app.setActivationPolicy(.accessory)
        app.delegate = host
        withExtendedLifetime(host) { app.run() }
        return 0
    }
    guard arguments.count == 1 || command == "--resilience-stream" else {
        throw USBDriverError.invalidArgument(usage)
    }
    switch command {
    case "--activate", "--deactivate", "--status":
        var exitCode: Int32?
        let controller = SystemExtensionController(report: report) { success in
            exitCode = success ? 0 : 1
            CFRunLoopStop(CFRunLoopGetMain())
        }
        switch command {
        case "--activate": controller.activate()
        case "--deactivate": controller.deactivate()
        default: controller.status()
        }
        withExtendedLifetime(controller) {
            while exitCode == nil { CFRunLoopRun() }
        }
        return exitCode ?? 1
    case "--monitor":
        let monitor = try USBDriverHotplugMonitor(onArrival: { _ in report("arrived") },
                                                  onRemoval: { _ in report("removed") })
        withExtendedLifetime(monitor) { dispatchMain() }
    case "--smoke-test":
        try smokeTest()
    case "--resilience-stream":
        try resilienceStream(StreamOptions(arguments.dropFirst()))
    default:
        throw USBDriverError.invalidArgument(usage)
    }
    return 0
}

do {
    exit(try MainActor.assumeIsolated { try run(CommandLine.arguments.dropFirst()) })
} catch {
    FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
    exit(1)
}
