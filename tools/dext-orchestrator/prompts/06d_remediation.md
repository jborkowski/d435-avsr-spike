# Stage 06d: Final Remediation (Review Pass 3 Issues #1–#7)

You are performing a focused remediation pass inside `/Volumes/T5/wt/usb-driverkit-dext` to fix ALL 7 remaining blocking issues in `DriverKit/` from Stage 06 Review Pass 3 (issue #8 in `orchestrate.py` is already fixed).

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines.
- Restricted client access policy ONLY: NEVER add `com.apple.developer.driverkit.allow-any-userclient-access`.
- NO tautological or filler tests. Every assertion must test observable behavior capable of catching real bugs.
- Stay inside `DriverKit/`. Do NOT touch `tools/dext-orchestrator/`, `Sources/`, `Tests/`, or `Package.swift`.

## Required Fixes

### #1 [critical] Fix DriverKit `IODataQueueDispatchSource` vs IOKit `IODataQueueMemory` ABI Mismatch
- DriverKit's `IODataQueueDispatchSourceShared.h` starts with `head`/`tail` (128-byte header), while macOS IOKit's `IODataQueueShared.h` starts with `queueSize` (12-byte header). Mapping `dataQueue->CopyMemory()` as `IODataQueueMemory*` fails immediately with `queueSize == 0`.
- **Chosen architecture:**
  - Keep `IODataQueueDispatchSource` inside `USBTransportUserClient` (`Create`, `SetEnable`, transactional `Enqueue` executing `usb_driver_ring_producer_commit` inside the callback, `Dequeue`, `Cancel`/release in `Stop`).
  - Keep zero-copy USB payload rings exposed via `CopyClientMemoryForType` (`kUSBDriverMemStreamRingBase + streamIndex`) and mapped in user space via `IOConnectMapMemory64`.
  - Keep async Mach wakeup notifications via `IOConnectCallAsyncScalarMethod` (`kUSBDriverSelRegisterCompletionAction`) -> `IOUserClient::AsyncCompletion`.
  - Add selector **`kUSBDriverSelDequeueCompletions`** (bump `kUSBDriverProtocolVersion` to `4`) returning up to `kUSBDriverMaxCompletionBatch` (e.g., 16) validated `USBDriverCompletionRecord`s per RPC by draining `dataQueue->Dequeue(...)` inside `USBTransportUserClient`.
  - Update `USBDriverClient.h` / `USBDriverClient.c` to remove legacy `IODataQueueMemory` mapping (`kUSBDriverMemDataQueue` / `<IOKit/IODataQueueClient.h>`), wait on the Mach receive port when empty, and drain completion batches via `kUSBDriverSelDequeueCompletions` (keeping an internal client batch cursor so no record is lost across calls).
  - Keep `USBDriverValidation.h` / `USBDriverValidation.cpp` selector table, counts, and bounds checks completely in sync with `kUSBDriverProtocolVersion = 4`.

### #2 [high] Terminal Teardown State on Simultaneous `Close` + Abort Failure (`USBTransportDriver.cpp`)
- In `USBTransportDriver::Stop_Impl`, establish an explicit terminal teardown state:
  - Synchronously abort all streams and EP0 transfers, cancel all `OSAction`s cleanly.
  - If BOTH provider `Close` and synchronous abort fail, do NOT call `super::Stop` while live callbacks could still dereference `ivars` or release resources prematurely; instead keep live-callback targets protected or cancel/detach safely and invoke `Terminate(0)` / log error cleanly. Ensure `free()` never leaks owned buffers/pipes/actions.
  - Extract or mirror the teardown state machine cleanly in `USBDriverValidation.h/.cpp` (or testable helper) and add unit tests in `ProtocolAndValidationTests.cpp` covering simultaneous close+abort failure with no subsequent callbacks.

### #3 [high] Decouple `USBTransportUserClient::Start_Impl` from Synchronous `ioQueue->RunAction`
- `USBTransportUserClient::Start_Impl` runs on the default queue and must NOT synchronously block via `ioQueue->RunAction(...)` behind synchronous USB aborts, stall clears, or `SetConfiguration`.
- Use a dedicated lightweight `clientQueue` (or non-blocking/separate serialization state that never executes USB I/O or waits on `ioQueue`) to attach/detach the active client safely, preserving crash safety on unexpected `Stop()`.

### #4 [medium] Preserve Completed EP0 Result Until Output Copy Succeeds (`USBTransportDriver.cpp`, `USBTransportUserClient.cpp`)
- Do NOT clear `controlReady` before `writeOutput` succeeds!
- Split result delivery into peek + acknowledge (`PeekControlResult` / `AcknowledgeControlResult`) so `controlReady` is cleared ONLY AFTER output allocation/copy succeeds. A failed output mapping preserves the completed EP0 result so a retry can retrieve it cleanly.
- Add a failed-output-then-retry regression test.

### #5 [medium] Defer `USBDriverStreamSession` Teardown When Dropped Inside `withNextFrame` (`USBDriverClientSwift.swift`)
- When `USBDriverStreamSession.deinit` runs while a frame slot is borrowed (e.g. last reference released inside `withNextFrame`), do NOT silently drop `frameInUse`.
- Mark deferred teardown on the client/stream so `stopStream` + ring unmap automatically execute immediately as soon as the active borrow is released.
- Add a Swift regression test (built and executed as part of `make -C DriverKit test`) that drops the last `USBDriverStreamSession` reference inside `withNextFrame` and verifies the stream stops and unmaps right after the callback exits!

### #6 [high] Replace Synthetic IOKit Queue Mock in `DriverKit/Tests/ClientQueueTests.c`
- Remove the fabricated `IODataQueueMemory` header mock.
- Test the real `kUSBDriverSelDequeueCompletions` batch transport (with a faithful producer-side batch queue + Mach wakeup), covering: initial empty state, Mach wakeup, batch drain & cursor preservation, wraparound, terminal completion delivery, borrow/unmap rejection, EP0 timeout recovery, and failed-output-then-retry.

### #7 [medium] Fix Sleep-Resume Wake Boundary Counters (`DriverKit/Tests/hardware_acceptance_suite.sh`)
- Update comparison counters from every report up through the wake boundary (NOT just the pre-sleep baseline), then require two consecutive strictly advancing post-wake intervals.
- Add `--self-test` fixtures with distinct baseline and wake boundaries, explicitly asserting that `baseline=1, wake=2, post=[2, 3]` **FAILS** and `baseline=1, wake=2, post=[3, 4]` **PASSES**.

## Verification Before Finishing
Run and confirm exit code 0:
1. Stage 01 dual-SDK compile (`driverkit` + `macosx` + `c11`).
2. `make -C DriverKit clean && make -C DriverKit build`
3. `otool -L` on `.dext` (only `/System/DriverKit/` frameworks/libs).
4. `make -C DriverKit test` (ASan/UBSan `ProtocolAndValidationTests`, `ClientQueueTests`, Swift deferred-teardown test, `test_provisioning_validation.sh`, `hardware_acceptance_suite.sh --self-test`).
5. `DriverKit/Tests/verify_bundle_and_env.sh`
6. `DriverKit/Tests/hardware_acceptance_suite.sh --preflight`

Return structured JSON matching `stage_result.schema.json`.
