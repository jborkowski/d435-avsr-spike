# Stage 06e: Final Remediation (Review Pass 4 Issues #1, #2, #3, #4, #6, #7, #9)

You are performing the final remediation pass inside `/Volumes/T5/wt/usb-driverkit-dext` to fix all remaining blocking issues in `DriverKit/`. (Issue #8 in `orchestrate.py` and issue #5 prompt reconciliation are already done.)

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines.
- Restricted client access policy ONLY: NEVER add `com.apple.developer.driverkit.allow-any-userclient-access`.
- NO tautological or filler tests. Every assertion must test observable behavior capable of catching real bugs.
- Stay inside `DriverKit/`. Do NOT touch `tools/dext-orchestrator/`, `Sources/`, `Tests/`, or `Package.swift`.

## Required Fixes

### #1 [critical] `DriverKit/Dext/Info.plist`: Fix Usage Description Key
- Rename `OSBundleUsageDescriptionKey` to `OSBundleUsageDescription` (non-empty descriptive string).

### #2 [high] Flat DriverKit `.dext` Bundle Layout
- Keep `USBDriverHost.app` as a standard macOS `.app` bundle with `Contents/MacOS/USBDriverHost`, `Contents/Info.plist`, and `Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/`.
- Make the `.dext` itself a **flat (shallow)** DriverKit bundle (matching `/System/Library/DriverExtensions/*.dext` and Xcode's DriverKit packaging):
  - `.../com.d435avsr.usbhost.driver.dext/Info.plist`
  - `.../com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver`
  - `.../com.d435avsr.usbhost.driver.dext/embedded.provisionprofile` (when `SIGNING_MODE=developer-id`)
  - NO `Contents/` directory inside the `.dext`.
- Update `DriverKit/scripts/build_bundle.sh`, `DriverKit/Makefile`, `DriverKit/docs/ACTIVATION_AND_SIGNING.md`, `DriverKit/Tests/verify_bundle_and_env.sh`, `DriverKit/Tests/hardware_acceptance_suite.sh`, and `DriverKit/Tests/test_provisioning_validation.sh` (wherever `.dext/Contents/...` appears) to use the flat `.dext` layout consistently.

### #3 & #4 [high] Deferred `Stop_Impl` Handshake & Recoverable Cancellation Teardown
- Files: `DriverKit/Dext/USBTransportDriver.cpp`, `DriverKit/Shared/include/USBDriverValidation.h`, `DriverKit/Shared/src/USBDriverValidation.cpp`, `DriverKit/Tests/ProtocolAndValidationTests.cpp`.
- In `USBTransportDriver::Stop_Impl`:
  - While asynchronous `OSAction` cancellations are still pending, ALWAYS return `kIOReturnSuccess` so `IOUserServer::serviceWillTerminate` does NOT prematurely treat `Stop` as completed before `FinishStop` executes. Preserve and log any abort/close transport error separately.
  - Complete `super::Stop` exactly once after the cancellation barrier completes.
- In `USBDriverValidation.h` / `.cpp`:
  - Fix the teardown state machine so a failed `OSAction::Cancel` does NOT permanently prevent `finish()` and does NOT discard/release an active action while callbacks could still fire.
  - Keep failed cancellations recoverable (track retained action under explicit fallback quiescence barrier / force-detach barrier, never calling `Terminate` on an already-terminating service) so `finish()` completes exactly once with balanced references.
- Add unit tests in `ProtocolAndValidationTests.cpp` covering:
  - Failed abort/close with pending cancellation handlers returns success synchronously and completes `super::Stop` exactly once after the barrier.
  - Failed `Cancel` recovers cleanly with balanced references and single `finish()`.

### #6 [medium] Synchronous EP0 Wrapper Lifecycle (`DriverKit/ClientSDK/C/src/USBDriverClient.c`, `DriverKit/Tests/ClientQueueTests.c`)
- In `usb_driver_control_transfer`:
  - Handle transient output-delivery / mapping errors cleanly: retry recoverable delivery failures within the deadline.
  - Before returning any non-success error after submission, cancel and drain the pending token so `controlReady` is NEVER left stuck causing subsequent synchronous transfers to fail with `kIOReturnBusy`.
- Add a failed-output-then-fresh-synchronous-transfer regression test in `ClientQueueTests.c`.

### #7 [high] Independent Bundle Verifier + Negative Fixtures
- Update `DriverKit/Tests/verify_bundle_and_env.sh` to independently enforce:
  - Flat `.dext` layout (`<dext>/Info.plist` and `<dext>/com.d435avsr.usbhost.driver` exist; fail if `<dext>/Contents` exists).
  - Non-empty string `OSBundleUsageDescription` in both source and packaged `.dext` `Info.plist`; explicitly fail if `OSBundleUsageDescriptionKey` exists.
  - Optional `--signing-mode developer-id` check verifying non-ad-hoc signature and embedded profiles at `<dext>/embedded.provisionprofile` and `<app>/Contents/embedded.provisionprofile`.
- Create `DriverKit/Tests/test_bundle_verifier.sh` (`chmod +x`) and invoke it from `make -C DriverKit test`, verifying with temporary fixture bundles that `verify_bundle_and_env.sh` rejects:
  1. Misspelled `OSBundleUsageDescriptionKey` (or missing `OSBundleUsageDescription`).
  2. Deep `.dext` bundle containing `Contents/`.

### #9 [medium] Bounded Watchdog on EP0 Kill-Test (`DriverKit/Tests/hardware_acceptance_suite.sh`)
- Add an independent bounded watchdog around the EP0 kill-test child process in `--resilience-kill9` so a wedged driver fails explicitly on timeout instead of hanging indefinitely.
- Distinguish watchdog termination from the expected self-inflicted `SIGKILL`.
- Extend `--self-test` to verify both expected `SIGKILL` (pass) and hung child killed by watchdog (fail).

## Verification Before Finishing
Run and confirm exit code 0:
1. Stage 01 dual-SDK compile (`driverkit` + `macosx` + `c11`).
2. `make -C DriverKit clean && make -C DriverKit build`
3. `otool -L DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver`
4. `make -C DriverKit test` (must run `ProtocolAndValidationTests`, `ClientQueueTests`, `StreamSessionTests`, `test_provisioning_validation.sh`, `test_bundle_verifier.sh`, `hardware_acceptance_suite.sh --self-test`).
5. `DriverKit/Tests/verify_bundle_and_env.sh`
6. `DriverKit/Tests/hardware_acceptance_suite.sh --preflight`

Return structured JSON matching `stage_result.schema.json`.
