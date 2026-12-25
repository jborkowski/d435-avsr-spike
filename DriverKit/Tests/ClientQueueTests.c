#include <assert.h>
#include <pthread.h>
#include <unistd.h>
#include "../ClientSDK/C/src/USBDriverClient.c"

enum { slots = 32, queueCapacity = kUSBDriverMaxCompletionBatch + 5 };
static struct {
    USBDriverRingHeader ring;
    uint8_t payload[slots][64];
} storage = {.ring = {.magic = kUSBDriverRingMagic, .version = kUSBDriverProtocolVersion,
                      .slot_size = 64, .slot_count = slots, .data_offset = sizeof(USBDriverRingHeader),
                      .total_bytes = sizeof(storage)}};
static USBDriverCompletionRecord queue[queueCapacity];
static unsigned head, tail, calls;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t polled = PTHREAD_COND_INITIALIZER;
static mach_port_t wakePort;
static bool failMap, closed, mapped;
static IOReturn outputError;
static bool repeatOutputError;
static uint64_t outstanding, cancelled;
static const io_connect_t clientPort = 42;

static void enqueue(USBDriverCompletionRecord record) {
    pthread_mutex_lock(&lock);
    assert(tail - head < queueCapacity);
    queue[tail++ % queueCapacity] = record;
    pthread_mutex_unlock(&lock);
}

static void publish(uint8_t value) {
    USBDriverRingHeader *ring = &storage.ring;
    assert(ring->active && ring->producer_index - ring->consumer_index < slots);
    unsigned slot = ring->producer_index % slots;
    storage.payload[slot][0] = value;
    enqueue((USBDriverCompletionRecord){.generation = ring->generation,
        .sequence = ++ring->producer_index, .slot_index = slot, .byte_length = 1});
}

kern_return_t IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *out) {
    assert(service && task == mach_task_self() && !type);
    *out = clientPort;
    return KERN_SUCCESS;
}

kern_return_t IOConnectCallAsyncScalarMethod(mach_port_t connection, uint32_t selector,
    mach_port_t port, uint64_t *reference, uint32_t refs, const uint64_t *input, uint32_t count,
    uint64_t *output, uint32_t *outputCount) {
    assert(connection == clientPort && selector == kUSBDriverSelRegisterCompletionAction);
    assert(!wakePort && port && reference && refs == kOSAsyncRef64Count);
    assert(!input && !count && !output && !outputCount);
    wakePort = port;
    return KERN_SUCCESS;
}

kern_return_t IOConnectMapMemory64(io_connect_t connection, uint32_t type, task_port_t task,
                                   mach_vm_address_t *address, mach_vm_size_t *size, IOOptionBits options) {
    assert(connection == clientPort && type == kUSBDriverMemStreamRingBase);
    assert(task == mach_task_self() && options == kIOMapAnywhere);
    if (failMap) {
        failMap = false;
        return kIOReturnNoMemory;
    }
    assert(!mapped);
    mapped = true;
    *address = (uintptr_t)&storage;
    *size = sizeof(storage);
    return KERN_SUCCESS;
}

kern_return_t IOConnectUnmapMemory64(io_connect_t connection, uint32_t type, task_port_t task,
                                     mach_vm_address_t address) {
    assert(connection == clientPort && task == mach_task_self());
    assert(type == kUSBDriverMemStreamRingBase && address == (uintptr_t)&storage);
    assert(!storage.ring.borrowed);
    assert(mapped);
    mapped = false;
    return KERN_SUCCESS;
}

kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
    uint32_t count, const void *data, size_t bytes, uint64_t *output, uint32_t *outputCount,
    void *response, size_t *length) {
    assert(connection == clientPort);
    if (selector == kUSBDriverSelOpenSession) {
        assert(count == 1 && *input == 4);
        return KERN_SUCCESS;
    }
    if (selector == kUSBDriverSelCloseSession) {
        assert(!storage.ring.borrowed);
        closed = true;
        return KERN_SUCCESS;
    }
    assert(count == 1 && !*input && !data && !bytes && !output && !outputCount);
    if (selector == kUSBDriverSelGetStats) {
        assert(*length == sizeof(USBDriverStreamStats));
        *(USBDriverStreamStats *)response = (USBDriverStreamStats){.active = storage.ring.active,
            .consumer_index = storage.ring.consumer_index};
        return KERN_SUCCESS;
    }
    assert(selector == kUSBDriverSelStopStream && !response && !length);
    if (storage.ring.borrowed) return kIOReturnBusy;
    assert(mapped && storage.ring.active);
    storage.ring.active = 0;
    return KERN_SUCCESS;
}

kern_return_t IOServiceClose(io_connect_t connection) {
    assert(connection == clientPort && closed && !mapped);
    return KERN_SUCCESS;
}

kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
                                       uint32_t count, uint64_t *output, uint32_t *outputCount) {
    assert(connection == clientPort && count == 1);
    if (selector == kUSBDriverSelStartStream) {
        assert(wakePort && !*input && *outputCount == 1);
        storage.ring.active = 1;
        storage.ring.consumer_index = storage.ring.producer_index = 0;
        *output = ++storage.ring.generation;
        if (mapped) publish(99);
        return KERN_SUCCESS;
    }
    assert(selector == kUSBDriverSelCancelControlTransfer);
    assert(*input && *input == outstanding && !output && !outputCount);
    cancelled = outstanding;
    outstanding = 0;
    return KERN_SUCCESS;
}

kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *input,
                                       size_t bytes, void *output, size_t *length) {
    assert(connection == clientPort);
    if (selector == kUSBDriverSelGetDescriptors) {
        assert(!input && !bytes && output && *length == 4 * sizeof(USBDriverEndpointDescriptorInfo));
        *length = 0;
        return KERN_SUCCESS;
    }
    if (selector == kUSBDriverSelConfigureStream) {
        assert(!mapped && !storage.ring.active && bytes == sizeof(USBDriverStreamConfig));
        return KERN_SUCCESS;
    }
    if (selector == kUSBDriverSelDequeueCompletions) {
        assert(!input && !bytes && output && *length == sizeof(USBDriverCompletionBatch));
        USBDriverCompletionBatch batch = {0};
        pthread_mutex_lock(&lock);
        ++calls;
        pthread_cond_signal(&polled);
        while (head != tail && batch.count < kUSBDriverMaxCompletionBatch)
            batch.records[batch.count++] = queue[head++ % queueCapacity];
        pthread_mutex_unlock(&lock);
        memcpy(output, &batch, sizeof(batch));
        return KERN_SUCCESS;
    }
    if (selector == kUSBDriverSelControlTransfer) {
        if (outstanding) return kIOReturnBusy;
        USBDriverControlRequest request;
        assert(bytes == sizeof(request));
        memcpy(&request, input, bytes);
        outstanding = request.token;
        return KERN_SUCCESS;
    }
    assert(selector == kUSBDriverSelReadControlResult && *length == sizeof(USBDriverControlResult));
    if (!outstanding) return kIOReturnNotReady;
    if (!cancelled) return kIOReturnBusy;
    if (outputError) {
        IOReturn error = outputError;
        if (!repeatOutputError) outputError = 0;
        return error;
    }
    USBDriverControlResult *result = output;
    *result = (USBDriverControlResult){.token = outstanding, .transferred = 1, .data = {42}};
    outstanding = 0;
    return KERN_SUCCESS;
}

#ifndef SWIFT_SESSION_TEST
static USBDriverClientHandle *handle;

static void check_control(void) {
    USBDriverControlRequest request = {.protocol_version = kUSBDriverProtocolVersion,
                                       .bm_request_type = 0x80, .timeout_ms = 1, .w_length = 1};
    uint8_t byte = 0;
    uint32_t length = 0;
    assert(usb_driver_control_transfer(handle, &request, NULL, 0, &byte, 1, &length) == kIOReturnTimeout);
    assert(cancelled && !outstanding);
    const uint64_t timedOut = cancelled;
    outputError = kIOReturnBadArgument;
    assert(!usb_driver_control_transfer(handle, &request, NULL, 0, &byte, 1, &length));
    assert(cancelled == timedOut && handle->controlToken == timedOut + 1 && length == 1 && byte == 42);
    outputError = kIOReturnBadMessageID;
    assert(usb_driver_control_transfer(handle, &request, NULL, 0, &byte, 1, &length) == kIOReturnBadMessageID);
    assert(cancelled == handle->controlToken && !outstanding);
    outputError = kIOReturnVMError;
    repeatOutputError = true;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    assert(usb_driver_control_transfer(handle, &request, NULL, 0, &byte, 1, &length) == kIOReturnVMError);
    assert(clock_gettime_nsec_np(CLOCK_MONOTONIC) - start >= 1000000000);
    assert(cancelled == handle->controlToken && !outstanding);
    repeatOutputError = false;
    byte = 0;
    length = 0;
    outputError = kIOReturnNoMemory;
    assert(!usb_driver_control_transfer(handle, &request, NULL, 0, &byte, 1, &length));
    assert(handle->controlToken != cancelled && length == 1 && byte == 42);
    USBDriverControlResult response;
    assert(!usb_driver_submit_control(handle, &request, NULL, 0));
    outputError = kIOReturnNoMemory;
    assert(usb_driver_read_control(handle, &response) == kIOReturnNoMemory);
    assert(usb_driver_submit_control(handle, &request, NULL, 0) == kIOReturnBusy);
    assert(!usb_driver_read_control(handle, &response));
    assert(response.transferred == 1 && response.data[0] == 42);
    assert(usb_driver_read_control(handle, &response) == kIOReturnNotReady);
    outstanding = cancelled;
    USBDriverControlResult late;
    assert(usb_driver_read_control(handle, &late) == kIOReturnBadMessageID);
}

static void *send_event(void *arg) {
    pthread_mutex_lock(&lock);
    while (!calls) pthread_cond_wait(&polled, &lock);
    pthread_mutex_unlock(&lock);
    if (!arg) {
        usb_driver_cancel_wait(handle);
        return NULL;
    }
    enqueue(*(USBDriverCompletionRecord *)arg);
    mach_msg_header_t msg = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
                             .msgh_size = sizeof(msg), .msgh_remote_port = wakePort};
    assert(mach_msg_send(&msg) == KERN_SUCCESS);
    return NULL;
}

static void wait_for_event(USBDriverCompletionRecord *event, IOReturn expected) {
    calls = 0;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, send_event, event));
    USBDriverCompletionRecord record;
    assert(usb_driver_dequeue_completion(handle, &record, UINT32_MAX) == expected);
    if (event) assert(record.generation == event->generation && record.flags == event->flags);
    assert(!pthread_join(thread, NULL));
    if (event) {
        mach_port_status_t status;
        mach_msg_type_number_t count = MACH_PORT_RECEIVE_STATUS_COUNT;
        assert(!mach_port_get_attributes(mach_task_self(), wakePort, MACH_PORT_RECEIVE_STATUS,
                                         (mach_port_info_t)&status, &count));
        assert(status.mps_msgcount == 0);
    }
}

static void check_borrow(void) {
    USBDriverCompletionRecord record;
    USBDriverCompletionRecord stale = {.generation = 99, .sequence = 1, .byte_length = 1};
    USBDriverCompletionRecord next = {.generation = storage.ring.generation,
                                      .sequence = 2, .slot_index = 1, .byte_length = 1};
    enqueue(stale);
    publish(99);
    publish(77);
    failMap = true;
    unsigned before = calls;
    assert(usb_driver_dequeue_completion(handle, &record, 0) == kIOReturnNoMemory);
    assert(!usb_driver_dequeue_completion(handle, &record, 0));
    assert(record.sequence == 1 && record.generation == storage.ring.generation);

    uint8_t *base;
    uint64_t size;
    const uint8_t *slot;
    uint32_t capacity;
    assert(!usb_driver_map_stream_ring(handle, 0, &base, &size));
    assert(usb_driver_ring_read_slot(base, size, &next, &slot, &capacity) == kIOReturnBadMessageID);
    assert(usb_driver_ring_read_slot(base, size, &stale, &slot, &capacity) == kIOReturnBadMessageID);
    storage.ring.borrowed = 2;
    assert(usb_driver_ring_read_slot(base, size, &record, &slot, &capacity) == kIOReturnBusy);
    storage.ring.borrowed = 0;
    assert(!usb_driver_dequeue_completion(handle, &record, 0));
    assert(!usb_driver_ring_read_slot(base, size, &record, &slot, &capacity));
    assert(*slot == 99 && capacity == 64);
    assert(usb_driver_unmap_stream_ring(handle, 0) == kIOReturnBusy);
    assert(usb_driver_stop_stream(handle, 0) == kIOReturnBusy);
    USBDriverCompletionRecord retry;
    assert(usb_driver_dequeue_completion(handle, &retry, 0) == kIOReturnBusy);
    assert(usb_driver_ring_release_slot(base, size, &next) == kIOReturnBadMessageID);
    assert(usb_driver_ring_release_slot(base, size, &stale) == kIOReturnBadMessageID);
    assert(!usb_driver_ring_release_slot(base, size, &record));
    assert(!usb_driver_unmap_stream_ring(handle, 0));
    assert(!usb_driver_map_stream_ring(handle, 0, &base, &size));
    assert(!usb_driver_dequeue_completion(handle, &record, 0));
    assert(record.sequence == 2 && !usb_driver_ring_read_slot(base, size, &record, &slot, &capacity));
    assert(*slot == 77 && !usb_driver_ring_release_slot(base, size, &record));
    assert(calls == before + 1);
}

static void check_wraparound(void) {
    for (unsigned round = 0; round < 4; ++round) {
        unsigned before = calls;
        for (unsigned i = 0; i < queueCapacity; ++i) publish((uint8_t)(i + round));
        for (unsigned i = 0; i < queueCapacity; ++i) {
            USBDriverCompletionRecord record;
            const uint8_t *slot;
            uint32_t capacity;
            assert(!usb_driver_dequeue_completion(handle, &record, 0));
            assert(record.sequence == 3 + round * queueCapacity + i);
            assert(!usb_driver_ring_read_slot((uint8_t *)&storage, sizeof(storage), &record, &slot, &capacity));
            assert(slot[0] == i + round);
            assert(!usb_driver_ring_release_slot((uint8_t *)&storage, sizeof(storage), &record));
        }
        assert(calls == before + 2);
    }
}

static void check_close_borrowed(void) {
    USBDriverCompletionRecord record;
    const uint8_t *slot;
    uint32_t capacity;
    uint8_t *base;
    uint64_t size;
    assert(!usb_driver_map_stream_ring(handle, 0, &base, &size));
    assert(!usb_driver_start_stream(handle, 0));
    assert(!usb_driver_dequeue_completion(handle, &record, 0));
    assert(!usb_driver_ring_read_slot((uint8_t *)&storage, sizeof(storage), &record, &slot, &capacity));
    usb_driver_client_close(handle);
    assert(closed && !mapped && storage.ring.consumer_index == 1);
}

int main(void) {
    alarm(10);
    assert(!usb_driver_client_open(1, &handle));
    USBDriverEndpointDescriptorInfo endpoints[4];
    uint32_t count = 4;
    assert(!usb_driver_get_descriptors(handle, endpoints, 4, &count));
    assert(count == 0);
    assert(!usb_driver_start_stream(handle, 0));
    USBDriverCompletionRecord record;
    assert(usb_driver_dequeue_completion(handle, &record, 0) == kIOReturnTimeout);
    uint64_t before = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    assert(usb_driver_dequeue_completion(handle, &record, 15) == kIOReturnTimeout);
    assert(clock_gettime_nsec_np(CLOCK_MONOTONIC) - before >= 14000000);
    wait_for_event(NULL, kIOReturnAborted);
    check_borrow();
    check_wraparound();
    check_control();
    assert(!usb_driver_stop_stream(handle, 0));
    assert(!usb_driver_unmap_stream_ring(handle, 0));
    const IOReturn failures[] = {kIOReturnAborted, kIOReturnNoResources, kIOReturnOffline};
    for (unsigned i = 0; i < sizeof(failures) / sizeof(*failures); ++i) {
        assert(!usb_driver_start_stream(handle, 0));
        USBDriverCompletionRecord terminal = usb_driver_terminal_record(0, storage.ring.generation, failures[i], 100);
        wait_for_event(&terminal, failures[i]);
        assert(usb_driver_dequeue_completion(handle, &record, UINT32_MAX) == failures[i]);
        assert(record.status == failures[i] && (record.flags & kUSBDriverCompletionFlagTerminalError));
    }
    check_close_borrowed();
}
#endif
