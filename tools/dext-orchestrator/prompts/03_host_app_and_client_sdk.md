# Stage 03: Unprivileged Client SDK (C + Swift) & Host App Wrapper (`OSSystemExtensionManager`)

You are implementing Stage `03_host_app_and_client_sdk` in `/Volumes/T5/wt/usb-driverkit-dext`.
Stage `01_contracts_and_protocol` is already complete and verified. Read `DriverKit/Shared/include/USBDriverConfig.h` and `DriverKit/Shared/include/USBDriverProtocol.h` before writing code.
NOTE: Stage `02_dext_core_and_userclient` is running in parallel — touch ONLY your owned files below.

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines advertising obeyed constraints.
- Client SDK links ONLY `IOKit.framework` and `CoreFoundation.framework` (no `sudo`, no `libusb`, no Cocoa/AppKit inside the SDK).
- Restricted client access policy: Host App entitlements declare `com.apple.developer.system-extension.install = true` and `com.apple.developer.driverkit.userclient-access = ["com.d435avsr.usbhost.driver"]`.

## Owned Files (create ONLY these)
1. `DriverKit/ClientSDK/C/include/USBDriverClient.h`
2. `DriverKit/ClientSDK/C/src/USBDriverClient.c`
3. `DriverKit/ClientSDK/Swift/USBDriverClientSwift.swift`
4. `DriverKit/HostApp/SystemExtensionController.swift`
5. `DriverKit/HostApp/main.swift`
6. `DriverKit/HostApp/Info.plist`
7. `DriverKit/HostApp/HostApp.entitlements`

## Technical Requirements

### C Client SDK (`USBDriverClient.h` / `USBDriverClient.c`)
- Clean C11 API (`-Wall -Wextra -Werror` clean) wrapping IOKit calls over `USBDriverProtocol.h`:
  - Opaque handles: `USBDriverClientHandle`, `USBDriverHotplugHandle`.
  - Discovery & Hot-Plug:
    - `usb_driver_find_service(const char* service_class_name, io_service_t* out_service)`
    - `usb_driver_hotplug_start(const char* service_class_name, USBDriverHotplugCallback cb, void* user_ctx, USBDriverHotplugHandle** out_handle)` using `IONotificationPortCreate`, `IONotificationPortSetDispatchQueue`, `IOServiceAddMatchingNotification` for `kIOMatchedNotification` & `kIOTerminatedNotification` (draining initial iterators properly!).
    - `usb_driver_hotplug_stop(USBDriverHotplugHandle* handle)`
  - Session lifecycle:
    - `usb_driver_client_open(io_service_t service, USBDriverClientHandle** out_handle)` — calls `IOServiceOpen(service, mach_task_self(), 0, &conn)` and `kUSBDriverSelOpenSession`.
    - `usb_driver_client_open_default(USBDriverClientHandle** out_handle)` — finds `kUSBDriverServiceClassName` and opens.
    - `usb_driver_client_close(USBDriverClientHandle* handle)` — unmaps any mapped memory regions, sends `kUSBDriverSelCloseSession`, calls `IOServiceClose`.
  - Control Plane RPC (`IOConnectCallMethod` / `IOConnectCallStructMethod`):
    - `usb_driver_get_device_info(h, USBDriverDeviceInfo* out_info)`
    - `usb_driver_get_descriptors(h, USBDriverEndpointDescriptorInfo* out_eps, uint32_t max_eps, uint32_t* out_count)`
    - `usb_driver_control_transfer(h, const USBDriverControlRequest* req, const uint8_t* tx_data, uint32_t tx_len, uint8_t* rx_data, uint32_t rx_cap, uint32_t* out_transferred)`
    - `usb_driver_configure_stream(h, const USBDriverStreamConfig* cfg)`
    - `usb_driver_start_stream(h, uint32_t stream_index)`
    - `usb_driver_stop_stream(h, uint32_t stream_index)`
    - `usb_driver_reset_pipe(h, uint32_t stream_index)`
    - `usb_driver_get_stats(h, uint32_t stream_index, USBDriverStreamStats* out_stats)`
  - Zero-Copy Data Plane (`IOConnectMapMemory64` + Protocol v4 batch completion RPC):
    - `usb_driver_map_stream_ring(h, uint32_t stream_index, uint8_t** out_base, uint64_t* out_size)` (type `kUSBDriverMemStreamRingBase + stream_index`)
    - `usb_driver_unmap_stream_ring(h, uint32_t stream_index)` (rejects while a slot is borrowed)
    - Register a Mach wakeup port via `IOConnectCallAsyncScalarMethod` (`kUSBDriverSelRegisterCompletionAction` -> `IOUserClient::AsyncCompletion`) and wait on `mach_msg` when idle.
    - `usb_driver_dequeue_completion(h, USBDriverCompletionRecord* out_record, uint32_t timeout_ms)` drains validated completion batches through `kUSBDriverSelDequeueCompletions` with an internal cursor (never busy-spinning and never reinterpreting DriverKit's internal queue layout).
    - `usb_driver_ring_read_slot(const uint8_t* ring_base, uint64_t ring_size, uint32_t slot_index, const uint8_t** out_slot_ptr, uint32_t* out_slot_size)` + `usb_driver_ring_release_slot(uint8_t* ring_base, uint64_t ring_size)` using `__atomic_load_n`/`__atomic_store_n` with acquire/release semantics matching `USBDriverRingHeader`.
- Check macOS SDK `IOKit/IOKitLib.h` signatures carefully; never assume deprecated APIs. Note `kIOMainPortDefault` (macOS 12+).

### Swift Client SDK (`USBDriverClientSwift.swift`)
- Clean, idiomatic Swift 6 / macOS 14+ wrapper over `USBDriverClient.h` (no raw IOKit selectors leaked to callers):
  - `USBDriverError` enum implementing `Error` and `LocalizedError`
  - `USBDriverFrameView` (struct holding `streamIndex`, `slotIndex`, `byteLength`, `status`, `flags`, `sequence`, `hostMonotonicNs`, pointer/data copy helper)
  - `USBDriverHotplugMonitor` (arrival/removal closures)
  - `USBDriverClient` (device info, descriptors, control transfer, configure/start/stop/reset stream, stats, ring mapping, completion dequeue)
  - `USBDriverStreamSession` (RAII-style stream lifecycle helper)

### Host App (`SystemExtensionController.swift` & `main.swift`)
- `SystemExtensionController`: `NSObject, OSSystemExtensionRequestDelegate` implementing:
  - `activate()` -> `OSSystemExtensionManager.shared.submitRequest(OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: kDextBundleID, queue: .main))`
  - `deactivate()` -> `OSSystemExtensionManager.shared.submitRequest(OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: kDextBundleID, queue: .main))`
  - `request(_:actionForReplacingExtension:withExtension:)` -> `.replace`
  - `requestNeedsUserApproval(_:)` -> logs/reports clearly to open **System Settings -> Privacy & Security -> Driver Extensions**
  - `request(_:didFinishWithResult:)` -> reports `.completed` / `.willCompleteAfterReboot`
  - `request(_:didFailWithError:)` -> logs error code/domain & exits cleanly in CLI mode
- `main.swift`:
  - Supports flags:
    - `--activate` (submit activation request and run RunLoop until callback finishes)
    - `--deactivate` (submit deactivation request and run RunLoop until callback finishes)
    - `--status` (print bundle path, `/Applications` install check, and current `OSSystemExtensionManager` / extension bundle info)
    - `--smoke-test` (connects via `USBDriverClient`, queries `GetDeviceInfo` & `GetDescriptors`, runs a safe read-only standard EP0 `GET_DESCRIPTOR` or `GET_STATUS` control request)
    - `--resilience-stream [--seconds N] [--interface I] [--endpoint E]` (streams into zero-copy ring buffer, validates sequence monotonicity and reports throughput/drops; suitable for `kill -9` and hot-unplug testing)
    - No flags: runs a lightweight AppKit status app (`NSApplication`) with menu bar controls (Activate Extension, Deactivate Extension, Device Info, Quit) so launching `/Applications/USBDriverHost.app` works directly as a GUI host app too.

### `DriverKit/HostApp/Info.plist`
- Valid XML plist:
  - `CFBundleIdentifier`: `com.d435avsr.usbhost`
  - `CFBundleExecutable`: `USBDriverHost`
  - `CFBundleName`: `USBDriverHost`
  - `CFBundlePackageType`: `APPL`
  - `CFBundleShortVersionString`: `1.0`
  - `CFBundleVersion`: `1`
  - `LSMinimumSystemVersion`: `14.0`
  - `NSSystemExtensionUsageDescription`: `Installs and manages the USBDriverKit driver extension for the configured USB device.`

### `DriverKit/HostApp/HostApp.entitlements`
- Valid XML plist:
  - `com.apple.developer.system-extension.install` = `true`
  - `com.apple.developer.driverkit.userclient-access` = `["com.d435avsr.usbhost.driver"]`

## Verification Before Finishing
Run and confirm exit code 0:
```bash
set -euo pipefail
mkdir -p .tmp/host_check
xcrun --sdk macosx clang -std=c11 -Wall -Wextra -Werror \
  -IDriverKit/Shared/include -IDriverKit/ClientSDK/C/include \
  -c DriverKit/ClientSDK/C/src/USBDriverClient.c -o .tmp/host_check/USBDriverClient.o
xcrun --sdk macosx swiftc -target arm64-apple-macos14.0 \
  -import-objc-header DriverKit/ClientSDK/C/include/USBDriverClient.h \
  -I DriverKit/Shared/include \
  -framework IOKit -framework CoreFoundation -framework SystemExtensions -framework AppKit \
  .tmp/host_check/USBDriverClient.o \
  DriverKit/ClientSDK/Swift/USBDriverClientSwift.swift \
  DriverKit/HostApp/SystemExtensionController.swift \
  DriverKit/HostApp/main.swift \
  -o .tmp/host_check/USBDriverHost
plutil -lint DriverKit/HostApp/Info.plist DriverKit/HostApp/HostApp.entitlements
```
Return your structured JSON result matching `stage_result.schema.json`.
