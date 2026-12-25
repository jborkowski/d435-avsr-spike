@main
struct StreamSessionTests {
    enum Failure: Error { case consumer }

    static func main() throws {
        let client = try USBDriverClient(service: 1)
        var config = USBDriverStreamConfig()
        config.protocol_version = kUSBDriverProtocolVersion
        config.endpoint_address = 0x81
        config.transfer_type = UInt8(kUSBDriverTransferBulk.rawValue)
        config.slot_count = 32
        config.slot_size = 64
        config.max_in_flight = 1

        for shouldThrow in [false, true] {
            var session: USBDriverStreamSession? = try USBDriverStreamSession(client: client, config: config)
            do {
                let received = try client.withNextFrame(timeoutMs: 0) { [weak liveSession = session] frame in
                    precondition(liveSession != nil)
                    session = nil
                    precondition(liveSession == nil)
                    let during = try client.stats(0)
                    precondition(during.active == 1 && during.consumer_index == 0)
                    precondition(frame.copyBytes() == [99])
                    if shouldThrow { throw Failure.consumer }
                }
                precondition(received && !shouldThrow)
            } catch Failure.consumer {
                precondition(shouldThrow)
            }
            let after = try client.stats(0)
            precondition(after.active == 0 && after.consumer_index == 1)
            try client.configureStream(config)
        }
    }
}
