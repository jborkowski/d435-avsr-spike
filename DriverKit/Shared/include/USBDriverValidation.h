#pragma once

#include "USBDriverProtocol.h"

USBDriverStatus usb_driver_get_method_spec(uint64_t selector, USBDriverMethodSpec* out_spec);
USBDriverStatus usb_driver_validate_method_call(uint64_t selector, uint32_t scalar_in_count,
                                               uint32_t struct_in_size, uint32_t scalar_out_count,
                                               uint32_t struct_out_size);
USBDriverStatus usb_driver_validate_protocol_version(uint32_t version);
USBDriverStatus usb_driver_validate_control_request(const USBDriverControlRequest* req,
                                                   uint32_t total_struct_bytes,
                                                   bool* out_is_device_to_host);
USBDriverStatus usb_driver_validate_stream_config(const USBDriverStreamConfig* cfg,
                                                 uint64_t* out_ring_total_bytes);
USBDriverStatus usb_driver_validate_memory_type(uint64_t mem_type, uint32_t* out_stream_index);
USBDriverStatus usb_driver_align_up_u64(uint64_t value, uint64_t alignment, uint64_t* out_result);

class USBDriverSessionState {
public:
    USBDriverSessionState() = default;
    USBDriverSessionState(const USBDriverSessionState&) = delete;
    USBDriverSessionState& operator=(const USBDriverSessionState&) = delete;

    USBDriverStatus open(uint64_t owner_id);
    USBDriverStatus close(uint64_t owner_id);
    USBDriverStatus force_disconnect(uint64_t owner_id);

    bool is_owned() const { return owner_id() != 0; }
    bool is_owner(uint64_t id) const { return id != 0 && owner_id() == id; }
    uint64_t owner_id() const { return __atomic_load_n(&owner_, __ATOMIC_ACQUIRE); }
    uint64_t generation() const { return __atomic_load_n(&generation_, __ATOMIC_ACQUIRE); }

private:
    uint64_t owner_ = 0;
    uint64_t generation_ = 0;
};

USBDriverStatus usb_driver_ring_slot_stride(uint32_t slot_size, uint64_t* out_stride);
USBDriverStatus usb_driver_ring_init(void* buffer, uint64_t buffer_bytes, uint32_t stream_index,
                                     uint32_t slot_count, uint32_t slot_size);
USBDriverStatus usb_driver_ring_validate_header(const USBDriverRingHeader* hdr, uint64_t buffer_bytes);

// The header starts at base. Pair each successful acquire with one commit
// and each peek with one release. Commit returns the new producer count.
USBDriverStatus usb_driver_ring_producer_acquire(USBDriverRingHeader* hdr, void* base,
                                                uint64_t buffer_bytes, uint32_t* out_slot_index,
                                                uint8_t** out_slot_ptr);
USBDriverStatus usb_driver_ring_producer_commit(USBDriverRingHeader* hdr, uint64_t* out_sequence);
USBDriverStatus usb_driver_ring_producer_record_drop(USBDriverRingHeader* hdr);
USBDriverStatus usb_driver_ring_consumer_peek(const USBDriverRingHeader* hdr, const void* base,
                                             uint64_t buffer_bytes, uint32_t* out_slot_index,
                                             const uint8_t** out_slot_ptr);
USBDriverStatus usb_driver_ring_consumer_release(USBDriverRingHeader* hdr);

// The caller must quiesce both sides before resetting a stopped ring.
USBDriverStatus usb_driver_ring_reset(USBDriverRingHeader* hdr);

USBDriverStatus usb_driver_ring_restart(USBDriverRingHeader* ring, uint64_t generation);

template<class Data>
bool usb_driver_set_output(Data *&output, const void *bytes, uint32_t size) {
    output = size ? Data::withBytes(bytes, size) : Data::withCapacity(0);
    return output != nullptr;
}

template<class Driver, class Write>
int32_t usb_driver_deliver_control_result(Driver *driver, Write write) {
    USBDriverControlResult response{};
    auto status = driver->PeekControlResult(&response);
    if (!status) status = write(response);
    if (!status) driver->AcknowledgeControlResult();
    return status;
}

struct USBDriverTeardown {
    bool terminating() const { return state != State::Running; }

    bool beginClose() {
        if (terminating()) return false;
        state = State::Closing;
        return true;
    }

    template<class Driver, class Provider>
    bool beginStop(Driver *driver, Provider *provider) {
        if (state != State::Closing) return false;
        driver->retain();
        provider->retain();
        state = State::Cancelling;
        return true;
    }

    bool cancelled();
    bool completed(bool &inFlight);
    bool quiescing() const { return state == State::Quiescing; }
    bool callbacksRetired() const { return state == State::Cancelling || state == State::Stopped; }

    template<class Wait, class Handler>
    void quiesce(Wait wait, Handler enqueueBarrier) {
        if (!quiescing()) return;
        if (draining) wait();
        draining = 0;
        // Close the callback gate before fencing work queued during the wait.
        state = State::Cancelling;
        ++pending;
        enqueueBarrier();
    }

    template<class Driver, class Provider, class Stop>
    int32_t finish(Driver *driver, Provider *provider, Stop stop) {
        if (state != State::Cancelling || pending) return 0;
        state = State::Stopped;
        const auto status = stop();
        provider->release();
        driver->release();
        return status;
    }

    int32_t cancelError = 0;
    int32_t abortError = 0;
    int32_t closeError = 0;

    bool aborted(int32_t status) {
        if (status) abortError = status;
        return !status;
    }

    template<class Provider, class Client>
    void close(Provider *&provider, Client *client) {
        if (!provider) return;
        auto status = provider->Close(client, 0);
        if (status) {
            closeError = status;
            return;
        }
        provider->release();
        provider = nullptr;
    }

    template<class Action, class Handler>
    void cancel(Action *&action, bool inFlight, Handler handler) {
        if (!action) return;
        auto status = action->Cancel(handler);
        if (status) cancelError = status;
        if (status && inFlight) {
            state = State::Quiescing;
            ++draining;
            return;
        }
        ++pending;
        if (status) {
            handler();
            return;
        }
        action->release();
        action = nullptr;
    }

    int32_t error() const { return cancelError ? cancelError : closeError ? closeError : abortError; }

private:
    enum class State { Running, Closing, Cancelling, Quiescing, Stopped };
    State state = State::Running;
    uint32_t pending = 0;
    uint32_t draining = 0;
};

// IOKit repeats the descriptor lookup during unmap, potentially after CloseSession.
template<class Descriptor>
struct USBDriverExports {
    Descriptor *entries[kUSBDriverMaxStreams];

    template<class Copy>
    int32_t lookup(uint32_t stream, Descriptor **out, Copy firstExport) {
        auto &entry = entries[stream];
        if (!entry) {
            Descriptor *descriptor = nullptr;
            auto status = firstExport(&descriptor);
            if (status) return status;
            entry = descriptor;
        }
        entry->retain();
        *out = entry;
        return 0;
    }

    void clear() {
        for (auto *&entry : entries) {
            if (entry) entry->release();
            entry = nullptr;
        }
    }
};
