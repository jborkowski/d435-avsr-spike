# Stage 05: Verification, Ring-Buffer Stress, `ExternalMethod` Fuzzing & Hardware Acceptance Suite

You are implementing Stage `05_verification_and_fuzz_suite` in `/Volumes/T5/wt/usb-driverkit-dext`.
Stages 01–04 are already complete and verified. Read `DriverKit/Shared/include/*.h`, `DriverKit/Shared/src/USBDriverValidation.cpp`, `DriverKit/Dext/`, `DriverKit/HostApp/`, and `DriverKit/scripts/build_bundle.sh` first.

## Ground Rules
- Follow `AGENTS.md` and testing standards strictly:
  - NO performative labels, banners, comments, or log lines.
  - NO low-signal, tautological, or filler tests. Every assertion must test concrete observable behavior, invariants, edge cases, concurrency correctness, or failure modes capable of catching real bugs.
  - Never fake live hardware/activation passes! If SIP is enabled or signing identities are missing, `--preflight` must accurately report `BLOCKED` with the exact host finding.

## Owned Files (create ONLY these)
1. `DriverKit/Tests/ProtocolAndValidationTests.cpp`
2. `DriverKit/Tests/verify_bundle_and_env.sh` (`chmod +x`)
3. `DriverKit/Tests/hardware_acceptance_suite.sh` (`chmod +x`)

## Technical Requirements

### `DriverKit/Tests/ProtocolAndValidationTests.cpp`
Must compile cleanly with `-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined` and return exit code 0 on pass (non-zero on any failure).
Real test sections:
1. **ABI Layout & Alignment Invariants:** Check sizes, 8-byte/natural alignments, non-overlapping field offsets, and protocol version rejection across `USBDriverDeviceInfo`, `USBDriverEndpointDescriptorInfo`, `USBDriverControlRequest`, `USBDriverStreamConfig`, `USBDriverStreamStats`, `USBDriverCompletionRecord`, `USBDriverRingHeader`.
2. **SPSC Lock-Free Ring Buffer Concurrent Stress Test:**
   - Dedicated producer thread + consumer thread exchanging `100,000` variable-length frames (deterministic byte patterns keyed by sequence number) across a small ring (`slot_count = 8` to force heavy wrap-around and backpressure).
   - Verify every consumed frame has exact matching sequence, length, and byte contents (zero corruption, zero reordering).
   - Verify `producer_index`, `consumer_index`, and `dropped_count` accounting sums to total attempts.
   - Verify `usb_driver_ring_validate_header` rejects tampered magic, truncated buffer, non-power-of-two `slot_count`, oversized `data_offset`, and misaligned `slot_size`.
3. **Exclusive Session Ownership & Crash-Teardown State Machine:**
   - Open by owner A succeeds; concurrent open by owner B fails with `SessionAlreadyOwned`; close by owner B fails with `PermissionDenied`; `force_disconnect(A)` clears ownership and allows owner C to open with incremented `generation()`; stale `force_disconnect(A)` does NOT kick owner C!
4. **`ExternalMethod` Untrusted Input Fuzzer (100,000+ iterations):**
   - Deterministic `xorshift64` / `splitmix64` PRNG + targeted adversarial edge cases:
     - Out-of-range selectors (`SelectorCount`, `UINT64_MAX`, `0x10000000`).
     - Mismatched scalar/struct input/output counts for every selector.
     - Integer overflow attempts in `slot_count * slot_size` (e.g., `slot_count = 256`, `slot_size = UINT32_MAX`).
     - Invalid control requests: IN with non-zero `data_length`, OUT with `data_length != w_length`, `total_struct_bytes` truncated by 1 byte, `w_length = kUSBDriverMaxControlPayload + 1`, `timeout_ms > 30000`, wrong protocol version.
     - Invalid stream configs: Control transfer type on streaming pipe, `slot_count = 1`, `slot_count = 3` (non-power-of-two), `slot_count = 512`, `max_in_flight = 0`, `max_in_flight >= slot_count`, total bytes exceeding `kUSBDriverMaxRingBytes`.
     - Invalid `CopyClientMemoryForType` values (`1..0xFF`, `0x100 + kUSBDriverMaxStreams`, `UINT64_MAX`).
   - Verify zero crashes, zero UB/ASan findings, and that every crafted invalid case is strictly rejected (and every crafted valid boundary case is accepted).

### `DriverKit/Tests/verify_bundle_and_env.sh`
Automated verification of Spec Sections 1, 2, 3, and 7.5:
- Bundle layout exists: `HostApp.app/Contents/MacOS/USBDriverHost`, `HostApp.app/Contents/Info.plist`, flat `.dext` layout at `HostApp.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver` and `.dext/Info.plist` (NO `Contents/` directory inside `.dext`).
- `plutil -lint` passes on all plists & entitlements.
- `.dext` `Info.plist` checks: `CFBundlePackageType == DEXT`, `CFBundleIdentifier == com.d435avsr.usbhost.driver`, non-empty `OSBundleUsageDescription` (reject `OSBundleUsageDescriptionKey`), `IOKitPersonalities` matches `IOProviderClass == IOUSBHostDevice`, `IOUserClass == USBTransportDriver`, `IOUserClientClass == USBTransportUserClient`, `IOUserServerName == com.d435avsr.usbhost.driver`, `idVendor == 32902`, `idProduct == 2874`, `IOProbeScore == 100000`.
- Host app `Info.plist` checks: `CFBundlePackageType == APPL`, `CFBundleIdentifier == com.d435avsr.usbhost`.
- **Restricted entitlement policy checks** (on BOTH source `.entitlements` AND embedded `codesign -d --entitlements :-` output):
  - `.dext` has `com.apple.developer.driverkit == true` and `com.apple.developer.driverkit.transport.usb` containing `idVendor=32902, idProduct=2874`.
  - `.dext` does NOT contain `com.apple.developer.driverkit.allow-any-userclient-access` anywhere.
  - Host app has `com.apple.developer.system-extension.install == true` and `com.apple.developer.driverkit.userclient-access` containing `com.d435avsr.usbhost.driver`.
- `codesign --verify --deep --strict --verbose=2` passes.
- `otool -L` linkage audit:
  - `.dext` binary links ONLY `/System/DriverKit/` frameworks (fails if linked to AppKit, Cocoa, IOKit user-space, libSystem-only violations, or libusb).
  - `USBDriverClient.o` / host client binary does NOT link `libusb` or `librealsense`.

### `DriverKit/Tests/hardware_acceptance_suite.sh`
Runnable acceptance script supporting:
- `--preflight`: Checks `csrutil status`, `systemextensionsctl developer`, codesigning identities (`security find-identity -v -p codesigning`), `/Applications/USBDriverHost.app` installation status, and attached USB target (`0x8086:0x0B3A`) via `ioreg -p IOUSB -w0 -l`. Outputs clear `PASS` / `BLOCKED` status for each prerequisite and exact remediation commands; exits 0 in `--preflight` mode after printing the structured summary.
- `--activation`: Checks `systemextensionsctl list` for `com.d435avsr.usbhost.driver` in `[activated enabled]`.
- `--binding`: Checks `ioreg -p IOUSB -w0 -l` / `IOService` to confirm `USBTransportDriver` owns the D435i (`0x8086:0x0B3A`) instead of `AppleUSBHostCompositeDevice` / `AppleUserUSBHostHIDDevice`.
- `--functional`: Runs `/Applications/USBDriverHost.app/Contents/MacOS/USBDriverHost --smoke-test` as unprivileged user (refuses to run as root).
- `--resilience-kill9`: Starts `--resilience-stream`, captures PID, sends `kill -9`, waits briefly, verifies fresh reconnect + `--smoke-test` succeeds cleanly.
- `--resilience-hotplug`: Interactive/guided 20-cycle hot-unplug/replug verifier checking driver re-bind and leak/zombie absence.
- `--resilience-sleep`: Guided sleep/wake resume verifier.

## Verification Before Finishing
```bash
set -euo pipefail
mkdir -p .tmp/test_build
xcrun --sdk macosx clang++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -IDriverKit/Shared/include \
  DriverKit/Shared/src/USBDriverValidation.cpp \
  DriverKit/Tests/ProtocolAndValidationTests.cpp \
  -o .tmp/test_build/ProtocolAndValidationTests
.tmp/test_build/ProtocolAndValidationTests
DriverKit/Tests/verify_bundle_and_env.sh
DriverKit/Tests/hardware_acceptance_suite.sh --preflight
```
Return your structured JSON result matching `stage_result.schema.json`.
