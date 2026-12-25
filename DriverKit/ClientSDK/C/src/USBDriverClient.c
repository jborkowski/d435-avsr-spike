#include "USBDriverClient.h"

#include <IOKit/OSMessageNotification.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct USBDriverHotplugHandle {
    IONotificationPortRef port;
    dispatch_queue_t queue;
    io_iterator_t matched;
    io_iterator_t terminated;
    USBDriverHotplugCallback callback;
    void *context;
};

static CFMutableDictionaryRef service_match(const char *name) {
    CFMutableDictionaryRef match = IOServiceMatching("IOUserService");
    if (!match) return NULL;
    CFStringRef userClass = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    const void *keys[] = {CFSTR("IOUserClass"), CFSTR("IOUserServerName")};
    const void *values[] = {userClass, CFSTR(kUSBDriverDextBundleID)};
    CFDictionaryRef properties = userClass ? CFDictionaryCreate(NULL, keys, values, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    if (userClass) CFRelease(userClass);
    if (!properties) {
        CFRelease(match);
        return NULL;
    }
    CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), properties);
    CFRelease(properties);
    return match;
}

IOReturn usb_driver_find_service(const char *name, io_service_t *service) {
    if (!name || !*name || !service) return kIOReturnBadArgument;
    CFMutableDictionaryRef match = service_match(name);
    if (!match) return kIOReturnNoMemory;
    *service = IOServiceGetMatchingService(kIOMainPortDefault, match);
    return *service ? kIOReturnSuccess : kIOReturnNotFound;
}

static void drain(void *context, io_iterator_t iterator) {
    USBDriverHotplugHandle *h = context;
    io_service_t service;
    while ((service = IOIteratorNext(iterator))) {
        if (h->callback) h->callback(service, iterator == h->matched, h->context);
        IOObjectRelease(service);
    }
}

static void arm_notifications(void *context) {
    USBDriverHotplugHandle *h = context;
    IONotificationPortSetDispatchQueue(h->port, h->queue);
    drain(h, h->terminated);
    drain(h, h->matched);
}

static void destroy_monitor(void *context) {
    USBDriverHotplugHandle *h = context;
    if (h->matched) IOObjectRelease(h->matched);
    if (h->terminated) IOObjectRelease(h->terminated);
    if (h->port) IONotificationPortDestroy(h->port);
    if (h->queue) dispatch_release(h->queue);
    free(h);
}

void usb_driver_hotplug_stop(USBDriverHotplugHandle *h) {
    if (!h) return;
    if (dispatch_get_specific(h)) {
        // Finish the current iterator before releasing it.
        h->callback = NULL;
        dispatch_async_f(h->queue, h, destroy_monitor);
    } else {
        dispatch_sync_f(h->queue, h, destroy_monitor);
    }
}

IOReturn usb_driver_hotplug_start(const char *name, USBDriverHotplugCallback cb, void *ctx,
                                 USBDriverHotplugHandle **out) {
    if (!out || !cb || !name || !*name) return kIOReturnBadArgument;
    *out = NULL;
    USBDriverHotplugHandle *h = calloc(1, sizeof(*h));
    if (!h) return kIOReturnNoMemory;
    h->callback = cb;
    h->context = ctx;
    h->queue = dispatch_queue_create("com.d435avsr.usbhost.hotplug", DISPATCH_QUEUE_SERIAL);
    h->port = IONotificationPortCreate(kIOMainPortDefault);
    if (!h->port || !h->queue) {
        destroy_monitor(h);
        return kIOReturnNoMemory;
    }
    dispatch_queue_set_specific(h->queue, h, h, NULL);
    CFMutableDictionaryRef match = service_match(name);
    if (!match) {
        destroy_monitor(h);
        return kIOReturnNoMemory;
    }
    // Both registrations consume a reference to the matching dictionary.
    IOReturn result = IOServiceAddMatchingNotification(h->port, kIOTerminatedNotification,
                                                      CFRetain(match), drain, h, &h->terminated);
    if (result == kIOReturnSuccess) {
        result = IOServiceAddMatchingNotification(h->port, kIOMatchedNotification,
                                                  match, drain, h, &h->matched);
    } else {
        CFRelease(match);
    }
    if (result != kIOReturnSuccess) {
        destroy_monitor(h);
        return result;
    }
    *out = h;
    dispatch_async_f(h->queue, h, arm_notifications);
    return kIOReturnSuccess;
}

typedef struct {
    mach_vm_address_t address;
    mach_vm_size_t size;
} Mapping;

struct USBDriverClientHandle {
    io_connect_t connection;
    mach_port_t notification;
    bool cancelled;
    uint64_t controlToken;
    uint64_t generation[kUSBDriverMaxStreams];
    USBDriverCompletionRecord pending;
    USBDriverCompletionRecord terminal;
    USBDriverCompletionBatch batch;
    uint32_t cursor;
    Mapping rings[kUSBDriverMaxStreams];
};

IOReturn usb_driver_client_open(io_service_t service, USBDriverClientHandle **out) {
    if (!out || !service) return kIOReturnBadArgument;
    *out = NULL;
    USBDriverClientHandle *h = calloc(1, sizeof(*h));
    if (!h) return kIOReturnNoMemory;
    IOReturn result = IOServiceOpen(service, mach_task_self(), 0, &h->connection);
    if (result == kIOReturnSuccess) {
        uint64_t version = kUSBDriverProtocolVersion;
        result = IOConnectCallMethod(h->connection, kUSBDriverSelOpenSession, &version, 1,
                                     NULL, 0, NULL, NULL, NULL, NULL);
        if (result != kIOReturnSuccess) IOServiceClose(h->connection);
    }
    if (result != kIOReturnSuccess) {
        free(h);
        return result;
    }
    *out = h;
    return kIOReturnSuccess;
}

IOReturn usb_driver_client_open_default(USBDriverClientHandle **out) {
    if (!out) return kIOReturnBadArgument;
    *out = NULL;
    io_service_t service;
    IOReturn result = usb_driver_find_service(kUSBDriverServiceClassName, &service);
    if (result != kIOReturnSuccess) return result;
    result = usb_driver_client_open(service, out);
    IOObjectRelease(service);
    return result;
}

static IOReturn unmap(USBDriverClientHandle *h, uint32_t type, Mapping *m) {
    if (!m->address) return kIOReturnSuccess;
    IOReturn result = IOConnectUnmapMemory64(h->connection, type, mach_task_self(), m->address);
    if (result == kIOReturnSuccess) *m = (Mapping){0};
    return result;
}

void usb_driver_client_close(USBDriverClientHandle *h) {
    if (!h) return;
    for (uint32_t i = 0; i < kUSBDriverMaxStreams; ++i) {
        USBDriverRingHeader *ring = (USBDriverRingHeader *)h->rings[i].address;
        if (!ring || h->rings[i].size < sizeof(*ring)) continue;
        if (h->pending.generation && h->pending.stream_index == i)
            usb_driver_ring_release_slot((uint8_t *)ring, h->rings[i].size, &h->pending);
        uint32_t held = 1;
        __atomic_compare_exchange_n(&ring->borrowed, &held, 0, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    IOConnectCallMethod(h->connection, kUSBDriverSelCloseSession, NULL, 0, NULL, 0,
                        NULL, NULL, NULL, NULL);
    for (uint32_t i = 0; i < kUSBDriverMaxStreams; ++i) usb_driver_unmap_stream_ring(h, i);
    IOServiceClose(h->connection);
    if (h->notification) mach_port_mod_refs(mach_task_self(), h->notification, MACH_PORT_RIGHT_RECEIVE, -1);
    free(h);
}

IOReturn usb_driver_get_device_info(USBDriverClientHandle *h, USBDriverDeviceInfo *info) {
    if (!h || !info) return kIOReturnBadArgument;
    size_t size = sizeof(*info);
    IOReturn result = IOConnectCallStructMethod(h->connection, kUSBDriverSelGetDeviceInfo,
                                               NULL, 0, info, &size);
    if (result != kIOReturnSuccess) return result;
    if (size != sizeof(*info)) return kIOReturnBadMessageID;
    return info->protocol_version == kUSBDriverProtocolVersion ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn usb_driver_get_descriptors(USBDriverClientHandle *h, USBDriverEndpointDescriptorInfo *eps,
                                   uint32_t max_eps, uint32_t *count) {
    if (!h || !eps || !count || !max_eps) return kIOReturnBadArgument;
    const size_t capacity = (max_eps > kUSBDriverMaxEndpoints ? kUSBDriverMaxEndpoints : max_eps)
                          * sizeof(*eps);
    size_t size = capacity;
    IOReturn result = IOConnectCallStructMethod(h->connection, kUSBDriverSelGetDescriptors,
                                               NULL, 0, eps, &size);
    if (result != kIOReturnSuccess) return result;
    if (size > capacity || size % sizeof(*eps)) return kIOReturnBadMessageID;
    *count = (uint32_t)(size / sizeof(*eps));
    return kIOReturnSuccess;
}

IOReturn usb_driver_submit_control(USBDriverClientHandle *h, const USBDriverControlRequest *req,
                                   const uint8_t *tx, uint32_t tx_len) {
    if (!h || !req || req->protocol_version != kUSBDriverProtocolVersion ||
        req->timeout_ms > 30000 || req->w_length > kUSBDriverMaxControlPayload ||
        req->data_length != tx_len || (tx_len && !tx) ||
        tx_len != ((req->bm_request_type & 0x80) ? 0u : req->w_length)) return kIOReturnBadArgument;
    uint8_t buffer[sizeof(*req) + kUSBDriverMaxControlPayload];
    USBDriverControlRequest request = *req;
    request.token = h->controlToken + 1;
    if (!request.token) request.token = 1;
    memcpy(buffer, &request, sizeof(request));
    if (tx_len) memcpy(buffer + sizeof(*req), tx, tx_len);
    IOReturn result = IOConnectCallStructMethod(h->connection, kUSBDriverSelControlTransfer,
                                                buffer, sizeof(*req) + tx_len, NULL, NULL);
    if (!result) h->controlToken = request.token;
    return result;
}

IOReturn usb_driver_read_control(USBDriverClientHandle *h, USBDriverControlResult *response) {
    if (!h || !response) return kIOReturnBadArgument;
    size_t size = sizeof(*response);
    IOReturn result = IOConnectCallStructMethod(h->connection, kUSBDriverSelReadControlResult,
                                               NULL, 0, response, &size);
    if (result) return result;
    return size == sizeof(*response) && response->token == h->controlToken &&
           response->transferred <= kUSBDriverMaxControlPayload
        ? kIOReturnSuccess : kIOReturnBadMessageID;
}

IOReturn usb_driver_control_transfer(USBDriverClientHandle *h, const USBDriverControlRequest *req,
                                    const uint8_t *tx, uint32_t tx_len, uint8_t *rx,
                                    uint32_t rx_cap, uint32_t *transferred) {
    if (!req || !transferred) return kIOReturnBadArgument;
    const bool input = (req->bm_request_type & 0x80) != 0;
    if (input && (rx_cap < req->w_length || (req->w_length && !rx))) return kIOReturnBadArgument;
    IOReturn result = usb_driver_submit_control(h, req, tx, tx_len);
    if (result) return result;
    // Keep the synchronous API wait in the caller, outside both driver queues.
    USBDriverControlResult response;
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) +
        ((req->timeout_ms ? req->timeout_ms : 5000) + 1000ULL) * 1000000;
    do {
        result = usb_driver_read_control(h, &response);
        if (!result) {
            result = response.transferred > req->w_length ? kIOReturnBadMessageID : response.status;
            if (result) break;
            if (input && response.transferred) memcpy(rx, response.data, response.transferred);
            *transferred = response.transferred;
            return kIOReturnSuccess;
        }
        // The user client reports a failed output mapping as BadArgument.
        if (result != kIOReturnBusy && result != kIOReturnBadArgument &&
            result != kIOReturnNoMemory && result != kIOReturnNoResources &&
            result != kIOReturnVMError && result != kIOReturnNoSpace) break;
        if (result == kIOReturnBusy) result = kIOReturnTimeout;
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    } while (clock_gettime_nsec_np(CLOCK_MONOTONIC) < deadline);

    // CancelControlTransfer synchronously drains both in-flight and undelivered results.
    IOReturn cancel = IOConnectCallScalarMethod(h->connection, kUSBDriverSelCancelControlTransfer,
                                               &h->controlToken, 1, NULL, NULL);
    return cancel ? cancel : result;
}

IOReturn usb_driver_configure_stream(USBDriverClientHandle *h, const USBDriverStreamConfig *cfg) {
    if (!h || !cfg || cfg->stream_index >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    if (h->rings[cfg->stream_index].address) return kIOReturnBusy;
    return IOConnectCallStructMethod(h->connection, kUSBDriverSelConfigureStream,
                                     cfg, sizeof(*cfg), NULL, NULL);
}

static IOReturn stream_call(USBDriverClientHandle *h, USBDriverSelector selector,
                            uint64_t index, USBDriverStreamStats *stats) {
    if (!h || index >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    size_t size = sizeof(*stats);
    IOReturn result = IOConnectCallMethod(h->connection, selector, &index, 1, NULL, 0, NULL, NULL,
                                         stats, stats ? &size : NULL);
    if (result == kIOReturnSuccess && stats && (size != sizeof(*stats) || stats->stream_index != index))
        return kIOReturnBadMessageID;
    return result;
}

static IOReturn register_wakeup(USBDriverClientHandle *h) {
    if (h->notification) return kIOReturnSuccess;
    mach_port_t port;
    IOReturn result = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (result) return result;
    uint64_t reference[kOSAsyncRef64Count] = {0};
    result = IOConnectCallAsyncScalarMethod(h->connection, kUSBDriverSelRegisterCompletionAction,
        port, reference, kOSAsyncRef64Count, NULL, 0, NULL, NULL);
    if (result) mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    else h->notification = port;
    return result;
}

IOReturn usb_driver_start_stream(USBDriverClientHandle *h, uint32_t index) {
    if (!h || index >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    IOReturn result = register_wakeup(h);
    if (result) return result;
    uint64_t input = index, generation = 0;
    uint32_t count = 1;
    result = IOConnectCallScalarMethod(h->connection, kUSBDriverSelStartStream, &input, 1,
                                       &generation, &count);
    if (result) return result;
    if (count != 1 || !generation) return kIOReturnBadMessageID;
    h->generation[index] = generation;
    h->terminal = (USBDriverCompletionRecord){0};
    if (h->pending.stream_index == index) h->pending.generation = 0;
    return kIOReturnSuccess;
}

IOReturn usb_driver_stop_stream(USBDriverClientHandle *h, uint32_t index) {
    IOReturn result = stream_call(h, kUSBDriverSelStopStream, index, NULL);
    if (!result) {
        h->generation[index] = 0;
        if (h->pending.stream_index == index) h->pending.generation = 0;
    }
    return result;
}

IOReturn usb_driver_reset_pipe(USBDriverClientHandle *h, uint32_t index) {
    return stream_call(h, kUSBDriverSelResetPipe, index, NULL);
}

IOReturn usb_driver_get_stats(USBDriverClientHandle *h, uint32_t index, USBDriverStreamStats *stats) {
    if (!stats) return kIOReturnBadArgument;
    return stream_call(h, kUSBDriverSelGetStats, index, stats);
}

static IOReturn map_region(USBDriverClientHandle *h, uint32_t type, Mapping *m) {
    if (m->address) return kIOReturnSuccess;
    Mapping region = {0};
    IOReturn result = IOConnectMapMemory64(h->connection, type, mach_task_self(),
                                          &region.address, &region.size, kIOMapAnywhere);
    if (result == kIOReturnSuccess) *m = region;
    return result;
}

// Periodic polls also detect cancellation and provider loss without a Mach message.
static IOReturn wait_until(mach_port_t port, uint64_t deadline) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if (now >= deadline) return kIOReturnTimeout;
    uint64_t remaining = (deadline - now - 1) / 1000000 + 1;
    union {
        mach_msg_header_t header;
        uint8_t bytes[4096];
    } message;
    mach_msg_return_t result = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
        0, sizeof(message), port, remaining > 100 ? 100 : (mach_msg_timeout_t)remaining, MACH_PORT_NULL);
    if (!result) mach_msg_destroy(&message.header);
    return result;
}

void usb_driver_cancel_wait(USBDriverClientHandle *h) {
    if (h) __atomic_store_n(&h->cancelled, true, __ATOMIC_RELEASE);
}

typedef struct {
    uint32_t index;
    uint32_t stride;
    uint64_t consumer;
    bool empty;
} RingCursor;

static IOReturn read_cursor(const uint8_t *base, uint64_t size, RingCursor *cursor) {
    if (!base || (uintptr_t)base % _Alignof(USBDriverRingHeader) || size < sizeof(USBDriverRingHeader))
        return kIOReturnBadArgument;
    const USBDriverRingHeader *header = (const USBDriverRingHeader *)base;
    const uint32_t count = __atomic_load_n(&header->slot_count, __ATOMIC_RELAXED);
    const uint32_t stride = __atomic_load_n(&header->slot_size, __ATOMIC_RELAXED);
    if (header->magic != kUSBDriverRingMagic || header->version != kUSBDriverProtocolVersion ||
        header->stream_index >= kUSBDriverMaxStreams || header->data_offset != sizeof(*header) ||
        count < kUSBDriverMinRingSlots || count > kUSBDriverMaxRingSlots || (count & (count - 1)) ||
        !stride || stride > kUSBDriverMaxSlotSize || stride % kUSBDriverRingAlignment ||
        __atomic_load_n(&header->active, __ATOMIC_ACQUIRE) > 1) return kIOReturnBadArgument;
    const uint64_t total = sizeof(*header) + (uint64_t)count * stride;
    if (header->total_bytes != total || total > size || total > kUSBDriverMaxRingBytes)
        return kIOReturnBadArgument;

    const uint64_t consumer = __atomic_load_n(&header->consumer_index, __ATOMIC_ACQUIRE);
    const uint64_t producer = __atomic_load_n(&header->producer_index, __ATOMIC_ACQUIRE);
    if (producer - consumer > count) return kIOReturnOverrun;
    *cursor = (RingCursor){(uint32_t)(consumer & (count - 1)), stride, consumer, consumer == producer};
    return kIOReturnSuccess;
}

IOReturn usb_driver_map_stream_ring(USBDriverClientHandle *h, uint32_t index, uint8_t **base,
                                   uint64_t *size) {
    if (!h || index >= kUSBDriverMaxStreams || !base || !size) return kIOReturnBadArgument;
    Mapping *ring = &h->rings[index];
    IOReturn result = map_region(h, kUSBDriverMemStreamRingBase + index, ring);
    if (result != kIOReturnSuccess) return result;
    RingCursor cursor;
    result = read_cursor((const uint8_t *)ring->address, ring->size, &cursor);
    if (result != kIOReturnSuccess || ((USBDriverRingHeader *)ring->address)->stream_index != index) {
        usb_driver_unmap_stream_ring(h, index);
        return kIOReturnBadMessageID;
    }
    *base = (uint8_t *)ring->address;
    *size = ring->size;
    return kIOReturnSuccess;
}

IOReturn usb_driver_unmap_stream_ring(USBDriverClientHandle *h, uint32_t index) {
    if (!h || index >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    Mapping *mapping = &h->rings[index];
    USBDriverRingHeader *ring = (USBDriverRingHeader *)mapping->address;
    if (ring && mapping->size >= sizeof(*ring)) {
        if (__atomic_load_n(&ring->borrowed, __ATOMIC_ACQUIRE) == 1) return kIOReturnBusy;
    }
    return unmap(h, kUSBDriverMemStreamRingBase + index, mapping);
}

static IOReturn check_record(USBDriverRingHeader *ring, uint64_t size,
                             const USBDriverCompletionRecord *record, RingCursor *cursor) {
    IOReturn result = read_cursor((const uint8_t *)ring, size, cursor);
    if (result) return result;
    if (cursor->empty || !record->generation ||
        record->generation != __atomic_load_n(&ring->generation, __ATOMIC_ACQUIRE) ||
        record->stream_index != ring->stream_index || record->slot_index != cursor->index ||
        record->sequence != cursor->consumer + 1 || record->byte_length > cursor->stride)
        return kIOReturnBadMessageID;
    return kIOReturnSuccess;
}

IOReturn usb_driver_ring_read_slot(uint8_t *base, uint64_t size, const USBDriverCompletionRecord *record,
                                  const uint8_t **slot, uint32_t *capacity) {
    USBDriverRingHeader *ring = (USBDriverRingHeader *)base;
    if (!slot || !capacity || !record || !ring || size < sizeof(*ring) ||
        (uintptr_t)base % _Alignof(USBDriverRingHeader)) return kIOReturnBadArgument;
    uint32_t idle = 0;
    if (!__atomic_compare_exchange_n(&ring->borrowed, &idle, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return kIOReturnBusy;
    RingCursor cursor;
    IOReturn result = check_record(ring, size, record, &cursor);
    if (result) {
        __atomic_store_n(&ring->borrowed, 0, __ATOMIC_RELEASE);
        return result;
    }
    *slot = base + sizeof(*ring) + (uint64_t)cursor.index * cursor.stride;
    *capacity = cursor.stride;
    return kIOReturnSuccess;
}

IOReturn usb_driver_ring_release_slot(uint8_t *base, uint64_t size, const USBDriverCompletionRecord *record) {
    USBDriverRingHeader *ring = (USBDriverRingHeader *)base;
    if (!record || !ring || size < sizeof(*ring) || (uintptr_t)base % _Alignof(USBDriverRingHeader) ||
        __atomic_load_n(&ring->borrowed, __ATOMIC_ACQUIRE) != 1) return kIOReturnBadArgument;
    RingCursor cursor;
    IOReturn result = check_record(ring, size, record, &cursor);
    if (result) return result;
    __atomic_store_n(&ring->consumer_index, cursor.consumer + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->borrowed, 0, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

static bool any_active(const USBDriverClientHandle *h) {
    for (uint32_t i = 0; i < kUSBDriverMaxStreams; ++i)
        if (h->generation[i]) return true;
    return false;
}

static IOReturn refill(USBDriverClientHandle *h) {
    size_t size = sizeof(h->batch);
    USBDriverCompletionBatch batch;
    IOReturn result = IOConnectCallStructMethod(h->connection, kUSBDriverSelDequeueCompletions,
                                                 NULL, 0, &batch, &size);
    if (result) return result;
    if (size != sizeof(batch) || batch.reserved || batch.count > kUSBDriverMaxCompletionBatch)
        return kIOReturnBadMessageID;
    for (uint32_t i = 0; i < batch.count; ++i)
        if (!usb_driver_valid_completion(&batch.records[i])) return kIOReturnBadMessageID;
    h->batch = batch;
    h->cursor = 0;
    return kIOReturnSuccess;
}

IOReturn usb_driver_dequeue_completion(USBDriverClientHandle *h, USBDriverCompletionRecord *record,
                                      uint32_t timeout_ms) {
    if (!h || !record) return kIOReturnBadArgument;
    *record = (USBDriverCompletionRecord){0};
    IOReturn result = register_wakeup(h);
    if (result) return result;
    const uint64_t deadline = timeout_ms == UINT32_MAX ? UINT64_MAX :
        clock_gettime_nsec_np(CLOCK_MONOTONIC) + timeout_ms * 1000000ULL;
    for (;;) {
        if (__atomic_exchange_n(&h->cancelled, false, __ATOMIC_ACQ_REL)) return kIOReturnAborted;
        if (h->cursor == h->batch.count) {
            result = refill(h);
            if (result) return result;
        }
        if (h->cursor < h->batch.count) {
            const USBDriverCompletionRecord next = h->batch.records[h->cursor];
            const uint32_t index = next.stream_index;
            const bool stale = next.generation != h->generation[index];
            if (stale || (next.flags & kUSBDriverCompletionFlagStreamStopped)) {
                ++h->cursor;
                if (stale) continue;
                h->generation[index] = 0;
                h->terminal = *record = next;
                return next.status ? next.status : kIOReturnNotReady;
            }

            uint8_t *base;
            uint64_t bytes;
            result = usb_driver_map_stream_ring(h, index, &base, &bytes);
            if (!result) {
                USBDriverRingHeader *ring = (USBDriverRingHeader *)base;
                if (__atomic_load_n(&ring->borrowed, __ATOMIC_ACQUIRE)) return kIOReturnBusy;
                if (h->pending.generation &&
                    __atomic_load_n(&ring->consumer_index, __ATOMIC_ACQUIRE) == next.sequence) {
                    ++h->cursor;
                    h->pending.generation = 0;
                    continue;
                }
                RingCursor cursor;
                result = check_record(ring, bytes, &next, &cursor);
                if (!result) h->pending = *record = next;
            }
            if (result == kIOReturnBadMessageID || result == kIOReturnOverrun) {
                IOReturn stop = usb_driver_stop_stream(h, index);
                if (stop) return stop;
                h->terminal = *record = usb_driver_terminal_record(index, next.generation, result,
                                                                   next.host_monotonic_ns);
            }
            return result;
        }
        if (!any_active(h)) {
            *record = h->terminal;
            return record->status ? record->status : kIOReturnNotReady;
        }
        result = wait_until(h->notification, deadline);
        if (result == MACH_RCV_TIMED_OUT) continue;
        if (result) return result;
    }
}
