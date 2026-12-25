# Stage 06c: Targeted Remediation (Review Pass 2 Issues #1–#11)

You are performing a focused remediation pass inside `/Volumes/T5/wt/usb-driverkit-dext` to fix ALL 11 remaining blocking issues identified in Stage 06 review pass 2 (`tools/dext-orchestrator/logs/06_final_review_and_audit.attempt1.last.json` / `state.json`).

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines advertising obeyed constraints.
- Restricted client access policy ONLY: NEVER add `com.apple.developer.driverkit.allow-any-userclient-access` anywhere.
- NO tautological, low-signal, or filler tests. Every new assertion/test must be capable of catching a real bug.
- Inspect the actual `DriverKit 27.3` SDK headers (`/Applications/Xcode.app/Contents/Developer/Platforms/DriverKit.platform/Developer/SDKs/DriverKit27.3.sdk/System/DriverKit/System/Library/Frameworks/{DriverKit,USBDriverKit}.framework/Headers/`) and macOS SDK headers (`IOKit/IODataQueueClient.h`, `IOKit/IOKitLib.h`) before writing API calls.
- Stay inside `DriverKit/` (do not modify `tools/dext-orchestrator/`, `Sources/`, `Tests/`, or `Package.swift`).

## Required Fixes

### #1 [high] Restore DriverKit `IODataQueueDispatchSource` + `IOUserClient::AsyncCompletion` with Transactional Publication
- Remove the custom writable `USBDriverCompletionQueue` from `USBTransportUserClient` and `USBDriverClient.c`.
- In `USBDriverProtocol.h`:
  - Add selector `kUSBDriverSelRegisterCompletionAction` (update `kUSBDriverSelectorCount` and `USBDriverValidation.cpp` method spec table + validation).
  - Add completion flags (e.g., `kUSBDriverCompletionFlagTerminalError`, `kUSBDriverCompletionFlagStreamStopped`) and any needed EP0 cancel selector (see #8).
- In `USBTransportUserClient` (`.iig` / `.cpp`):
  - Own an `IODataQueueDispatchSource* dataQueue` created via `IODataQueueDispatchSource::Create(queueByteCount, queue, &dataQueue)` and enabled via `SetEnable(true)`; disable/cancel and release in `Stop()`.
  - Expose it in `CopyClientMemoryForType(kUSBDriverMemDataQueue, options, memory)` via `dataQueue->CopyMemory(memory)` (cached per connection for unmap safety — see #5).
  - Support `IOConnectCallAsyncScalarMethod` on `kUSBDriverSelRegisterCompletionAction`: retain `arguments->completion` (`OSAction*` typed `IOUserClient::AsyncCompletion`), releasing any prior action, and clearing/releasing it in `CloseSession()`/`Stop()`.
  - **Transactional publication:** Change `EmitCompletion` to accept a commit callback (or execute `usb_driver_ring_producer_commit` inside `dataQueue->Enqueue(sizeof(USBDriverCompletionRecord), ^(void *data, size_t dataSize) { ... })`). Because `IODataQueueDispatchSource::Enqueue` only invokes the callback when queue space is guaranteed and before advancing the tail pointer:
    - The ring slot becomes visible to the consumer BEFORE the `IODataQueue` record appears.
    - If `Enqueue` returns `kIOReturnOverrun` (queue full), the callback does NOT run and `producer_commit` is NOT called (record a drop instead).
    - After `Enqueue` returns `kIOReturnSuccess`, invoke `this->AsyncCompletion(completionAction, kIOReturnSuccess, ...)` (when registered) to wake any waiting user-space consumer via Mach IPC.
- In `USBDriverClient.c`:
  - Map `kUSBDriverMemDataQueue` with `IOConnectMapMemory64` as `IODataQueueMemory*`.
  - Consume entries using `<IOKit/IODataQueueClient.h>` (`IODataQueuePeek` / `IODataQueueDequeue`).
  - Allocate a Mach receive port, register it with `IOConnectCallAsyncScalarMethod(conn, kUSBDriverSelRegisterCompletionAction, wakePort, asyncRef, kOSAsyncRef64Count, ...)`, and wait with `mach_msg(..., MACH_RCV_MSG | MACH_RCV_TIMEOUT, ...)` when the queue is empty (no busy-polling, no `IOConnectSetNotificationPort`). Drain the queue after wake-up and validate generation/sequence numbers cleanly.

### #2 [high] Move Blocking USB Initialization off Default `Start()` Queue (`USBTransportDriver.cpp`)
- Move synchronous USB probing, `SetConfiguration`, and interface opening off the default `Start()` dispatch queue onto `USBTransportIOQueue` (via `DispatchAsync`).
- Call `RegisterService()` ONLY after async initialization succeeds.
- On initialization failure, roll back opened resources cleanly and call `Terminate(0)` if the service cannot recover.
- Handle `Stop()` safely if called while async initialization is still in flight.

### #3 [high] Teardown Failure Handling & Power-Management Handshake (`USBTransportDriver.cpp`)
- Track abort and provider `Close` errors explicitly; do NOT silently discard them or permanently wedge a registered service rejecting every subsequent session.
- Establish provider quiescence before retiring resources; on unrecoverable abort/close failure, call `Terminate(0)` so the service is torn down / rematched cleanly.
- Ensure `SetPowerState(uint32_t powerFlags)` ALWAYS completes the superclass handshake (`SetPowerState(powerFlags, SUPERDISPATCH)`) on every exit path.
- Add unit tests for failed abort/close state transitions if modeled in `USBDriverValidation` (or clean helper state machine).

### #4 [high] Observable Terminal Stream Failure & Consumer Wakeup (`USBDriverProtocol.h`, `USBTransportDriver.cpp`, `USBDriverClient.c`)
- Whenever a stream terminates due to async error, abort, resubmission failure, or failed wake recovery, emit a terminal `USBDriverCompletionRecord` (with `kUSBDriverCompletionFlagTerminalError` / `kUSBDriverCompletionFlagStreamStopped`, status code, stream index, generation) and wake consumers via `AsyncCompletion`.
- Make `usb_driver_dequeue_completion` surface the terminal failure immediately when no active stream can deliver further records, instead of polling forever.
- Add regression test coverage for abort, resubmission failure, and failed wake recovery terminal-completion handling.

### #5 [high] Exported Memory Descriptor Lifetime Across `CloseSession()` → `IOConnectUnmapMemory64` (`USBTransportUserClient.cpp`)
- Maintain a per-connection exported descriptor map in `USBTransportUserClient` (keyed by memory `type`, retained on first export) so `CopyClientMemoryForType` still returns the exact originating `IOMemoryDescriptor*` during `IOConnectUnmapMemory64` even after `CloseSession()` cleared session ownership.
- Ensure a client cannot map descriptors belonging to a subsequent session.
- Release all cached descriptors in `USBTransportUserClient::Stop()`.

### #6 [high] Ring-Buffer Borrow / Unmap Contract (`USBDriverClient.h`, `USBDriverClient.c`)
- Reject `usb_driver_unmap_stream_ring` with busy status (`kUSBDriverStatusBusy` / `kIOReturnBusy`) while a slot is currently borrowed; document this exact contract in `USBDriverClient.h`.
- Safely release any active borrow during `usb_driver_client_close`.
- Add a regression test verifying: borrow → unmap rejected (busy) → release → unmap succeeds → remap → stop succeeds.

### #7 [high] Prevent Completion Loss on Transient Map/Borrow Failure (`USBDriverClientSwift.swift`, `USBDriverClient.c`)
- Preserve a peeked/dequeued completion record until its ring slot is successfully mapped and borrowed so a transient mapping/borrow failure does NOT lose the completion or desync sequence numbers.
- Retire the affected stream explicitly only on unrecoverable errors.
- Add a regression test verifying a transient mapping failure followed by a successful subsequent dequeue preserves the completion and sequence order.

### #8 [medium] EP0 Control Transfer Timeout Recovery (`USBDriverProtocol.h`, `USBTransportDriver.cpp`, `USBDriverClient.c`)
- Add cancellation/drain semantics and request token/generation tracking for EP0 control transfers (`kUSBDriverSelCancelControlTransfer` or token-tagged cancel/completion) so when `usb_driver_control_transfer` hits `kIOReturnTimeout`, the outstanding request is cancelled/drained and late completions cannot collide with or stall subsequent EP0 transfers indefinitely.
- Add a regression test covering delayed completion followed by a fresh EP0 request.

### #9 [high] Production Provisioning & Certificate Authorization Validation (`DriverKit/scripts/build_bundle.sh`)
- In `SIGNING_MODE=developer-id`:
  - Verify the selected signing identity is a valid, non-expired `Developer ID Application` certificate and extract its SHA-256 fingerprint and Team ID.
  - Decode both `DEXT_PROFILE` and `HOST_PROFILE` with `security cms -D -i`.
  - Verify neither profile is expired, both match the signing certificate's Team ID, and both contain the signing certificate's SHA-256 in `DeveloperCertificates`.
  - Verify `DEXT_PROFILE` authorizes `com.apple.developer.driverkit = true` and `com.apple.developer.driverkit.transport.usb` covering `idVendor = 32902` / `idProduct = 2874` (and does NOT authorize `allow-any-userclient-access`).
  - Verify `HOST_PROFILE` authorizes `com.apple.developer.system-extension.install = true` and `com.apple.developer.driverkit.userclient-access` containing `com.d435avsr.usbhost.driver`.
- Put the provisioning validation in a testable function/script (or flag) and add negative tests in `DriverKit/Tests/test_provisioning_validation.sh` (using temporary synthetic test certs/plists — never weaken production validation!).

### #10 [medium] Sleep-Resume Progress Accounting (`DriverKit/Tests/hardware_acceptance_suite.sh`)
- Initialize previous counters from the last pre-sleep baseline report and require two strictly advancing post-wake intervals after that baseline.
- Add automated regression tests (e.g., `DriverKit/Tests/test_sleep_progress.sh` or `--self-test` mode) covering: stationary (`2, 2, 2`), partially advancing (`2, 2, 3` — must FAIL), and fully advancing (`2, 3, 4` — must PASS) against baseline `1`.

### #11 [medium] Remove Tautological Assertion (`DriverKit/Tests/ProtocolAndValidationTests.cpp`)
- Remove the tautological assertion around lines 314–316 (where `tail` and `head` are assigned and compared against themselves) and replace it with an observable production API capacity check.

## Verification Before Finishing
Run ALL of these and confirm exit code 0:
1. Stage 01 dual-SDK compile check (`driverkit` + `macosx` + `c11`).
2. Stage 02 `iig` (with `-D__IIG=1`, NO `-target`) + DriverKit `arm64` compile/link + `otool -L` (only `/System/DriverKit/`) + `plutil -lint`.
3. Stage 03 C11 + Swift 6/macOS 14 compile + `plutil -lint`.
4. `DriverKit/scripts/build_bundle.sh` + `codesign --verify --deep --strict --verbose=2 DriverKit/build/USBDriverHost.app`.
5. `ProtocolAndValidationTests` with `-fsanitize=address,undefined`.
6. `DriverKit/Tests/verify_bundle_and_env.sh` and `DriverKit/Tests/hardware_acceptance_suite.sh --preflight`.
7. Any new SDK / provisioning / sleep-progress regression tests you added.

Return structured JSON matching `stage_result.schema.json`.
