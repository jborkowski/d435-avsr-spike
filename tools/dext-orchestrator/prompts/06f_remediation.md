# Stage 06f: Final Cleanup Remediation (Review Pass 5 Issues #1–#6)

You are performing a surgical final remediation pass inside `/Volumes/T5/wt/usb-driverkit-dext` to fix the remaining 6 issues in `DriverKit/`. (Issues #7 and #8 in `tools/dext-orchestrator/` are already fixed.)

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels, banners, comments, or log lines.
- Restricted client access policy ONLY: NEVER grant or construct unrestricted client-access entitlement strings anywhere in code, tests, scripts, or plists.
- NO tautological or filler tests. Every assertion must test observable behavior capable of catching real bugs.
- Stay inside `DriverKit/`. Do NOT touch `tools/dext-orchestrator/`, `Sources/`, `Tests/`, `Frameworks/`, or `Package.swift`.

## Required Fixes

### #1 [high] Recoverable Fallback Quiescence on Simultaneous Abort + Close + Cancel Failure
- Files: `DriverKit/Shared/include/USBDriverValidation.h`, `DriverKit/Shared/src/USBDriverValidation.cpp`, `DriverKit/Dext/USBTransportDriver.cpp`, `DriverKit/Tests/ProtocolAndValidationTests.cpp`.
- If synchronous USB abort, provider `Close`, AND `OSAction::Cancel` ALL fail and no subsequent USB completion arrives, `pending` currently stays > 0 forever and `finish()` never executes.
- Add a recoverable fallback quiescence barrier (e.g., explicit bounded escalation in `USBTransportDriver` using `IOTimerDispatchSource` or bounded quiescence path + state machine transition in `USBDriverValidation`) that preserves live callback targets until the barrier completes, then safely releases resources and completes `super::Stop` exactly once with balanced references.
- Add a regression test in `ProtocolAndValidationTests.cpp` covering simultaneous abort, close, and cancellation failure **with no subsequent USB completion**, verifying eventual balanced releases and single `finish()`.

### #2 [medium] Zero-Length `GetDescriptors` RPC Output Handling
- Files: `DriverKit/Dext/USBTransportUserClient.cpp`, `DriverKit/Dext/USBTransportDriver.cpp`, `DriverKit/Tests/ClientQueueTests.c`.
- When `size == 0`, `writeOutput` currently returns success without setting `arguments->structureOutput`, so XNU leaves the caller's full capacity as the returned length.
- Always attach an explicit zero-length `OSData` (`OSData::withCapacity(0)` / `OSData::withBytes(nullptr, 0)`) to `arguments->structureOutput` when `size == 0` (and validate the error path cleanly if allocation fails).
- Add a regression test through the RPC boundary verifying that an empty descriptor response yields `0` endpoints (NOT caller capacity).

### #3 [high] Support Vendor-Wide DriverKit USB Authorization in Provisioning Validator
- Files: `DriverKit/scripts/validate_provisioning.py`, `DriverKit/Tests/test_provisioning_validation.sh`.
- Accept vendor-wide DriverKit USB authorization (`idVendor == 32902` with `idProduct` omitted) in the provisioning profile while rejecting conflicting `idProduct` restrictions (e.g., `idProduct != 2874`).
- Keep the signed `.dext` entitlement and `Info.plist` personality strictly restricted to `idVendor = 32902`, `idProduct = 2874`.
- Add positive vendor-only and negative conflicting-product fixtures to `test_provisioning_validation.sh`.

### #4 [medium] Full Embedded Provisioning Profile Validation in `verify_bundle_and_env.sh`
- Files: `DriverKit/Tests/verify_bundle_and_env.sh`, `DriverKit/Tests/test_bundle_verifier.sh`.
- In `--signing-mode developer-id`, decode and validate both embedded provisioning profiles (`<dext>/embedded.provisionprofile` and `<app>/Contents/embedded.provisionprofile`) against the actual signed bundles and extracted leaf certificates by reusing `DriverKit/scripts/validate_provisioning.py`.
- Add negative fixtures in `test_bundle_verifier.sh` verifying rejection of expired, mismatched, and unauthorized embedded profiles in `developer-id` mode.

### #5 [medium] Strict Entitlement Allowlist Without Constructing Prohibited Key in Test Code
- Files: `DriverKit/Tests/test_provisioning_validation.sh`, `DriverKit/scripts/validate_provisioning.py`, `DriverKit/Tests/verify_bundle_and_env.sh`.
- Remove construction of the prohibited unrestricted-access key string from `test_provisioning_validation.sh` (line 62).
- Enforce a strict entitlement allowlist (accepting ONLY the required restricted keys) and test rejection with an unrelated unexpected entitlement key (e.g., `com.example.unexpected-capability`).

### #6 [medium] Bounded Watchdog on All Recovery Subprocesses (`DriverKit/Tests/hardware_acceptance_suite.sh`)
- Apply bounded subprocess watchdog supervision to the recovery smoke test and fresh streaming commands as well (not just the EP0 kill-test child), terminating and reaping timed-out children cleanly with explicit failure reporting.
- Add a hung-recovery regression test to `--self-test`.

## Verification Before Finishing
Run and confirm exit code 0:
1. Stage 01 dual-SDK compile (`driverkit` + `macosx` + `c11`, `-Werror`).
2. `make -C DriverKit clean && make -C DriverKit build`
3. `otool -L DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver`
4. `make -C DriverKit test`
5. `DriverKit/Tests/verify_bundle_and_env.sh`
6. `DriverKit/Tests/hardware_acceptance_suite.sh --preflight`

Return structured JSON matching `stage_result.schema.json`.
