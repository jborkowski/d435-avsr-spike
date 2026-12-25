# Stage 06: Final Review & Audit Against Spec Sections 1–7

You are acting as a strict senior macOS DriverKit security & reliability reviewer for `/Volumes/T5/wt/usb-driverkit-dext`.
Do NOT modify files in this stage — inspect everything under `DriverKit/` and `tools/dext-orchestrator/` carefully and return a structured JSON verdict matching `review_result.schema.json`.

## Audit Checklist
1. **Bundle & Packaging (Spec §1):**
   - Host app wraps `.dext` at `Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext`.
   - `OSSystemExtensionManager` activation, deactivation, upgrade replacement (`.replace`), and `requestNeedsUserApproval` delegate implemented.
   - Install guidance for `/Applications/USBDriverHost.app`.
2. **Signing, Entitlements & Provisioning (Spec §2):**
   - Host app: `com.apple.developer.system-extension.install = true`, `com.apple.developer.driverkit.userclient-access = ["com.d435avsr.usbhost.driver"]`.
   - `.dext`: `com.apple.developer.driverkit = true`, `com.apple.developer.driverkit.transport.usb` scoped to `idVendor = 32902`, `idProduct = 2874`.
   - **Restricted ONLY:** Verify `com.apple.developer.driverkit.allow-any-userclient-access` is NOT present in ANY plist, entitlement file, or code/script.
   - Dev vs. production signing modes cleanly separated in `build_bundle.sh` and `ACTIVATION_AND_SIGNING.md`.
3. **USB Device Matching (Spec §3):**
   - `IOProviderClass = IOUSBHostDevice`, `IOUserClass = USBTransportDriver`, `IOUserServerName = com.d435avsr.usbhost.driver`, `IOUserClientClass = USBTransportUserClient`, `idVendor = 32902`, `idProduct = 2874`, `IOProbeScore = 100000`.
4. **Driver Core Architecture (Spec §4):**
   - Only DriverKit/USBDriverKit SDK frameworks linked; no Swift/Cocoa/POSIX filesystem/network/`libusb`; no exceptions/RTTI.
   - Dedicated `IODispatchQueue` for async I/O (never blocking default queue).
   - Clean `Start()` error rollback and `Stop()` teardown (abort pipes, release actions/buffers/interfaces, close provider).
   - Fault recovery: stall clearing, short packets, abort/reset, hot-unplug, sleep/wake power transitions.
   - Memory/retain-count correctness: check every `Copy*` / `Create` / `retain()` / `OSSafeReleaseNULL` path for leaks or double-releases.
   - Concurrency correctness: check races between `StreamIOComplete`, `StopStream`, `ForceReleaseSession`, `SetPowerState`, and `ExternalMethod`.
5. **User-Space Bridge (Spec §5):**
   - Every `ExternalMethod` selector validates argument counts, lengths, protocol version, session ownership, and integer overflows.
   - Zero-copy high-bandwidth payload rings are exposed via `CopyClientMemoryForType` + `IOConnectMapMemory64` with proper retain counts and connection-scoped lifetime across `CloseSession()` → `IOConnectUnmapMemory64`.
   - DriverKit `IODataQueueDispatchSource` handles completion enqueue/dequeue transactionally with ring commits inside the `.dext` (exposed via protocol v4 batch RPC `kUSBDriverSelDequeueCompletions`) paired with async Mach wakeups via `IOUserClient::AsyncCompletion`. Do NOT require reinterpreting DriverKit's 128-byte `IODataQueueDispatchSource` header as legacy 12-byte macOS IOKit `IODataQueueMemory`.
   - Unexpected client exit (`kill -9` -> `Stop()`) immediately stops active streams and frees ownership.
6. **Unprivileged Client SDK (Spec §6):**
   - C + Swift SDK link only `IOKit` & `CoreFoundation`, implement hot-plug notifications, RPC wrappers, `IOConnectMapMemory64`, and async completion dequeue cleanly.
7. **Verification & Acceptance (Spec §7) + `AGENTS.md`:**
   - Tests in `ProtocolAndValidationTests.cpp` are meaningful and bug-catching (no filler/tautologies).
   - `verify_bundle_and_env.sh` actually verifies real signed entitlements and linkage.
   - `hardware_acceptance_suite.sh --preflight` accurately reports host environment limitations without faking passes.
   - No performative labels/banners/comments anywhere.

## Verdict Rules
- Set `approved = true` ONLY if there are ZERO `critical` or `high` bugs and zero spec violations in code/packaging/tests. (Host environment limitations like SIP enabled or 0 signing identities are `blocked_env` in `spec_checklist`, NOT code blocking issues.)
- If you find any real bug, memory leak, race condition, validation bypass, entitlement violation, or broken script, list it in `blocking_issues` with exact file path, severity, description, and fix guidance, and set `approved = false`.
