# Stage 02: DriverKit `.dext` Core (`USBTransportDriver`) & `IOUserClient` Bridge

You are implementing Stage `02_dext_core_and_userclient` in `/Volumes/T5/wt/usb-driverkit-dext`.
Stage `01_contracts_and_protocol` is already complete and verified. Read `DriverKit/Shared/include/*.h` and `DriverKit/Shared/src/USBDriverValidation.cpp` before writing code.
NOTE: Stage `03_host_app_and_client_sdk` is running in parallel — touch ONLY your owned files below.

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines advertising obeyed constraints.
- DriverKit executes in the isolated `_driverkit` user-space sandbox with DriverKit SDK only: NO Swift, NO Cocoa, NO POSIX filesystem/network, NO `libusb`, NO C++ exceptions (`-fno-exceptions`), NO RTTI (`-fno-rtti`).
- **Restricted client access policy ONLY:** Do NOT add `com.apple.developer.driverkit.allow-any-userclient-access` anywhere.
- Never block the default dispatch queue; execute async USB I/O on dedicated `IODispatchQueue`s using `OSAction` completion handlers.
- Inspect the actual `DriverKit 27.3` SDK headers at `/Applications/Xcode.app/Contents/Developer/Platforms/DriverKit.platform/Developer/SDKs/DriverKit27.3.sdk/System/DriverKit/System/Library/Frameworks/{DriverKit,USBDriverKit}.framework/Headers/` whenever you need exact method signatures, enums, or struct names. Do NOT guess DriverKit APIs!

## Owned Files (create ONLY these)
1. `DriverKit/Dext/USBTransportDriver.iig`
2. `DriverKit/Dext/USBTransportDriver.cpp`
3. `DriverKit/Dext/USBTransportUserClient.iig`
4. `DriverKit/Dext/USBTransportUserClient.cpp`
5. `DriverKit/Dext/Info.plist`
6. `DriverKit/Dext/USBTransportDriver.entitlements`

## Technical Requirements

### `USBTransportDriver` (`IOService` subclass)
- `IVars` struct holding:
  - `IOUSBHostDevice* device`
  - `IODispatchQueue* ioQueue` (dedicated queue for async USB transfers)
  - `IOLock* stateLock` (or `IODispatchQueue`-serialized state; verify whether `IOLock` exists in DriverKit 27.3 — note DriverKit typically uses `IODispatchQueue` serialization or `IOLock` if present; check SDK headers and use the idiomatic DriverKit mechanism!)
  - Interface handles (`IOUSBHostInterface* interfaces[kUSBDriverMaxInterfaces]`), interface count, active configuration value
  - Endpoint descriptor cache (`USBDriverEndpointDescriptorInfo endpoints[kUSBDriverMaxEndpoints]`), endpoint count
  - Per-stream state (`USBTransportStream` array of `kUSBDriverMaxStreams`):
    - `IOUSBHostInterface* iface`, `IOUSBHostPipe* pipe`, `USBDriverStreamConfig config`, `USBDriverStreamStats stats`
    - `IOBufferMemoryDescriptor* ringMemory` (shared zero-copy ring buffer mapped to user-space via `CopyClientMemoryForType`)
    - Mapped virtual address pointer + byte size (from `IOMemoryMap` or `IOBufferMemoryDescriptor::GetAddressRange` — check DriverKit 27.3 header!)
    - Per-flight transfer descriptors (`IOBufferMemoryDescriptor* bounce/dma` or direct slot sub-memory via `IOMemoryDescriptor` / `IOBufferMemoryDescriptor` slice, plus `OSAction* completionAction`)
    - In-flight counter, `running`, `configured`, `stopping`, `suspended` flags
  - Session ownership (`USBDriverSessionState session`)
  - Active `IOUserClient* activeClient` (non-retaining or carefully managed to break retain cycles)
  - Power state tracking (`bool poweredOn`, `bool terminating`)
  - Callback/notification hook to deliver `USBDriverCompletionRecord` to active user client (`USBTransportUserClient::EmitCompletion`)
- Lifecycle:
  - `init()` allocates `ivars` cleanly with `IONewZero` and initializes defaults.
  - `free()` releases `ivars` with `IOSafeDeleteNULL`.
  - `Start(IOService *provider)`:
    1. Call `Start(provider, SUPERDISPATCH)`.
    2. Cast provider with `OSDynamicCast(IOUSBHostDevice, provider)`.
    3. Create dedicated `IODispatchQueue` (`IODispatchQueue::Create("USBTransportIOQueue", 0, 0, &ivars->ioQueue)`).
    4. Open `IOUSBHostDevice` (`device->Open(this, 0, 0)`).
    5. Query device/configuration descriptors (`CopyDeviceDescriptor()`, `CopyConfigurationDescriptor(0)`), parse active config & endpoint descriptors using `AppleUSBDescriptorParsing.h` helpers (check SDK header!), select configuration if needed (`SetConfiguration`).
    6. Iterate interfaces via `CreateInterfaceIterator` / `CopyInterface`, open interfaces cleanly (respecting failure cleanup), cache descriptors.
    7. Call `RegisterService()` on success.
    8. On any error, clean up everything opened and return error code.
  - `Stop(IOService *provider)`:
    1. Mark `terminating = true`.
    2. Stop/abort all active streams (`StopAllStreams()`), abort pipes, wait/drain safely without blocking default queue dangerously.
    3. Release all stream `IOBufferMemoryDescriptor`s, `IOMemoryMap`s, `OSAction`s, `IOUSBHostPipe`s, and close/release all `IOUSBHostInterface`s.
    4. Close & release `device`.
    5. Release `ioQueue`.
    6. Call `Stop(provider, SUPERDISPATCH)`.
  - `NewUserClient(uint32_t type, IOUserClient **userClient)`:
    - Verify `type == 0` (or expected client type), create via `Create(this, "UserClientProperties", &client)` (using `Info.plist` `IOUserClientClass`), cast to `IOUserClient*`, return cleanly.
  - `SetPowerState(uint32_t powerFlags)` (if `IOService::SetPowerState` exists in DriverKit 27.3; check `IOService.iig`):
    - On sleep (power off flags): quiesce active streams (abort pipes, mark `suspended = true`, remember which streams were active).
    - On wake (power on flags): clear `suspended`, re-submit async I/O for streams that were previously active (only if session is still open and not terminating).
- USB Operations (serialized safely):
  - `AcquireSession(uint64_t ownerId)` / `ReleaseSession(uint64_t ownerId)` / `ForceReleaseSession(uint64_t ownerId)` (stops & resets streams on disconnect/kill -9 so device is never left wedged).
  - `GetDeviceInfo(USBDriverDeviceInfo* outInfo)`
  - `GetDescriptors(uint8_t* outBuf, uint32_t capacity, uint32_t* outBytesWritten)` (returns array of `USBDriverEndpointDescriptorInfo` safely bounds-checked)
  - `SubmitControlTransfer(const USBDriverControlRequest* req, const uint8_t* outPayload, uint32_t outPayloadLen, uint8_t* inPayload, uint32_t inPayloadCap, uint32_t* outBytesTransferred)` via `device->DeviceRequest(...)` (EP0). Check exact `IOUSBHostDevice::DeviceRequest` signature in DriverKit 27.3!
  - `ConfigureStream(const USBDriverStreamConfig* cfg)`:
    - Validate via `usb_driver_validate_stream_config`.
    - Select alternate setting on the interface if needed, acquire `IOUSBHostPipe` via `CopyPipe`.
    - Allocate `IOBufferMemoryDescriptor` for the shared zero-copy ring buffer (`kIOMemoryDirectionInOut`, size = `ringTotalBytes`, page-aligned) and initialize header with `usb_driver_ring_init`.
    - Allocate per-flight DMA buffers (`IOBufferMemoryDescriptor`) and `OSAction` completion handler targeting `StreamIOComplete`.
  - `StartStream(uint32_t streamIndex)`:
    - Acquire ring slots and submit up to `max_in_flight` non-blocking `pipe->AsyncIO(...)` requests on `ioQueue`.
    - Handle `IOUSBHostPipe::AsyncIO` for IN (and OUT if applicable; check `IOUSBHostPipe.iig`!).
  - `StreamIOComplete(OSAction *action, IOReturn status, uint32_t actualByteCount, uint64_t completionTimestamp)` (`TYPE(IOUSBHostPipe::CompleteAsyncIO)`):
    - Check exact signature in `IOUSBHostPipe.iig`!
    - Decrement in-flight count.
    - If `status == kIOReturnAborted` or stream is stopping/terminating/suspended, do not resubmit; update stats cleanly.
    - On stall (`kIOUSBPipeStalled` or `kIOReturnStalled` — check exact error constant in SDK headers): increment `stall_recoveries`, call `pipe->ClearStall(true)` (with `withForce = true` if available), and resubmit if still running.
    - On success (or short packet): copy/finalize data into ring buffer slot (or commit already-written slot), commit via `usb_driver_ring_producer_commit`, compute monotonic host timestamp (check `DriverKit/IOLib.h` / `mach_continuous_time` / `clock_gettime_nsec_np`), emit `USBDriverCompletionRecord` through `activeClient->EmitCompletion(...)`. Note: if ring is full, call `usb_driver_ring_producer_record_drop` and increment `frames_dropped`.
    - Resubmit next `AsyncIO` while `running && !stopping && !suspended && !terminating`.
  - `StopStream(uint32_t streamIndex)`: mark stopping, abort pipe (`IOUSBHostPipe::Abort`), mark stopped, reset ring when idle.
  - `ResetPipe(uint32_t streamIndex)`: validate, call `pipe->Abort` and `pipe->ClearStall`, increment `stall_recoveries`.
  - `GetStreamStats(uint32_t streamIndex, USBDriverStreamStats* outStats)`.
  - `CopyStreamRingMemory(uint32_t streamIndex, IOMemoryDescriptor **memory)`: validate index & configured, retain & return `ringMemory`.

### `USBTransportUserClient` (`IOUserClient` subclass)
- `IVars`: `USBTransportDriver* driver`, `IODispatchQueue* queue`, `IODataQueueDispatchSource* dataQueue`, `uint64_t ownerId`, `bool started`.
- `Start(IOService *provider)`:
  - Cast provider to `USBTransportDriver*`.
  - Create dedicated `IODispatchQueue` and `IODataQueueDispatchSource::Create(queueByteCount, queue, &dataQueue)` (e.g. 64 KiB).
  - Generate unique non-zero `ownerId` (e.g. atomic incrementing counter).
  - Register with `driver->AttachClient(this)`.
- `Stop(IOService *provider)`:
  - Immediately call `driver->ForceReleaseSession(ownerId)` and `driver->DetachClient(this)` so `kill -9` or abrupt disconnect stops all active streams and frees buffers cleanly!
  - Release `dataQueue`, `queue`, `driver`.
  - Call `Stop(provider, SUPERDISPATCH)`.
- `ExternalMethod(uint64_t selector, IOUserClientMethodArguments *arguments, const IOUserClientMethodDispatch *dispatch, OSObject *target, void *reference)`:
  - Define static `sMethodDispatch[kUSBDriverSelectorCount]` matching `usb_driver_get_method_spec` or use `ExternalMethod` with explicit validation via `usb_driver_validate_method_call` + `sMethodDispatch`.
  - Check EVERY argument pointer, `structureInput`/`structureInputDescriptor`, `structureOutput`/`structureOutputDescriptor`, scalar counts, and byte sizes as untrusted input. Reject malformed calls immediately with `kIOReturnBadArgument` / `kIOReturnUnsupported` / `kIOReturnNotPermitted`.
  - Enforce session ownership: only `OpenSession` and `GetDeviceInfo` (and `GetDescriptors`) may execute before `OpenSession`; mutating selectors (`ControlTransfer`, `ConfigureStream`, `StartStream`, `StopStream`, `ResetPipe`, `CloseSession`) require this client to own the session (`driver->IsSessionOwner(ownerId)`).
- `CopyClientMemoryForType(uint64_t type, uint64_t *options, IOMemoryDescriptor **memory)`:
  - Validate via `usb_driver_validate_memory_type` (protocol v4 exposes payload rings only).
  - If stream ring (`kUSBDriverMemStreamRingBase + idx`): verify session ownership (or cached connection-scoped descriptor for unmap), call `driver->CopyStreamRingMemory(idx, memory)` with proper retain semantics (`retain()` before assigning `*memory`).
  - Keep `IODataQueueDispatchSource` internal to `USBTransportUserClient`: enqueue transactionally with ring commit, dequeue batches via `kUSBDriverSelDequeueCompletions`, and wake clients with `IOUserClient::AsyncCompletion` registered via `kUSBDriverSelRegisterCompletionAction`.
  - Set `*options = 0` (or `kIOUserClientMemoryReadOnly` if read-only mapping is used).
- `EmitCompletion(const USBDriverCompletionRecord* record)` (`LOCALONLY`):
  - Enqueue into `dataQueue->Enqueue(sizeof(*record), ^(void *data, size_t dataSize) { ... })` safely when `dataQueue != nullptr` and `started`.

### `DriverKit/Dext/Info.plist`
- Valid XML plist containing:
  - `CFBundleIdentifier`: `com.d435avsr.usbhost.driver`
  - `CFBundleExecutable`: `com.d435avsr.usbhost.driver`
  - `CFBundleName`: `USBTransportDriver`
  - `CFBundlePackageType`: `DEXT`
  - `CFBundleShortVersionString`: `1.0`
  - `CFBundleVersion`: `1`
  - `CFBundleDevelopmentRegion`: `en`
  - `CFBundleInfoDictionaryVersion`: `6.0`
  - `CFBundleSupportedPlatforms`: `["DriverKit"]`
  - `OSBundleUsageDescription`: `Provides user-space USB transport access for the configured USB device.`
  - `IOKitPersonalities`:
    - `D435iUSBTransport`:
      - `CFBundleIdentifier`: `com.d435avsr.usbhost.driver`
      - `IOClass`: `IOUserService`
      - `IOProviderClass`: `IOUSBHostDevice`
      - `IOUserClass`: `USBTransportDriver`
      - `IOUserServerName`: `com.d435avsr.usbhost.driver`
      - `IOUserClientClass`: `USBTransportUserClient`
      - `idVendor`: `<integer>32902</integer>` (0x8086)
      - `idProduct`: `<integer>2874</integer>` (0x0B3A)
      - `IOProbeScore`: `<integer>100000</integer>`
      - `IOUserServerOneProcess`: `<true/>`
  - Note: Check `UserClientProperties` sub-dictionary if DriverKit requires it for `Create(this, "UserClientProperties", ...)`, e.g.:
    ```xml
    <key>UserClientProperties</key>
    <dict>
        <key>IOClass</key>
        <string>IOUserUserClient</string>
        <key>IOUserClass</key>
        <string>USBTransportUserClient</string>
    </dict>
    ```

### `DriverKit/Dext/USBTransportDriver.entitlements`
- Valid XML plist with:
  - `com.apple.developer.driverkit` = `true`
  - `com.apple.developer.driverkit.transport.usb` = array containing dict `{ idVendor: 32902, idProduct: 2874 }`
- Strictly NO `com.apple.developer.driverkit.allow-any-userclient-access`.

## Verification Before Finishing
Verify `iig` generation, DriverKit `arm64` compilation, DriverKit linking, `plutil -lint`, and `otool -L` linkage:
```bash
set -euo pipefail
mkdir -p .tmp/dext_check
DK_SDK="$(xcrun --sdk driverkit --show-sdk-path)"
DK_FW="$DK_SDK/System/DriverKit/System/Library/Frameworks"
COMMON_FLAGS=(-D__IIG=1 -x c++ -std=c++20 -isysroot "$DK_SDK" -iframework "$DK_FW" -IDriverKit/Shared/include -IDriverKit/Dext -I.tmp/dext_check)
xcrun --sdk driverkit iig --def DriverKit/Dext/USBTransportDriver.iig --header .tmp/dext_check/USBTransportDriver.h --impl .tmp/dext_check/USBTransportDriver.iig.cpp --deployment-target 23.0 -- "${COMMON_FLAGS[@]}"
xcrun --sdk driverkit iig --def DriverKit/Dext/USBTransportUserClient.iig --header .tmp/dext_check/USBTransportUserClient.h --impl .tmp/dext_check/USBTransportUserClient.iig.cpp --deployment-target 23.0 -- "${COMMON_FLAGS[@]}"
for src in \
  DriverKit/Shared/src/USBDriverValidation.cpp \
  .tmp/dext_check/USBTransportDriver.iig.cpp \
  .tmp/dext_check/USBTransportUserClient.iig.cpp \
  DriverKit/Dext/USBTransportDriver.cpp \
  DriverKit/Dext/USBTransportUserClient.cpp; do
  obj=".tmp/dext_check/$(basename "$src").o"
  xcrun --sdk driverkit clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra \
    -target arm64-apple-driverkit23.0 -isysroot "$DK_SDK" -iframework "$DK_FW" \
    -IDriverKit/Shared/include -IDriverKit/Dext -I.tmp/dext_check \
    -c "$src" -o "$obj"
done
xcrun --sdk driverkit clang++ -target arm64-apple-driverkit23.0 -isysroot "$DK_SDK" \
  -F"$DK_FW" -framework DriverKit -framework USBDriverKit \
  .tmp/dext_check/*.o -o .tmp/dext_check/com.d435avsr.usbhost.driver
otool -L .tmp/dext_check/com.d435avsr.usbhost.driver
plutil -lint DriverKit/Dext/Info.plist DriverKit/Dext/USBTransportDriver.entitlements
```
Return your structured JSON result matching `stage_result.schema.json`.
