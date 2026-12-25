#pragma once

#include <stddef.h>
#include <stdint.h>
#include "USBDriverConfig.h"

// OpenSession takes the protocol version as its sole scalar input.
// StartStream through GetStats take a stream index as their sole scalar input. StartStream returns its generation.
// ControlTransfer submits one request. ReadControlResult returns busy until completion.
typedef enum USBDriverSelector {
    kUSBDriverSelOpenSession = 0,
    kUSBDriverSelCloseSession = 1,
    kUSBDriverSelGetDeviceInfo = 2,
    kUSBDriverSelGetDescriptors = 3,
    kUSBDriverSelControlTransfer = 4,
    kUSBDriverSelConfigureStream = 5,
    kUSBDriverSelStartStream = 6,
    kUSBDriverSelStopStream = 7,
    kUSBDriverSelResetPipe = 8,
    kUSBDriverSelGetStats = 9,
    kUSBDriverSelRegisterCompletionAction = 10,
    kUSBDriverSelReadControlResult = 11,
    kUSBDriverSelCancelControlTransfer = 12,
    kUSBDriverSelDequeueCompletions = 13,
    kUSBDriverSelectorCount = 14
} USBDriverSelector;

typedef enum USBDriverMemoryType {
    kUSBDriverMemStreamRingBase = 0x100  // Add the stream index.
} USBDriverMemoryType;

typedef enum USBDriverStatus {
    kUSBDriverStatusOK = 0,
    kUSBDriverStatusInvalidArgument = 1,
    kUSBDriverStatusUnsupportedVersion = 2,
    kUSBDriverStatusSessionNotOpen = 3,
    kUSBDriverStatusSessionAlreadyOwned = 4,
    kUSBDriverStatusPermissionDenied = 5,
    kUSBDriverStatusOutOfRange = 6,
    kUSBDriverStatusOverflow = 7,
    kUSBDriverStatusNotConfigured = 8,
    kUSBDriverStatusAlreadyRunning = 9,
    kUSBDriverStatusNotRunning = 10,
    kUSBDriverStatusQueueFull = 11,
    kUSBDriverStatusQueueEmpty = 12
} USBDriverStatus;

typedef enum USBDriverTransferType {
    kUSBDriverTransferControl = 0,
    kUSBDriverTransferIsochronous = 1,
    kUSBDriverTransferBulk = 2,
    kUSBDriverTransferInterrupt = 3
} USBDriverTransferType;

#define kUSBDriverVarSize UINT32_MAX
#define kUSBDriverRingMagic 0x4434333552494E47ULL
#define kUSBDriverRingAlignment 64u

// Scalar counts are in uint64_t units. Structure sizes are in bytes.
typedef struct USBDriverMethodSpec {
    uint32_t scalar_in_count;
    uint32_t struct_in_size;
    uint32_t scalar_out_count;
    uint32_t struct_out_size;
} USBDriverMethodSpec;

typedef struct USBDriverDeviceInfo {
    uint32_t protocol_version;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_device;
    uint8_t device_class;
    uint8_t device_subclass;
    uint8_t device_protocol;
    uint8_t max_packet_size_0;
    uint8_t num_configurations;
    uint8_t active_configuration;
    uint16_t num_interfaces;
    uint16_t num_endpoints;
    uint32_t session_active;
    uint64_t link_speed_bps;
    uint64_t reserved;
} USBDriverDeviceInfo;

typedef struct USBDriverEndpointDescriptorInfo {
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t endpoint_address;
    uint8_t attributes;
    uint8_t transfer_type;
    uint8_t padding;
    uint16_t max_packet_size;
    uint8_t interval;
    uint8_t reserved[7];
} USBDriverEndpointDescriptorInfo;

typedef struct USBDriverControlResult {
    uint64_t token;
    int32_t status;
    uint32_t transferred;
    uint8_t data[kUSBDriverMaxControlPayload];
} USBDriverControlResult;

// OUT data follows the header. IN data is returned by ReadControlResult.
typedef struct USBDriverControlRequest {
    uint32_t protocol_version;
    uint8_t bm_request_type;
    uint8_t b_request;
    uint16_t w_value;
    uint16_t w_index;
    uint16_t w_length;
    uint32_t timeout_ms;
    uint32_t flags;
    uint32_t data_length;
    uint64_t token;
} USBDriverControlRequest;

typedef struct USBDriverStreamConfig {
    uint32_t protocol_version;
    uint32_t stream_index;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t endpoint_address;
    uint8_t transfer_type;
    uint32_t slot_count;
    uint32_t slot_size;  // Requested payload capacity in bytes.
    uint32_t max_in_flight;
    uint32_t flags;
    uint32_t reserved;
} USBDriverStreamConfig;

typedef struct USBDriverStreamStats {
    uint32_t stream_index;
    uint32_t active;
    uint64_t bytes_transferred;
    uint64_t frames_completed;
    uint64_t frames_dropped;
    uint64_t short_packets;
    uint64_t stall_recoveries;
    uint64_t error_count;
    int32_t last_error_code;
    uint32_t padding;
    uint64_t last_completion_ns;
    uint64_t producer_index;
    uint64_t consumer_index;
    uint64_t reserved;
} USBDriverStreamStats;

typedef struct USBDriverCompletionRecord {
    uint32_t stream_index;
    uint32_t slot_index;
    uint32_t byte_length;
    int32_t status;
    uint32_t flags;
    uint32_t padding;
    uint64_t sequence;
    uint64_t host_monotonic_ns;
    uint64_t generation;
} USBDriverCompletionRecord;

#define kUSBDriverMaxCompletionBatch 16u

typedef struct USBDriverCompletionBatch {
    uint32_t count;
    uint32_t reserved;
    USBDriverCompletionRecord records[kUSBDriverMaxCompletionBatch];
} USBDriverCompletionBatch;

#define kUSBDriverCompletionCapacity (kUSBDriverMaxStreams * kUSBDriverMaxRingSlots)
#define kUSBDriverCompletionFlagTerminalError 1u
#define kUSBDriverCompletionFlagStreamStopped 2u

static inline int usb_driver_valid_completion(const USBDriverCompletionRecord *record) {
    if (!record->generation || record->stream_index >= kUSBDriverMaxStreams || record->padding)
        return 0;
    if (record->flags == (kUSBDriverCompletionFlagTerminalError | kUSBDriverCompletionFlagStreamStopped))
        return record->status && !record->byte_length && !record->slot_index && !record->sequence;
    return !record->flags && !record->status && record->slot_index < kUSBDriverMaxRingSlots &&
           record->byte_length <= kUSBDriverMaxSlotSize;
}

static inline USBDriverCompletionRecord usb_driver_terminal_record(uint32_t stream, uint64_t generation,
                                                                    int32_t status, uint64_t timestamp) {
    USBDriverCompletionRecord record = {
        stream, 0, 0, status, kUSBDriverCompletionFlagTerminalError | kUSBDriverCompletionFlagStreamStopped,
        0, 0, timestamp, generation
    };
    return record;
}

// Geometry stays fixed while mapped. Indices count slots modulo 2^64.
// Access shared counters and active atomically. Each index has one writer.
typedef struct USBDriverRingHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t stream_index;
    uint32_t slot_count;
    uint32_t slot_size;  // Physical stride rounded up to kUSBDriverRingAlignment.
    uint64_t data_offset;
    uint64_t total_bytes;
    uint64_t producer_index;
    uint64_t generation;
    uint32_t borrowed;  // 0 idle, 1 consumer holds slot, 2 producer changing generation.
    uint32_t padding;
    uint64_t consumer_index;
    uint64_t dropped_count;
    uint32_t active;
    uint32_t reserved[11];
} USBDriverRingHeader;

#ifdef __cplusplus
#define USB_DRIVER_ABI_ASSERT(expr) static_assert(expr, #expr)
#else
#define USB_DRIVER_ABI_ASSERT(expr) _Static_assert(expr, #expr)
#endif

USB_DRIVER_ABI_ASSERT(sizeof(USBDriverStatus) == 4);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverMethodSpec) == 16);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverDeviceInfo) == 40);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverEndpointDescriptorInfo) == 16);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverControlRequest) == 32);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverStreamConfig) == 32);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverStreamStats) == 96);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverControlResult) == 16 + kUSBDriverMaxControlPayload);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverCompletionRecord) == 48);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverCompletionBatch) == 8 + 48 * kUSBDriverMaxCompletionBatch);
USB_DRIVER_ABI_ASSERT(sizeof(USBDriverRingHeader) == 128);
USB_DRIVER_ABI_ASSERT(offsetof(USBDriverRingHeader, producer_index) == 40);
USB_DRIVER_ABI_ASSERT(offsetof(USBDriverRingHeader, consumer_index) == 64);
USB_DRIVER_ABI_ASSERT(offsetof(USBDriverRingHeader, dropped_count) == 72);

#undef USB_DRIVER_ABI_ASSERT
