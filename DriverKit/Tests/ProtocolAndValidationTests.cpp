#include "USBDriverValidation.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <thread>

namespace {

thread_local uint64_t iteration;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s (iteration %llu)\n", __FILE__, __LINE__, #expr, \
                 static_cast<unsigned long long>(iteration)); \
    std::abort(); \
} } while (false)

struct Field {
    size_t offset, size, alignment;
};

template<class T>
consteval bool layout(size_t size, size_t alignment, std::initializer_list<Field> fields) {
    size_t end = 0;
    for (auto field : fields) {
        if (field.offset != end || field.offset % field.alignment) return false;
        end += field.size;
    }
    return end == size && sizeof(T) == size && alignof(T) == alignment;
}

#define FIELD(f) Field{offsetof(T, f), sizeof(T::f), alignof(decltype(T::f))}
void checkABI() {
    {
        using T = USBDriverDeviceInfo;
        static_assert(layout<T>(40, 8, {
            FIELD(protocol_version), FIELD(vendor_id), FIELD(product_id), FIELD(bcd_device),
            FIELD(device_class), FIELD(device_subclass), FIELD(device_protocol), FIELD(max_packet_size_0),
            FIELD(num_configurations), FIELD(active_configuration), FIELD(num_interfaces),
            FIELD(num_endpoints), FIELD(session_active), FIELD(link_speed_bps), FIELD(reserved)}));
        T info{};
        info.protocol_version = kUSBDriverProtocolVersion;
        CHECK(usb_driver_validate_protocol_version(info.protocol_version) == kUSBDriverStatusOK);
        for (auto bad : {0u, 3u, kUSBDriverProtocolVersion + 1, UINT32_MAX}) {
            info.protocol_version = bad;
            CHECK(usb_driver_validate_protocol_version(info.protocol_version) == kUSBDriverStatusUnsupportedVersion);
        }
    }
    {
        using T = USBDriverEndpointDescriptorInfo;
        static_assert(layout<T>(16, 2, {
            FIELD(interface_number), FIELD(alternate_setting), FIELD(endpoint_address), FIELD(attributes),
            FIELD(transfer_type), FIELD(padding), FIELD(max_packet_size), FIELD(interval), FIELD(reserved)}));
    }
    {
        using T = USBDriverControlRequest;
        static_assert(layout<T>(32, 8, {
            FIELD(protocol_version), FIELD(bm_request_type), FIELD(b_request), FIELD(w_value),
            FIELD(w_index), FIELD(w_length), FIELD(timeout_ms), FIELD(flags), FIELD(data_length), FIELD(token)}));
    }
    {
        using T = USBDriverStreamConfig;
        static_assert(layout<T>(32, 4, {
            FIELD(protocol_version), FIELD(stream_index), FIELD(interface_number), FIELD(alternate_setting),
            FIELD(endpoint_address), FIELD(transfer_type), FIELD(slot_count), FIELD(slot_size),
            FIELD(max_in_flight), FIELD(flags), FIELD(reserved)}));
    }
    {
        using T = USBDriverStreamStats;
        static_assert(layout<T>(96, 8, {
            FIELD(stream_index), FIELD(active), FIELD(bytes_transferred), FIELD(frames_completed),
            FIELD(frames_dropped), FIELD(short_packets), FIELD(stall_recoveries), FIELD(error_count),
            FIELD(last_error_code), FIELD(padding), FIELD(last_completion_ns), FIELD(producer_index),
            FIELD(consumer_index), FIELD(reserved)}));
    }
    {
        using T = USBDriverCompletionRecord;
        static_assert(layout<T>(48, 8, {
            FIELD(stream_index), FIELD(slot_index), FIELD(byte_length), FIELD(status), FIELD(flags),
            FIELD(padding), FIELD(sequence), FIELD(host_monotonic_ns), FIELD(generation)}));
    }
    {
        using T = USBDriverRingHeader;
        static_assert(layout<T>(128, 8, {
            FIELD(magic), FIELD(version), FIELD(stream_index), FIELD(slot_count), FIELD(slot_size),
            FIELD(data_offset), FIELD(total_bytes), FIELD(producer_index), FIELD(generation), FIELD(borrowed), FIELD(padding),
            FIELD(consumer_index), FIELD(dropped_count), FIELD(active), FIELD(reserved)}));
        static_assert(std::atomic<uint64_t>::is_always_lock_free);
    }
}
#undef FIELD

constexpr uint32_t slots = 8, stride = 512, payload = 449;
constexpr uint64_t frames = 100'000;
constexpr size_t ringBytes = sizeof(USBDriverRingHeader) + slots * stride;

void checkHeader(const USBDriverRingHeader& header) {
    CHECK(usb_driver_ring_validate_header(&header, ringBytes) == kUSBDriverStatusOK);
    CHECK(usb_driver_ring_validate_header(&header, ringBytes - 1) == kUSBDriverStatusInvalidArgument);
    auto bad = header;
    bad.magic ^= 1;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusInvalidArgument);
    bad = header;
    ++bad.version;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusUnsupportedVersion);
    bad = header;
    bad.slot_count = 6;
    bad.total_bytes = bad.data_offset + 6 * stride;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusOutOfRange);
    bad = header;
    bad.data_offset = UINT64_MAX;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusInvalidArgument);
    bad = header;
    --bad.slot_size;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusInvalidArgument);
    bad = header;
    bad.producer_index = slots + 1;
    CHECK(usb_driver_ring_validate_header(&bad, ringBytes) == kUSBDriverStatusOutOfRange);

}

uint32_t lengthFor(uint64_t seq) { return 1 + (seq * 73) % payload; }

uint8_t pattern(uint64_t seq, uint32_t i) {
    return static_cast<uint8_t>((seq * 157 + i * 31) ^ (seq >> (i % 16)));
}

void stressRing() {
    alignas(kUSBDriverRingAlignment) uint8_t bytes[ringBytes]{};
    CHECK(usb_driver_ring_init(bytes, ringBytes, 2, slots, sizeof(USBDriverCompletionRecord) + payload)
          == kUSBDriverStatusOK);
    auto* ring = reinterpret_cast<USBDriverRingHeader*>(bytes);
    CHECK(ring->slot_size == stride && ring->stream_index == 2 && ring->slot_count == slots);
    checkHeader(*ring);
    CHECK(usb_driver_ring_consumer_release(ring) == kUSBDriverStatusQueueEmpty);
    ring->active = 1;
    CHECK(usb_driver_ring_reset(ring) == kUSBDriverStatusAlreadyRunning);

    uint64_t attempts = 0;
    std::atomic<bool> sawFull{false};
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    auto retry = [&] {
        CHECK(Clock::now() < deadline);
        std::this_thread::yield();
    };
    std::thread producer([&] {
        for (uint64_t seq = 1; seq <= frames;) {
            iteration = seq;
            uint32_t index = UINT32_MAX;
            uint8_t* slot = nullptr;
            ++attempts;
            auto status = usb_driver_ring_producer_acquire(ring, bytes, ringBytes, &index, &slot);
            if (status == kUSBDriverStatusQueueFull) {
                CHECK(seq > slots);
                CHECK(usb_driver_ring_producer_record_drop(ring) == kUSBDriverStatusOK);
                sawFull.store(true, std::memory_order_relaxed);
                retry();
                continue;
            }
            CHECK(status == kUSBDriverStatusOK);
            CHECK(index == (seq - 1) % slots);
            CHECK(slot == bytes + sizeof(*ring) + index * stride);
            USBDriverCompletionRecord record{};
            record.sequence = seq;
            record.slot_index = index;
            record.byte_length = lengthFor(seq);
            std::memcpy(slot, &record, sizeof(record));
            for (uint32_t i = 0; i < record.byte_length; ++i) slot[sizeof(record) + i] = pattern(seq, i);
            uint64_t committed = 0;
            CHECK(usb_driver_ring_producer_commit(ring, &committed) == kUSBDriverStatusOK);
            CHECK(committed == seq);
            ++seq;
        }
    });
    std::thread consumer([&] {
        // Hold the first release until backpressure has actually occurred.
        while (!sawFull.load(std::memory_order_relaxed)) retry();
        for (uint64_t seq = 1; seq <= frames;) {
            iteration = seq;
            uint32_t index = UINT32_MAX;
            const uint8_t* slot = nullptr;
            auto status = usb_driver_ring_consumer_peek(ring, bytes, ringBytes, &index, &slot);
            if (status == kUSBDriverStatusQueueEmpty) {
                retry();
                continue;
            }
            CHECK(status == kUSBDriverStatusOK);
            CHECK(index == (seq - 1) % slots);
            CHECK(slot == bytes + sizeof(*ring) + index * stride);
            USBDriverCompletionRecord record{};
            std::memcpy(&record, slot, sizeof(record));
            CHECK(record.sequence == seq && record.slot_index == index);
            CHECK(record.byte_length == lengthFor(seq));
            for (uint32_t i = 0; i < record.byte_length; ++i) CHECK(slot[sizeof(record) + i] == pattern(seq, i));
            CHECK(usb_driver_ring_consumer_release(ring) == kUSBDriverStatusOK);
            ++seq;
        }
    });
    producer.join();
    consumer.join();
    CHECK(ring->producer_index == frames && ring->consumer_index == frames);
    CHECK(ring->dropped_count > 0 && ring->producer_index + ring->dropped_count == attempts);
    std::printf("Ring: %llu frames, %llu full retries, %llu attempts\n",
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(ring->dropped_count),
                static_cast<unsigned long long>(attempts));
    ring->active = 0;
    CHECK(usb_driver_ring_reset(ring) == kUSBDriverStatusOK);
    CHECK(!ring->producer_index && !ring->consumer_index && !ring->dropped_count);

    ring->producer_index = ring->consumer_index = UINT64_MAX;
    uint64_t sequence = UINT64_MAX;
    uint32_t index = 0;
    uint8_t* out = nullptr;
    const uint8_t* in = nullptr;
    CHECK(usb_driver_ring_producer_acquire(ring, bytes, ringBytes, &index, &out) == kUSBDriverStatusOK);
    CHECK(index == slots - 1 && out == bytes + ringBytes - stride);
    *out = 0x45;
    CHECK(usb_driver_ring_producer_commit(ring, &sequence) == kUSBDriverStatusOK);
    CHECK(sequence == 0 && ring->producer_index == 0);
    CHECK(usb_driver_ring_consumer_peek(ring, bytes, ringBytes, &index, &in) == kUSBDriverStatusOK);
    CHECK(in == out && *in == 0x45);
    CHECK(usb_driver_ring_consumer_release(ring) == kUSBDriverStatusOK);
    CHECK(ring->consumer_index == 0);
}

void checkSession() {
    USBDriverSessionState session;
    constexpr uint64_t a = 1, b = 2, c = (1ULL << 32) + a;
    CHECK(session.open(0) == kUSBDriverStatusInvalidArgument);
    CHECK(session.open(a) == kUSBDriverStatusOK);
    auto generation = session.generation();
    std::thread contender([&] {
        CHECK(session.open(b) == kUSBDriverStatusSessionAlreadyOwned);
        CHECK(session.close(b) == kUSBDriverStatusPermissionDenied);
    });
    contender.join();
    CHECK(session.is_owner(a) && session.generation() == generation);
    CHECK(session.force_disconnect(a) == kUSBDriverStatusOK && !session.is_owned());
    CHECK(session.open(c) == kUSBDriverStatusOK && session.generation() == generation + 1);
    CHECK(session.force_disconnect(a) == kUSBDriverStatusPermissionDenied);
    CHECK(session.is_owner(c) && session.generation() == generation + 1);
    CHECK(session.close(c) == kUSBDriverStatusOK && !session.is_owned());
    CHECK(session.close(c) == kUSBDriverStatusSessionNotOpen);
}

using Counts = std::array<uint32_t, 4>;
constexpr uint32_t controlSize = sizeof(USBDriverControlRequest);
constexpr uint32_t descriptorSize = sizeof(USBDriverEndpointDescriptorInfo);
constexpr uint32_t maxPayload = kUSBDriverMaxControlPayload;
constexpr Counts validCalls[] = {
    {1, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, sizeof(USBDriverDeviceInfo)},
    {0, 0, 0, descriptorSize}, {0, controlSize, 0, 0}, {0, sizeof(USBDriverStreamConfig), 0, 0},
    {1, 0, 1, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, sizeof(USBDriverStreamStats)},
    {0, 0, 0, 0}, {0, 0, 0, sizeof(USBDriverControlResult)}, {1, 0, 0, 0},
    {0, 0, 0, sizeof(USBDriverCompletionBatch)}
};
static_assert(std::size(validCalls) == kUSBDriverSelectorCount);

void checkCall(uint64_t selector, Counts counts, USBDriverStatus expected) {
    auto actual = usb_driver_validate_method_call(selector, counts[0], counts[1], counts[2], counts[3]);
    if (actual != expected) {
        std::fprintf(stderr, "selector %llu counts %u,%u,%u,%u: got %d expected %d\n",
                     static_cast<unsigned long long>(selector), counts[0], counts[1], counts[2], counts[3],
                     actual, expected);
        CHECK(actual == expected);
    }
}

void checkMemory(uint64_t type) {
    uint32_t index = UINT32_MAX;
    auto status = usb_driver_validate_memory_type(type, &index);
    if (type >= 0x100 && type < 0x100 + kUSBDriverMaxStreams)
        CHECK(status == kUSBDriverStatusOK && index == type - 0x100);
    else CHECK(status == kUSBDriverStatusOutOfRange);
}

void checkControl(const USBDriverControlRequest& request, uint32_t bytes, USBDriverStatus expected) {
    const bool in = (request.bm_request_type & 0x80) != 0;
    bool direction = !in;
    CHECK(usb_driver_validate_control_request(&request, bytes, &direction) == expected);
    if (expected == kUSBDriverStatusOK) CHECK(direction == in);
}

void checkStream(const USBDriverStreamConfig& config, USBDriverStatus expected) {
    uint64_t bytes = 0;
    CHECK(usb_driver_validate_stream_config(&config, &bytes) == expected);
    if (expected == kUSBDriverStatusOK) {
        const uint64_t units = (uint64_t(config.slot_size) + 63) / 64;
        CHECK(bytes == sizeof(USBDriverRingHeader) + units * 64 * config.slot_count);
    }
}

constexpr USBDriverStreamConfig baseStream{
    kUSBDriverProtocolVersion, 0, 0, 0, 0x81, kUSBDriverTransferBulk, 8, 1024, 1, 0, 0
};

void checkPublication() {
    alignas(USBDriverRingHeader) uint8_t bytes[ringBytes]{};
    auto *ring = reinterpret_cast<USBDriverRingHeader *>(bytes);
    CHECK(usb_driver_ring_init(bytes, sizeof(bytes), 0, slots, stride) == kUSBDriverStatusOK);
    CHECK(usb_driver_ring_restart(ring, 1) == kUSBDriverStatusOK);
    USBDriverCompletionRecord record{};
    uint8_t *slot = nullptr;
    CHECK(usb_driver_ring_producer_acquire(ring, bytes, sizeof(bytes), &record.slot_index, &slot)
          == kUSBDriverStatusOK);
    *slot = 42;
    CHECK(usb_driver_ring_producer_commit(ring, &record.sequence) == kUSBDriverStatusOK);
    CHECK(record.sequence == 1 && ring->producer_index == 1);
    ring->borrowed = 1;
    CHECK(usb_driver_ring_restart(ring, 2) == kUSBDriverStatusAlreadyRunning);
    CHECK(ring->producer_index == 1 && *slot == 42);
    ring->borrowed = 0;
    CHECK(usb_driver_ring_restart(ring, 2) == kUSBDriverStatusOK);
    CHECK(ring->generation == 2 && ring->consumer_index == 0);
    uint64_t sequence = 0;
    for (uint32_t i = 0; i < slots; ++i) {
        CHECK(usb_driver_ring_producer_acquire(ring, bytes, sizeof(bytes), &record.slot_index, &slot)
              == kUSBDriverStatusOK);
        CHECK(usb_driver_ring_producer_commit(ring, &sequence) == kUSBDriverStatusOK);
        CHECK(sequence == i + 1);
    }
    CHECK(usb_driver_ring_producer_commit(ring, &sequence) == kUSBDriverStatusQueueFull);
    CHECK(ring->producer_index == slots);
    CHECK(usb_driver_ring_consumer_release(ring) == kUSBDriverStatusOK);
    CHECK(usb_driver_ring_producer_acquire(ring, bytes, sizeof(bytes), &record.slot_index, &slot)
          == kUSBDriverStatusOK);
    CHECK(record.slot_index == 0 && slot == bytes + sizeof(*ring));
}

void checkTeardown() {
    struct Provider {
        int32_t status;
        unsigned releases = 0;
        unsigned retains = 0;
        int32_t Close(void *, unsigned) { return status; }
        void retain() { ++retains; }
        void release() { ++releases; }
    } device{-17};
    auto *provider = &device;
    USBDriverTeardown teardown;
    teardown.close(provider, &teardown);
    CHECK(teardown.error() == -17 && provider == &device && !device.releases);
    device.status = 0;
    teardown.close(provider, &teardown);
    CHECK(!provider && device.releases == 1);

    USBDriverTeardown aborted;
    CHECK(!aborted.aborted(-12));
    CHECK(aborted.aborted(0));
    provider = &device;
    aborted.close(provider, &aborted);
    CHECK(!provider && device.releases == 2 && aborted.error() == -12);

    struct Action {
        int32_t status;
        std::function<void()> completion{};
        unsigned releases = 0;
        int32_t Cancel(std::function<void()> handler) {
            if (!status) completion = handler;
            return status;
        }
        void release() { ++releases; }
    } stream{0}, control{0};
    USBDriverTeardown terminal;
    Provider driver{0}, closing{-17};
    provider = &closing;
    CHECK(terminal.beginClose());
    CHECK(!terminal.aborted(-12));
    terminal.close(provider, &terminal);
    CHECK(terminal.terminating() && terminal.beginStop(&driver, provider));
    auto *pipeAction = &stream;
    auto *ep0Action = &control;
    unsigned stops = 0;
    auto finishStop = [&] {
        return terminal.finish(&driver, provider, [&] {
            ++stops;
            provider->release();
            return -31;
        });
    };
    auto cancelled = [&] {
        if (terminal.cancelled()) CHECK(finishStop() == -31);
    };
    terminal.cancel(pipeAction, true, cancelled);
    terminal.cancel(ep0Action, true, cancelled);
    CHECK(terminal.abortError == -12 && terminal.closeError == -17);
    CHECK(finishStop() == 0 && !stops);
    CHECK(stream.releases == 1 && control.releases == 1 && !pipeAction && !ep0Action);
    stream.completion();
    CHECK(finishStop() == 0 && !stops && !driver.releases && !closing.releases);
    control.completion();
    CHECK(!terminal.beginClose() && !terminal.beginStop(&driver, provider));
    CHECK(finishStop() == 0 && stops == 1);
    CHECK(closing.retains == 1 && closing.releases == 2 && driver.retains == 1 && driver.releases == 1);

    for (bool active : {false, true}) {
        USBDriverTeardown failed;
        Provider owner{0}, usb{0};
        CHECK(failed.beginClose() && failed.beginStop(&owner, &usb));
        Action rejected{-19}, accepted{0};
        auto *retained = &rejected;
        auto *other = &accepted;
        unsigned queued = 0;
        auto enqueue = [&] { ++queued; };
        failed.cancel(retained, active, enqueue);
        failed.cancel(other, true, enqueue);
        CHECK(failed.error() == -19 && retained == &rejected && !rejected.releases);
        CHECK(accepted.releases == 1 && !other);
        unsigned finishes = 0;
        auto finish = [&] {
            ++finishes;
            retained->release();
            return 0;
        };
        accepted.completion();
        CHECK(queued == (active ? 1u : 2u));
        CHECK(!failed.cancelled());
        CHECK(failed.finish(&owner, &usb, finish) == 0 && !finishes && !rejected.releases);
        CHECK(owner.retains == 1 && usb.retains == 1 && !owner.releases && !usb.releases);
        if (active) {
            failed.quiesce([&] {
                CHECK(failed.completed(active));
                CHECK(!failed.completed(active));
            }, enqueue);
            CHECK(!active && queued == 2);
            bool late = true;
            CHECK(!failed.completed(late));
            CHECK(!failed.finish(&owner, &usb, finish) && !finishes);
        }
        CHECK(failed.cancelled());
        failed.finish(&owner, &usb, finish);
        failed.finish(&owner, &usb, finish);
        CHECK(finishes == 1 && rejected.releases == 1);
        CHECK(owner.releases == 1 && usb.releases == 1);
    }

    USBDriverTeardown stalled;
    Provider owner{0}, usb{-17};
    provider = &usb;
    CHECK(stalled.beginClose());
    CHECK(!stalled.aborted(-12));
    stalled.close(provider, &owner);
    CHECK(stalled.beginStop(&owner, provider));
    Action rejected{-19};
    auto *action = &rejected;
    unsigned queued = 0, finishes = 0, waits = 0;
    auto enqueue = [&] { ++queued; };
    stalled.cancel(action, true, enqueue);
    auto finish = [&] {
        return stalled.finish(&owner, provider, [&] {
            ++finishes;
            action->release();
            provider->release();
            return -31;
        });
    };
    CHECK(stalled.quiescing() && !queued && !stalled.callbacksRetired());
    stalled.quiesce([&] {
        ++waits;
        CHECK(!finish() && !finishes);
        CHECK(!owner.releases && !usb.releases && !rejected.releases);
    }, enqueue);
    CHECK(waits == 1 && queued == 1 && stalled.callbacksRetired());
    CHECK(!finish() && !finishes && !rejected.releases);
    CHECK(stalled.cancelled());
    CHECK(finish() == -31 && !finish() && finishes == 1);
    CHECK(rejected.releases == 1 && usb.retains == 1 && usb.releases == 2);
    CHECK(owner.retains == 1 && owner.releases == 1);
}

void checkDescriptorOutput() {
    static bool outOfMemory;
    struct Data {
        uint32_t length;
        static Data *withCapacity(uint32_t capacity) {
            static Data empty{0};
            return capacity || outOfMemory ? nullptr : &empty;
        }
        static Data *withBytes(const void *bytes, uint32_t length) {
            static Data data;
            data.length = length;
            return bytes && length ? &data : nullptr;
        }
    };
    USBDriverEndpointDescriptorInfo endpoints[4]{};
    for (uint32_t written : {0u, descriptorSize}) {
        Data *output = nullptr;
        CHECK(usb_driver_set_output(output, endpoints, written));
        auto returned = output ? output->length : sizeof(endpoints);
        CHECK(returned == written);
    }
    outOfMemory = true;
    Data *output = nullptr;
    CHECK(!usb_driver_set_output(output, endpoints, 0) && !output);
    outOfMemory = false;
}

void checkControlRetry() {
    struct Control {
        bool ready = true;
        int32_t PeekControlResult(USBDriverControlResult *out) {
            if (!ready) return -1;
            out->token = 17;
            out->transferred = 1;
            out->data[0] = 42;
            return 0;
        }
        void AcknowledgeControlResult() { ready = false; }
    } control;
    CHECK(usb_driver_deliver_control_result(&control, [](const auto &) { return -2; }) == -2);
    USBDriverControlResult result{};
    auto copy = [&](const auto &response) { result = response; return 0; };
    CHECK(!usb_driver_deliver_control_result(&control, copy));
    CHECK(result.token == 17 && result.transferred == 1 && result.data[0] == 42);
    CHECK(usb_driver_deliver_control_result(&control, copy) == -1);
}

void checkExports() {
    struct Memory {
        unsigned references = 0;
        void retain() { ++references; }
        void release() { --references; }
    } original, replacement;
    USBDriverExports<Memory> first{}, second{};
    USBDriverSessionState session;
    auto lookup = [&](auto &cache, uint64_t owner, uint32_t index, Memory *expected) {
        Memory *result = nullptr;
        auto status = cache.lookup(index, &result, [&](Memory **out) {
            if (!session.is_owner(owner)) return -1;
            *out = owner == 1 ? &original : &replacement;
            (*out)->retain();
            return 0;
        });
        CHECK(result == expected && status == (expected ? 0 : -1));
        if (result) result->release();
    };
    CHECK(session.open(1) == kUSBDriverStatusOK);
    lookup(first, 1, 0, &original);
    CHECK(session.close(1) == kUSBDriverStatusOK);
    CHECK(session.open(2) == kUSBDriverStatusOK);
    lookup(second, 2, 0, &replacement);
    lookup(first, 1, 0, &original);
    lookup(first, 1, 1, nullptr);
    first.clear();
    CHECK(original.references == 0 && replacement.references == 1);
    second.clear();
    CHECK(replacement.references == 0);
}

void checkBoundaries() {
    constexpr uint64_t invalid[] = {kUSBDriverSelectorCount, UINT64_MAX, 0x10000000, 1ULL << 32};
    for (auto selector : invalid) checkCall(selector, {}, kUSBDriverStatusOutOfRange);
    for (uint32_t selector = 0; selector < kUSBDriverSelectorCount; ++selector) {
        auto call = validCalls[selector];
        checkCall(selector, call, kUSBDriverStatusOK);
        for (auto& field : call) {
            auto saved = field;
            field = UINT32_MAX;
            checkCall(selector, call, kUSBDriverStatusInvalidArgument);
            field = saved;
        }
    }
    constexpr uint32_t batchBytes = sizeof(USBDriverCompletionBatch);
    for (auto capacity : {0u, batchBytes - 1, batchBytes + 1})
        checkCall(kUSBDriverSelDequeueCompletions, {0, 0, 0, capacity}, kUSBDriverStatusInvalidArgument);
    for (auto capacity : {0u, descriptorSize - 1, kUSBDriverMaxDescriptorDumpBytes + descriptorSize})
        checkCall(kUSBDriverSelGetDescriptors, {0, 0, 0, capacity}, kUSBDriverStatusInvalidArgument);
    checkCall(kUSBDriverSelGetDescriptors, {0, 0, 0, kUSBDriverMaxDescriptorDumpBytes}, kUSBDriverStatusOK);
    for (auto size : {controlSize - 1, controlSize + maxPayload + 1})
        checkCall(kUSBDriverSelControlTransfer, {0, size, 0, 0}, kUSBDriverStatusInvalidArgument);
    checkCall(kUSBDriverSelControlTransfer, {0, controlSize, 0, 1}, kUSBDriverStatusInvalidArgument);
    checkCall(kUSBDriverSelControlTransfer, {0, controlSize + maxPayload, 0, 0}, kUSBDriverStatusOK);
    for (uint64_t type = 0; type <= 0x100 + kUSBDriverMaxStreams; ++type) checkMemory(type);
    checkMemory(UINT64_MAX);

    USBDriverControlRequest r{};
    r.protocol_version = kUSBDriverProtocolVersion;
    checkControl(r, controlSize, kUSBDriverStatusInvalidArgument);
    r.token = UINT64_MAX;
    checkControl(r, controlSize, kUSBDriverStatusOK);
    r.timeout_ms = 30000;
    r.w_length = maxPayload;
    r.data_length = maxPayload;
    checkControl(r, controlSize + maxPayload, kUSBDriverStatusOK);
    checkControl(r, controlSize + maxPayload - 1, kUSBDriverStatusInvalidArgument);
    --r.data_length;
    checkControl(r, controlSize + r.data_length, kUSBDriverStatusInvalidArgument);
    r.bm_request_type = 0x80;
    checkControl(r, controlSize, kUSBDriverStatusInvalidArgument);
    r.data_length = 0;
    checkControl(r, controlSize, kUSBDriverStatusOK);
    checkControl(r, controlSize - 1, kUSBDriverStatusInvalidArgument);
    ++r.w_length;
    checkControl(r, controlSize, kUSBDriverStatusOutOfRange);
    --r.w_length;
    ++r.timeout_ms;
    checkControl(r, controlSize, kUSBDriverStatusOutOfRange);
    --r.timeout_ms;
    ++r.protocol_version;
    checkControl(r, controlSize, kUSBDriverStatusUnsupportedVersion);

    auto cfg = baseStream;
    ++cfg.protocol_version;
    checkStream(cfg, kUSBDriverStatusUnsupportedVersion);
    cfg = baseStream;
    cfg.transfer_type = kUSBDriverTransferControl;
    checkStream(cfg, kUSBDriverStatusInvalidArgument);
    cfg = baseStream;
    for (auto count : {1u, 3u, 512u}) {
        cfg.slot_count = count;
        checkStream(cfg, kUSBDriverStatusOutOfRange);
    }
    cfg = baseStream;
    for (auto depth : {0u, 8u, 9u}) {
        cfg.max_in_flight = depth;
        checkStream(cfg, kUSBDriverStatusOutOfRange);
    }
    cfg = baseStream;
    cfg.slot_count = 2;
    cfg.slot_size = 1;
    checkStream(cfg, kUSBDriverStatusOK);
    cfg.slot_size = kUSBDriverMaxSlotSize;
    checkStream(cfg, kUSBDriverStatusOK);
    cfg.slot_count = 8; // Payload alone fits, the header puts it over budget.
    checkStream(cfg, kUSBDriverStatusOutOfRange);
    cfg.slot_count = 256;
    cfg.slot_size = UINT32_MAX;
    checkStream(cfg, kUSBDriverStatusOutOfRange);
    cfg.slot_size = 0x01000000; // Product wraps to zero in 32 bits.
    checkStream(cfg, kUSBDriverStatusOutOfRange);
    cfg.slot_size = 65;
    cfg.stream_index = kUSBDriverMaxStreams - 1;
    cfg.interface_number = kUSBDriverMaxInterfaces - 1;
    cfg.endpoint_address = 0x8f;
    cfg.max_in_flight = kUSBDriverMaxInFlightTransfers;
    checkStream(cfg, kUSBDriverStatusOK);
    ++cfg.max_in_flight;
    checkStream(cfg, kUSBDriverStatusOutOfRange);
    uint64_t rounded = 0;
    CHECK(usb_driver_align_up_u64(UINT64_MAX - 62, 64, &rounded) == kUSBDriverStatusOverflow);
    CHECK(usb_driver_align_up_u64(UINT64_MAX - 63, 64, &rounded) == kUSBDriverStatusOK);
    CHECK(rounded == UINT64_MAX - 63);
}

uint64_t xorshift64() {
    static uint64_t state = 0xd435a5a55a5a8086ULL;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void fuzzInputs() {
    constexpr unsigned trials = 100'000;
    for (iteration = 1; iteration <= trials; ++iteration) {
        auto selector = xorshift64() % kUSBDriverSelectorCount;
        auto call = validCalls[selector];
        if (selector == kUSBDriverSelGetDescriptors)
            call[3] = descriptorSize * (1 + xorshift64() % (kUSBDriverMaxDescriptorDumpBytes / descriptorSize));
        if (selector == kUSBDriverSelControlTransfer)
            call[1] += xorshift64() % (maxPayload + 1);
        checkCall(selector, call, kUSBDriverStatusOK);
        const auto field = xorshift64() % call.size();
        // Keep the remaining three dimensions valid to isolate each count check.
        const uint32_t delta = 1 + xorshift64() % UINT32_MAX;
        call[field] ^= delta;
        bool valid = false;
        if (selector == kUSBDriverSelGetDescriptors && field == 3)
            valid = call[3] && call[3] <= kUSBDriverMaxDescriptorDumpBytes && call[3] % descriptorSize == 0;
        if (selector == kUSBDriverSelControlTransfer && field == 1)
            valid = call[1] >= controlSize && call[1] <= controlSize + maxPayload;
        checkCall(selector, call, valid ? kUSBDriverStatusOK : kUSBDriverStatusInvalidArgument);
        checkCall(xorshift64() | (1ULL << 32), call, kUSBDriverStatusOutOfRange);
        checkMemory(xorshift64());

        USBDriverControlRequest r{};
        r.protocol_version = kUSBDriverProtocolVersion;
        r.token = iteration + 1;
        r.bm_request_type = xorshift64();
        r.w_length = xorshift64() % (maxPayload + 1);
        r.timeout_ms = xorshift64() % 30001;
        r.data_length = (r.bm_request_type & 0x80) ? 0 : r.w_length;
        uint32_t bytes = controlSize + r.data_length;
        checkControl(r, bytes, kUSBDriverStatusOK);
        switch (xorshift64() % 3) {
            case 0: r.data_length ^= delta; break;
            case 1: bytes ^= delta; break;
            default: --bytes; break;
        }
        checkControl(r, bytes, kUSBDriverStatusInvalidArgument);

        auto cfg = baseStream;
        cfg.slot_count = 2u << (xorshift64() % 8);
        cfg.max_in_flight = 1 + xorshift64() % kUSBDriverMaxInFlightTransfers;
        if (cfg.max_in_flight >= cfg.slot_count) cfg.max_in_flight = cfg.slot_count - 1;
        cfg.slot_size = 1 + xorshift64() % kUSBDriverMaxSlotSize;
        cfg.transfer_type = 1 + xorshift64() % 3;
        cfg.endpoint_address = (xorshift64() & 0x80) | (1 + xorshift64() % 15);
        const auto capacity = (kUSBDriverMaxRingBytes - sizeof(USBDriverRingHeader)) / cfg.slot_count / 64 * 64;
        checkStream(cfg, cfg.slot_size <= capacity ? kUSBDriverStatusOK : kUSBDriverStatusOutOfRange);
        cfg.slot_size = 1;
        switch (xorshift64() % 4) {
            case 0: cfg.stream_index = kUSBDriverMaxStreams; break;
            case 1: cfg.interface_number = kUSBDriverMaxInterfaces; break;
            case 2: cfg.slot_size = 0; break;
            default:
                cfg.endpoint_address |= 0x10;
                checkStream(cfg, kUSBDriverStatusInvalidArgument);
                continue;
        }
        checkStream(cfg, kUSBDriverStatusOutOfRange);
    }
    std::printf("Validated %u deterministic input mutations and their boundaries\n", trials);
}

} // namespace

int main() {
    checkABI();
    stressRing();
    checkSession();
    checkPublication();
    checkTeardown();
    checkDescriptorOutput();
    checkControlRetry();
    checkExports();
    checkBoundaries();
    fuzzInputs();
}
