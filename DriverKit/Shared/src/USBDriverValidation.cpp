#include "USBDriverValidation.h"

namespace {

constexpr USBDriverMethodSpec kMethods[] = {
    {1, 0, 0, 0},                                    // OpenSession
    {0, 0, 0, 0},                                    // CloseSession
    {0, 0, 0, sizeof(USBDriverDeviceInfo)},          // GetDeviceInfo
    {0, 0, 0, kUSBDriverVarSize},                    // GetDescriptors
    {0, kUSBDriverVarSize, 0, 0},                    // ControlTransfer
    {0, sizeof(USBDriverStreamConfig), 0, 0},        // ConfigureStream
    {1, 0, 1, 0},                                    // StartStream
    {1, 0, 0, 0},                                    // StopStream
    {1, 0, 0, 0},                                    // ResetPipe
    {1, 0, 0, sizeof(USBDriverStreamStats)},         // GetStats
    {0, 0, 0, 0},                                    // RegisterCompletionAction
    {0, 0, 0, sizeof(USBDriverControlResult)},       // ReadControlResult
    {1, 0, 0, 0},                                    // CancelControlTransfer
    {0, 0, 0, sizeof(USBDriverCompletionBatch)},     // DequeueCompletions
};
static_assert(sizeof(kMethods) / sizeof(kMethods[0]) == kUSBDriverSelectorCount);
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr));

bool is_power_of_two(uint64_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

} // namespace

USBDriverStatus usb_driver_get_method_spec(uint64_t selector, USBDriverMethodSpec* out_spec) {
    if (!out_spec) return kUSBDriverStatusInvalidArgument;
    if (selector >= kUSBDriverSelectorCount) return kUSBDriverStatusOutOfRange;
    *out_spec = kMethods[selector];
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_validate_method_call(uint64_t selector, uint32_t scalar_in_count,
                                               uint32_t struct_in_size, uint32_t scalar_out_count,
                                               uint32_t struct_out_size) {
    USBDriverMethodSpec spec;
    const auto status = usb_driver_get_method_spec(selector, &spec);
    if (status != kUSBDriverStatusOK) return status;
    if (scalar_in_count != spec.scalar_in_count || scalar_out_count != spec.scalar_out_count ||
        (spec.struct_in_size != kUSBDriverVarSize && struct_in_size != spec.struct_in_size) ||
        (spec.struct_out_size != kUSBDriverVarSize && struct_out_size != spec.struct_out_size)) {
        return kUSBDriverStatusInvalidArgument;
    }

    if (selector == kUSBDriverSelGetDescriptors) {
        if (struct_out_size == 0 || struct_out_size > kUSBDriverMaxDescriptorDumpBytes ||
            struct_out_size % sizeof(USBDriverEndpointDescriptorInfo) != 0) {
            return kUSBDriverStatusInvalidArgument;
        }
    } else if (selector == kUSBDriverSelControlTransfer) {
        if (struct_in_size < sizeof(USBDriverControlRequest) ||
            struct_in_size - sizeof(USBDriverControlRequest) > kUSBDriverMaxControlPayload) {
            return kUSBDriverStatusInvalidArgument;
        }
    }
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_validate_protocol_version(uint32_t version) {
    return version == kUSBDriverProtocolVersion ? kUSBDriverStatusOK
                                               : kUSBDriverStatusUnsupportedVersion;
}

USBDriverStatus usb_driver_validate_control_request(const USBDriverControlRequest* req,
                                                   uint32_t total_struct_bytes,
                                                   bool* out_is_device_to_host) {
    if (!req || !req->token || !out_is_device_to_host || total_struct_bytes < sizeof(*req)) {
        return kUSBDriverStatusInvalidArgument;
    }
    const auto status = usb_driver_validate_protocol_version(req->protocol_version);
    if (status != kUSBDriverStatusOK) return status;
    if (req->w_length > kUSBDriverMaxControlPayload || req->timeout_ms > 30000u) {
        return kUSBDriverStatusOutOfRange;
    }

    const bool is_in = (req->bm_request_type & 0x80u) != 0;
    const uint32_t payload = is_in ? 0u : req->w_length;
    if (req->data_length != payload || total_struct_bytes - sizeof(*req) != payload) {
        return kUSBDriverStatusInvalidArgument;
    }
    *out_is_device_to_host = is_in;
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_validate_memory_type(uint64_t mem_type, uint32_t* out_stream_index) {
    if (!out_stream_index) return kUSBDriverStatusInvalidArgument;
    if (mem_type < kUSBDriverMemStreamRingBase ||
        mem_type - kUSBDriverMemStreamRingBase >= kUSBDriverMaxStreams)
        return kUSBDriverStatusOutOfRange;
    *out_stream_index = static_cast<uint32_t>(mem_type - kUSBDriverMemStreamRingBase);
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_align_up_u64(uint64_t value, uint64_t alignment, uint64_t* out_result) {
    if (!out_result || !is_power_of_two(alignment)) return kUSBDriverStatusInvalidArgument;
    const uint64_t mask = alignment - 1;
    uint64_t rounded;
    if (__builtin_add_overflow(value, mask, &rounded)) return kUSBDriverStatusOverflow;
    *out_result = rounded & ~mask;
    return kUSBDriverStatusOK;
}

USBDriverStatus USBDriverSessionState::open(uint64_t id) {
    if (!id) return kUSBDriverStatusInvalidArgument;
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&owner_, &expected, id, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED)) {
        return kUSBDriverStatusSessionAlreadyOwned;
    }
    __atomic_fetch_add(&generation_, 1, __ATOMIC_RELEASE);
    return kUSBDriverStatusOK;
}

USBDriverStatus USBDriverSessionState::close(uint64_t id) {
    if (!id) return kUSBDriverStatusInvalidArgument;
    uint64_t expected = id;
    if (!__atomic_compare_exchange_n(&owner_, &expected, 0, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED)) {
        return expected ? kUSBDriverStatusPermissionDenied : kUSBDriverStatusSessionNotOpen;
    }
    return kUSBDriverStatusOK;
}

USBDriverStatus USBDriverSessionState::force_disconnect(uint64_t id) {
    return close(id);
}

bool USBDriverTeardown::cancelled() {
    return pending && --pending == 0 && state == State::Cancelling;
}

bool USBDriverTeardown::completed(bool &inFlight) {
    if (!inFlight) return false;
    inFlight = false;
    return quiescing() && draining && --draining == 0;
}

USBDriverStatus usb_driver_ring_slot_stride(uint32_t slot_size, uint64_t* out_stride) {
    if (!out_stride) return kUSBDriverStatusInvalidArgument;
    if (!slot_size || slot_size > kUSBDriverMaxSlotSize) return kUSBDriverStatusOutOfRange;
    return usb_driver_align_up_u64(slot_size, kUSBDriverRingAlignment, out_stride);
}

namespace {

struct RingLayout {
    uint64_t offset;
    uint64_t stride;
    uint64_t total;
};

USBDriverStatus ring_layout(uint32_t stream, uint32_t count, uint32_t size, RingLayout& layout) {
    if (stream >= kUSBDriverMaxStreams || count < kUSBDriverMinRingSlots ||
        count > kUSBDriverMaxRingSlots || !is_power_of_two(count)) {
        return kUSBDriverStatusOutOfRange;
    }
    auto status = usb_driver_ring_slot_stride(size, &layout.stride);
    if (status != kUSBDriverStatusOK) return status;
    status = usb_driver_align_up_u64(sizeof(USBDriverRingHeader), kUSBDriverRingAlignment,
                                     &layout.offset);
    if (status != kUSBDriverStatusOK) return status;

    uint64_t bytes;
    if (layout.stride > UINT32_MAX || __builtin_mul_overflow(count, layout.stride, &bytes) ||
        __builtin_add_overflow(layout.offset, bytes, &layout.total)) {
        return kUSBDriverStatusOverflow;
    }
    if (layout.total > kUSBDriverMaxRingBytes) return kUSBDriverStatusOutOfRange;
    return kUSBDriverStatusOK;
}

} // namespace

USBDriverStatus usb_driver_validate_stream_config(const USBDriverStreamConfig* cfg,
                                                 uint64_t* out_ring_total_bytes) {
    if (!cfg || !out_ring_total_bytes) return kUSBDriverStatusInvalidArgument;
    auto status = usb_driver_validate_protocol_version(cfg->protocol_version);
    if (status != kUSBDriverStatusOK) return status;
    if (cfg->interface_number >= kUSBDriverMaxInterfaces || !cfg->max_in_flight ||
        cfg->max_in_flight > kUSBDriverMaxInFlightTransfers ||
        cfg->max_in_flight >= cfg->slot_count) {
        return kUSBDriverStatusOutOfRange;
    }
    if (cfg->transfer_type != kUSBDriverTransferIsochronous &&
        cfg->transfer_type != kUSBDriverTransferBulk &&
        cfg->transfer_type != kUSBDriverTransferInterrupt) {
        return kUSBDriverStatusInvalidArgument;
    }
    // Bit 7 selects IN or OUT. Only endpoint numbers 1 through 15 can stream.
    if ((cfg->endpoint_address & 0x70u) || !(cfg->endpoint_address & 0x0fu)) {
        return kUSBDriverStatusInvalidArgument;
    }
    RingLayout layout;
    status = ring_layout(cfg->stream_index, cfg->slot_count, cfg->slot_size, layout);
    if (status != kUSBDriverStatusOK) return status;
    *out_ring_total_bytes = layout.total;
    return kUSBDriverStatusOK;
}

namespace {

bool valid_header_address(const void* ptr) {
    return ptr && reinterpret_cast<uintptr_t>(ptr) % alignof(USBDriverRingHeader) == 0;
}

struct RingSnapshot {
    RingLayout layout;
    uint32_t count;
    uint64_t producer;
    uint64_t consumer;
};

USBDriverStatus read_ring(const USBDriverRingHeader* hdr, uint64_t buffer_bytes, RingSnapshot& ring) {
    if (!valid_header_address(hdr) || buffer_bytes < sizeof(*hdr)) {
        return kUSBDriverStatusInvalidArgument;
    }
    if (__atomic_load_n(&hdr->magic, __ATOMIC_RELAXED) != kUSBDriverRingMagic) {
        return kUSBDriverStatusInvalidArgument;
    }
    auto status = usb_driver_validate_protocol_version(__atomic_load_n(&hdr->version, __ATOMIC_RELAXED));
    if (status != kUSBDriverStatusOK) return status;

    // Derive addresses only from this checked snapshot of the writable mapping.
    const uint32_t stream = __atomic_load_n(&hdr->stream_index, __ATOMIC_RELAXED);
    const uint32_t stride = __atomic_load_n(&hdr->slot_size, __ATOMIC_RELAXED);
    ring.count = __atomic_load_n(&hdr->slot_count, __ATOMIC_RELAXED);
    // A configured maximum payload can end partway through the final alignment unit.
    const uint32_t payload = stride > kUSBDriverMaxSlotSize ? kUSBDriverMaxSlotSize : stride;
    status = ring_layout(stream, ring.count, payload, ring.layout);
    if (status != kUSBDriverStatusOK) return status;
    if (stride != ring.layout.stride || ring.layout.total > buffer_bytes ||
        __atomic_load_n(&hdr->data_offset, __ATOMIC_RELAXED) != ring.layout.offset ||
        __atomic_load_n(&hdr->total_bytes, __ATOMIC_RELAXED) != ring.layout.total ||
        __atomic_load_n(&hdr->active, __ATOMIC_RELAXED) > 1) {
        return kUSBDriverStatusInvalidArgument;
    }

    ring.consumer = __atomic_load_n(&hdr->consumer_index, __ATOMIC_ACQUIRE);
    ring.producer = __atomic_load_n(&hdr->producer_index, __ATOMIC_ACQUIRE);
    if (ring.producer - ring.consumer > ring.count) return kUSBDriverStatusOutOfRange;
    return kUSBDriverStatusOK;
}

enum class Side { Producer, Consumer };

USBDriverStatus next_slot(const USBDriverRingHeader* hdr, uint64_t buffer_bytes, Side side,
                          RingSnapshot& ring) {
    const auto status = read_ring(hdr, buffer_bytes, ring);
    if (status != kUSBDriverStatusOK) return status;
    if (side == Side::Producer && ring.producer - ring.consumer == ring.count) {
        return kUSBDriverStatusQueueFull;
    }
    if (side == Side::Consumer && ring.producer == ring.consumer) {
        return kUSBDriverStatusQueueEmpty;
    }
    return kUSBDriverStatusOK;
}

template <typename Byte>
USBDriverStatus slot_address(const USBDriverRingHeader* hdr, Byte* base, uint64_t buffer_bytes,
                             Side side, uint32_t* out_slot_index, Byte** out_slot_ptr) {
    if (!out_slot_index || !out_slot_ptr || static_cast<const void*>(base) != hdr) {
        return kUSBDriverStatusInvalidArgument;
    }
    RingSnapshot ring;
    const auto status = next_slot(hdr, buffer_bytes, side, ring);
    if (status != kUSBDriverStatusOK) return status;

    const uint64_t cursor = side == Side::Producer ? ring.producer : ring.consumer;
    const uint32_t index = static_cast<uint32_t>(cursor & (ring.count - 1));
    // index < count, whose full product and end offset were checked in ring_layout.
    *out_slot_index = index;
    *out_slot_ptr = base + ring.layout.offset + index * ring.layout.stride;
    return kUSBDriverStatusOK;
}

} // namespace

USBDriverStatus usb_driver_ring_init(void* buffer, uint64_t buffer_bytes, uint32_t stream_index,
                                     uint32_t slot_count, uint32_t slot_size) {
    if (!valid_header_address(buffer)) return kUSBDriverStatusInvalidArgument;
    RingLayout layout;
    const auto status = ring_layout(stream_index, slot_count, slot_size, layout);
    if (status != kUSBDriverStatusOK) return status;
    if (layout.total > buffer_bytes) return kUSBDriverStatusOutOfRange;

    auto* hdr = static_cast<USBDriverRingHeader*>(buffer);
    *hdr = {};
    hdr->magic = kUSBDriverRingMagic;
    hdr->version = kUSBDriverProtocolVersion;
    hdr->stream_index = stream_index;
    hdr->slot_count = slot_count;
    hdr->slot_size = static_cast<uint32_t>(layout.stride);
    hdr->data_offset = layout.offset;
    hdr->total_bytes = layout.total;
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_ring_validate_header(const USBDriverRingHeader* hdr, uint64_t buffer_bytes) {
    RingSnapshot ring;
    return read_ring(hdr, buffer_bytes, ring);
}

USBDriverStatus usb_driver_ring_producer_acquire(USBDriverRingHeader* hdr, void* base,
                                                uint64_t buffer_bytes, uint32_t* out_slot_index,
                                                uint8_t** out_slot_ptr) {
    return slot_address(hdr, static_cast<uint8_t*>(base), buffer_bytes, Side::Producer,
                        out_slot_index, out_slot_ptr);
}

USBDriverStatus usb_driver_ring_producer_commit(USBDriverRingHeader* hdr, uint64_t* out_sequence) {
    if (!out_sequence) return kUSBDriverStatusInvalidArgument;
    RingSnapshot ring;
    const auto status = next_slot(hdr, kUSBDriverMaxRingBytes, Side::Producer, ring);
    if (status != kUSBDriverStatusOK) return status;
    const uint64_t sequence = ring.producer + 1;
    __atomic_store_n(&hdr->producer_index, sequence, __ATOMIC_RELEASE);
    *out_sequence = sequence;
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_ring_producer_record_drop(USBDriverRingHeader* hdr) {
    if (!valid_header_address(hdr)) return kUSBDriverStatusInvalidArgument;
    __atomic_fetch_add(&hdr->dropped_count, 1, __ATOMIC_RELAXED);
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_ring_consumer_peek(const USBDriverRingHeader* hdr, const void* base,
                                             uint64_t buffer_bytes, uint32_t* out_slot_index,
                                             const uint8_t** out_slot_ptr) {
    return slot_address(hdr, static_cast<const uint8_t*>(base), buffer_bytes, Side::Consumer,
                        out_slot_index, out_slot_ptr);
}

USBDriverStatus usb_driver_ring_consumer_release(USBDriverRingHeader* hdr) {
    RingSnapshot ring;
    const auto status = next_slot(hdr, kUSBDriverMaxRingBytes, Side::Consumer, ring);
    if (status != kUSBDriverStatusOK) return status;
    __atomic_store_n(&hdr->consumer_index, ring.consumer + 1, __ATOMIC_RELEASE);
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_ring_reset(USBDriverRingHeader* hdr) {
    if (!valid_header_address(hdr)) return kUSBDriverStatusInvalidArgument;
    if (__atomic_load_n(&hdr->active, __ATOMIC_ACQUIRE)) return kUSBDriverStatusAlreadyRunning;
    __atomic_store_n(&hdr->producer_index, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->consumer_index, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->dropped_count, 0, __ATOMIC_RELAXED);
    return kUSBDriverStatusOK;
}

USBDriverStatus usb_driver_ring_restart(USBDriverRingHeader* ring, uint64_t generation) {
    uint32_t idle = 0;
    if (!__atomic_compare_exchange_n(&ring->borrowed, &idle, 2, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return kUSBDriverStatusAlreadyRunning;
    auto status = usb_driver_ring_reset(ring);
    if (status == kUSBDriverStatusOK)
        __atomic_store_n(&ring->generation, generation, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->borrowed, 0, __ATOMIC_RELEASE);
    return status;
}
