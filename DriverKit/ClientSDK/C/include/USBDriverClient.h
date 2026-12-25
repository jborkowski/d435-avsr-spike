#pragma once

#include <stdbool.h>
#include <IOKit/IOKitLib.h>
#include "USBDriverProtocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct USBDriverClientHandle USBDriverClientHandle;
typedef struct USBDriverHotplugHandle USBDriverHotplugHandle;

// Release a successful lookup with IOObjectRelease. Callback services are borrowed
// for the duration of the callback, including the initial enumeration.
IOReturn usb_driver_find_service(const char *service_class_name, io_service_t *out_service);
typedef void (*USBDriverHotplugCallback)(io_service_t service, bool arrived, void *user_ctx);
IOReturn usb_driver_hotplug_start(const char *service_class_name, USBDriverHotplugCallback cb,
                                 void *user_ctx, USBDriverHotplugHandle **out_handle);
// Call once. Callbacks run on a private serial queue and may stop their own monitor.
void usb_driver_hotplug_stop(USBDriverHotplugHandle *handle);

// Open borrows the service. Serialize operations per handle, including close.
IOReturn usb_driver_client_open(io_service_t service, USBDriverClientHandle **out_handle);
IOReturn usb_driver_client_open_default(USBDriverClientHandle **out_handle);
void usb_driver_client_close(USBDriverClientHandle *handle);

IOReturn usb_driver_get_device_info(USBDriverClientHandle *h, USBDriverDeviceInfo *out_info);
IOReturn usb_driver_get_descriptors(USBDriverClientHandle *h, USBDriverEndpointDescriptorInfo *out_eps,
                                   uint32_t max_eps, uint32_t *out_count);
// One outstanding request. Read returns kIOReturnBusy until the result is ready.
IOReturn usb_driver_submit_control(USBDriverClientHandle *h, const USBDriverControlRequest *req,
                                   const uint8_t *tx, uint32_t tx_len);
IOReturn usb_driver_read_control(USBDriverClientHandle *h, USBDriverControlResult *response);
IOReturn usb_driver_control_transfer(USBDriverClientHandle *h, const USBDriverControlRequest *req,
                                    const uint8_t *tx_data, uint32_t tx_len, uint8_t *rx_data,
                                    uint32_t rx_cap, uint32_t *out_transferred);
IOReturn usb_driver_configure_stream(USBDriverClientHandle *h, const USBDriverStreamConfig *cfg);
IOReturn usb_driver_start_stream(USBDriverClientHandle *h, uint32_t stream_index);
IOReturn usb_driver_stop_stream(USBDriverClientHandle *h, uint32_t stream_index);
IOReturn usb_driver_reset_pipe(USBDriverClientHandle *h, uint32_t stream_index);
IOReturn usb_driver_get_stats(USBDriverClientHandle *h, uint32_t stream_index,
                             USBDriverStreamStats *out_stats);

// Mappings belong to the handle. Repeated maps return the same region.
IOReturn usb_driver_map_stream_ring(USBDriverClientHandle *h, uint32_t stream_index,
                                   uint8_t **out_base, uint64_t *out_size);
// Returns kIOReturnBusy while a slot is borrowed. Release the slot before unmapping.
IOReturn usb_driver_unmap_stream_ring(USBDriverClientHandle *h, uint32_t stream_index);
// An unreleased completion is returned again on retry. Terminal records return their status.
// Zero polls once, UINT32_MAX waits indefinitely. An expired wait returns kIOReturnTimeout.
IOReturn usb_driver_dequeue_completion(USBDriverClientHandle *h, USBDriverCompletionRecord *out_record,
                                      uint32_t timeout_ms);
// May run concurrently with dequeue. Cancels the current or next wait.
// Join the waiter before closing the handle.
void usb_driver_cancel_wait(USBDriverClientHandle *h);
// Read in completion order. Check byte_length against the returned capacity.
// The slot remains borrowed until release or client close.
IOReturn usb_driver_ring_read_slot(uint8_t *ring_base, uint64_t ring_size,
                                  const USBDriverCompletionRecord *record,
                                  const uint8_t **out_slot_ptr, uint32_t *out_slot_size);
IOReturn usb_driver_ring_release_slot(uint8_t *ring_base, uint64_t ring_size,
                                     const USBDriverCompletionRecord *record);

#ifdef __cplusplus
}
#endif
