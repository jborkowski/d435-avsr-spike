# Stage 01: Shared Contracts, Protocol ABI, and Validation Library

You are implementing Stage `01_contracts_and_protocol` in `/Volumes/T5/wt/usb-driverkit-dext`.

## Ground Rules
- Follow `AGENTS.md` strictly: do NOT add performative labels, banners, comments, or log lines advertising obeyed constraints (e.g., never write "ZERO PYTHON", "ZERO ROOT", "NO MOCKS", "RESTRICTED ONLY POLICY ENFORCED", etc.). Satisfy constraints quietly in architecture and code.
- Stay strictly inside your owned files. Do NOT touch existing repo files (`Sources/`, `Tests/`, `Package.swift`, `README.md`, `AGENTS.md`).
- DriverKit executes with `-fno-exceptions -fno-rtti` and NO standard POSIX filesystem/network/Cocoa/`libusb`. The shared validation library must compile cleanly with BOTH the DriverKit SDK (`arm64-apple-driverkit23.0`) and the macOS host SDK.
- Client access policy decision: **Restricted ONLY**. Host app has `com.apple.developer.driverkit.userclient-access = ["com.d435avsr.usbhost.driver"]`; `.dext` has NO `allow-any-userclient-access`.
- Target device profile: generic, hardware-agnostic USBDriverKit transport core pre-configured for Intel RealSense Depth Camera 435i (`idVendor = 0x8086` / `32902`, `idProduct = 0x0B3A` / `2874`), whole-device `IOUSBHostDevice`, `IOProbeScore = 100000`.

## Owned Files (create ONLY these)
1. `DriverKit/Shared/include/USBDriverConfig.h`
2. `DriverKit/Shared/include/USBDriverProtocol.h`
3. `DriverKit/Shared/include/USBDriverValidation.h`
4. `DriverKit/Shared/src/USBDriverValidation.cpp`

## Requirements
### `USBDriverConfig.h`
- C and C++ compatible header (`#pragma once`).
- Default constants (wrapped cleanly so they can be overridden at compile time via `#ifndef` if targeting another USB device):
  - `kUSBDriverVendorID = 0x8086u` (32902)
  - `kUSBDriverProductID = 0x0B3Au` (2874)
  - `kUSBDriverProbeScore = 100000u`
  - `kUSBDriverHostBundleID = "com.d435avsr.usbhost"`
  - `kUSBDriverDextBundleID = "com.d435avsr.usbhost.driver"`
  - `kUSBDriverServiceClassName = "USBTransportDriver"`
  - `kUSBDriverUserClientClassName = "USBTransportUserClient"`
  - `kUSBDriverProtocolVersion = 4u`
  - Bounds constants for resource safety:
    - `kUSBDriverMaxInterfaces = 16u`
    - `kUSBDriverMaxEndpoints = 32u`
    - `kUSBDriverMaxStreams = 8u`
    - `kUSBDriverMaxControlPayload = 4096u`
    - `kUSBDriverMaxRingSlots = 256u`
    - `kUSBDriverMinRingSlots = 2u`
    - `kUSBDriverMaxSlotSize = 8u * 1024u * 1024u` (8 MiB)
    - `kUSBDriverMaxRingBytes = 64u * 1024u * 1024u` (64 MiB)
    - `kUSBDriverMaxDescriptorDumpBytes = 4096u`
    - `kUSBDriverMaxInFlightTransfers = 16u`

### `USBDriverProtocol.h`
- Must compile cleanly as both C11 (for `USBDriverClient.c`) and C++20 (for `.dext` and `USBDriverValidation.cpp`). Use `#include <stdint.h>` / `#include <stddef.h>` (no C++-only headers in C mode).
- `USBDriverSelector` enum:
  - `kUSBDriverSelOpenSession = 0`
  - `kUSBDriverSelCloseSession = 1`
  - `kUSBDriverSelGetDeviceInfo = 2`
  - `kUSBDriverSelGetDescriptors = 3`
  - `kUSBDriverSelControlTransfer = 4`
  - `kUSBDriverSelConfigureStream = 5`
  - `kUSBDriverSelStartStream = 6`
  - `kUSBDriverSelStopStream = 7`
  - `kUSBDriverSelResetPipe = 8`
  - `kUSBDriverSelGetStats = 9`
  - `kUSBDriverSelRegisterCompletionAction = 10`
  - `kUSBDriverSelReadControlResult = 11`
  - `kUSBDriverSelCancelControlTransfer = 12`
  - `kUSBDriverSelDequeueCompletions = 13`
  - `kUSBDriverSelectorCount = 14`
- `USBDriverMemoryType` enum for `CopyClientMemoryForType` / `IOConnectMapMemory64`:
  - `kUSBDriverMemStreamRingBase = 0x100` (stream `i` uses `kUSBDriverMemStreamRingBase + i`, for `0 <= i < kUSBDriverMaxStreams`)
- `USBDriverStatus` / error codes enum (clean `int32_t` or `uint32_t` constants: `OK`, `InvalidArgument`, `UnsupportedVersion`, `SessionNotOpen`, `SessionAlreadyOwned`, `PermissionDenied`, `OutOfRange`, `Overflow`, `NotConfigured`, `AlreadyRunning`, `NotRunning`, `QueueFull`, `QueueEmpty`).
- `USBDriverTransferType` enum (`Control`, `Isochronous`, `Bulk`, `Interrupt`).
- POD wire structs with explicit padding, fixed-width integers, and `static_assert(sizeof(...))` (C++20) / `_Static_assert` (C11):
  - `USBDriverDeviceInfo`: protocol_version, vendor_id, product_id, bcd_device, device_class, device_subclass, device_protocol, max_packet_size_0, num_configurations, active_configuration, num_interfaces, num_endpoints, session_active, link_speed_bps, reserved.
  - `USBDriverEndpointDescriptorInfo`: interface_number, alternate_setting, endpoint_address, attributes, transfer_type, max_packet_size, interval, reserved.
  - `USBDriverControlResult`: token, status, transferred, data (`kUSBDriverMaxControlPayload`).
  - `USBDriverControlRequest`: protocol_version, bm_request_type, b_request, w_value, w_index, w_length, timeout_ms, flags, data_length, token (OUT payload follows the header; IN payload is returned via `kUSBDriverSelReadControlResult`).
  - `USBDriverStreamConfig`: protocol_version, stream_index, interface_number, alternate_setting, endpoint_address, transfer_type, slot_count, slot_size, max_in_flight, flags, reserved.
  - `USBDriverStreamStats`: stream_index, active, bytes_transferred, frames_completed, frames_dropped, short_packets, stall_recoveries, error_count, last_error_code, last_completion_ns, producer_index, consumer_index, reserved.
  - `USBDriverCompletionRecord`: stream_index, slot_index, byte_length, status, flags, sequence, host_monotonic_ns, reserved.
  - `USBDriverRingHeader`: magic (`0x4434333552494E47ULL`), version, stream_index, slot_count, slot_size, data_offset, total_bytes, producer_index (uint64_t), consumer_index (uint64_t), dropped_count (uint64_t), active (uint32_t), reserved.
- Export `USBDriverMethodSpec` struct (expected scalar/struct input/output counts for every selector, using `0xFFFFFFFF` or `kUSBDriverVarSize` where variable-sized struct input/output is allowed).
- Also define clean C helper functions / inline ABI helpers for `ring_total_bytes`? Better keep validated math in `USBDriverValidation.h/.cpp` and header pure ABI.

### `USBDriverValidation.h` & `USBDriverValidation.cpp`
- Pure C++20, `-fno-exceptions -fno-rtti`, zero OS/IOKit/DriverKit dependencies.
  - Note: in DriverKit C++20, avoid `<iostream>`, `<vector>`, `<string>`, `<stdexcept>`, `<memory>` heap helpers. Use only `<cstdint>`, `<cstddef>`, `<atomic>`, `<cstring>` (verify they exist in DriverKit SDK; if `<atomic>` is unavailable or problematic in DriverKit, use `__atomic_*` compiler builtins wrapped cleanly in inline helpers!).
- Functions/types to implement:
  1. `usb_driver_get_method_spec(uint64_t selector, USBDriverMethodSpec* out_spec)`
  2. `usb_driver_validate_method_call(uint64_t selector, uint32_t scalar_in_count, uint32_t struct_in_size, uint32_t scalar_out_count, uint32_t struct_out_size)`
  3. `usb_driver_validate_protocol_version(uint32_t version)`
  4. `usb_driver_validate_control_request(const USBDriverControlRequest* req, uint32_t total_struct_bytes, bool* out_is_device_to_host)` — validates version, `w_length <= kUSBDriverMaxControlPayload`, for OUT (`!(bm_request_type & 0x80)`): `data_length == w_length` and `total_struct_bytes == sizeof(USBDriverControlRequest) + data_length`; for IN (`bm_request_type & 0x80`): `data_length == 0` and `total_struct_bytes == sizeof(USBDriverControlRequest)`. Validates timeout bounds (e.g. `1..30000 ms`, allowing `0` to mean default). Checks no integer overflow.
  5. `usb_driver_validate_stream_config(const USBDriverStreamConfig* cfg, uint64_t* out_ring_total_bytes)` — validates version, `stream_index < kUSBDriverMaxStreams`, `interface_number < kUSBDriverMaxInterfaces`, valid `transfer_type` (Isochronous/Bulk/Interrupt, NOT Control), non-zero endpoint address with IN/OUT direction check, `slot_count` in `[kUSBDriverMinRingSlots, kUSBDriverMaxRingSlots]` and power-of-two, `slot_size` in `[1, kUSBDriverMaxSlotSize]` aligned (or calculate 64-byte aligned slot stride cleanly with overflow-checked multiplication), `max_in_flight` in `[1, min(kUSBDriverMaxInFlightTransfers, slot_count - 1)]`, total ring bytes (header aligned to 64 bytes + `slot_count * aligned_slot_size`) `<= kUSBDriverMaxRingBytes` with strict overflow checks (`__builtin_mul_overflow`, `__builtin_add_overflow`).
  6. `usb_driver_validate_memory_type(uint64_t mem_type, bool* out_is_data_queue, uint32_t* out_stream_index)`
  7. `usb_driver_align_up_u64(uint64_t value, uint64_t alignment, uint64_t* out_result)` (overflow-safe, power-of-two alignment check).
  8. `USBDriverSessionState` class: exclusive single-owner session ownership state machine with `open(uint64_t owner_id)`, `close(uint64_t owner_id)`, `force_disconnect(uint64_t owner_id)`, `is_owned()`, `owner_id()`, `generation()`, `is_owner(uint64_t owner_id)`. Rejects double-open from another owner, rejects close from non-owner, increments generation on each new session, resets cleanly on `force_disconnect`.
  9. Lock-free SPSC ring-buffer helpers operating directly on `USBDriverRingHeader*` + backing byte buffer:
     - `usb_driver_ring_init(void* buffer, uint64_t buffer_bytes, uint32_t stream_index, uint32_t slot_count, uint32_t slot_size)`
     - `usb_driver_ring_validate_header(const USBDriverRingHeader* hdr, uint64_t buffer_bytes)`
     - `usb_driver_ring_slot_stride(uint32_t slot_size, uint64_t* out_stride)` (64-byte aligned stride, overflow safe)
     - `usb_driver_ring_producer_acquire(USBDriverRingHeader* hdr, void* base, uint64_t buffer_bytes, uint32_t* out_slot_index, uint8_t** out_slot_ptr)`
     - `usb_driver_ring_producer_commit(USBDriverRingHeader* hdr, uint64_t* out_sequence)` (release store on `producer_index`)
     - `usb_driver_ring_producer_record_drop(USBDriverRingHeader* hdr)`
     - `usb_driver_ring_consumer_peek(const USBDriverRingHeader* hdr, const void* base, uint64_t buffer_bytes, uint32_t* out_slot_index, const uint8_t** out_slot_ptr)` (acquire load on `producer_index`)
     - `usb_driver_ring_consumer_release(USBDriverRingHeader* hdr)` (release store on `consumer_index`)
     - `usb_driver_ring_reset(USBDriverRingHeader* hdr)` (resets indices to 0 when stopped)
     - Note: Use `__atomic_load_n` / `__atomic_store_n` / `__atomic_fetch_add` with `__ATOMIC_ACQUIRE`, `__ATOMIC_RELEASE`, `__ATOMIC_RELAXED` so the header compiles cleanly in C++20 on both DriverKit and host macOS with zero STL header dependency.

## Verification Before Finishing
Run both commands and confirm exit code 0 with zero warnings:
```bash
xcrun --sdk driverkit clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror \
  -target arm64-apple-driverkit23.0 \
  -isysroot "$(xcrun --sdk driverkit --show-sdk-path)" \
  -IDriverKit/Shared/include \
  -c DriverKit/Shared/src/USBDriverValidation.cpp -o .tmp/usb_val_dk.o

xcrun --sdk macosx clang++ -std=c++20 -Wall -Wextra -Werror \
  -IDriverKit/Shared/include \
  -c DriverKit/Shared/src/USBDriverValidation.cpp -o .tmp/usb_val_host.o

xcrun --sdk macosx clang -std=c11 -Wall -Wextra -Werror \
  -IDriverKit/Shared/include \
  -x c -fsyntax-only - <<< '#include "USBDriverConfig.h"
#include "USBDriverProtocol.h"
int main(void) { return (int)kUSBDriverSelectorCount; }'
```
Return your structured JSON result matching `stage_result.schema.json`.
