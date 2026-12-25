# Stage 04: Bundle Packaging, Codesigning & Operational Runbook

You are implementing Stage `04_packaging_and_signing` in `/Volumes/T5/wt/usb-driverkit-dext`.
Stages 01, 02, and 03 are already complete and verified. Read existing files under `DriverKit/` first to match exact paths and identifiers.

## Ground Rules
- Follow `AGENTS.md` strictly: NO performative labels/comments/banners.
- Restricted client access policy ONLY: do NOT add `allow-any-userclient-access`.
- Keep all build outputs under `DriverKit/build/` (gitignored).

## Owned Files (create ONLY these)
1. `DriverKit/scripts/build_bundle.sh` (executable, `chmod +x`)
2. `DriverKit/Makefile`
3. `DriverKit/docs/ACTIVATION_AND_SIGNING.md`

## Technical Requirements

### `DriverKit/scripts/build_bundle.sh`
- Deterministic bash script (`set -euo pipefail`) building:
  - `DriverKit/build/USBDriverHost.app/Contents/Info.plist`
  - `DriverKit/build/USBDriverHost.app/Contents/MacOS/USBDriverHost`
  - `DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/Info.plist`
  - `DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/com.d435avsr.usbhost.driver`
  - (Flat DriverKit bundle layout: NO `Contents/` directory inside the `.dext`.)
  - Also builds `DriverKit/build/libUSBDriverClient.a` (static C client library) and `DriverKit/build/USBDriverClient.o` cleanly.
- Supports env vars:
  - `SIGNING_MODE=dev-adhoc` (default when `CODE_SIGN_IDENTITY` is unset):
    - Signs `.dext` first with `codesign --force --sign - --entitlements DriverKit/Dext/USBTransportDriver.entitlements --timestamp=none`
    - Signs `.app` second with `codesign --force --sign - --entitlements DriverKit/HostApp/HostApp.entitlements --timestamp=none`
  - `SIGNING_MODE=developer-id`:
    - Requires `CODE_SIGN_IDENTITY`, `DEXT_PROFILE`, `HOST_PROFILE` (fails fast with clear message if missing).
    - Embeds provisioning profiles at `<dext>/embedded.provisionprofile` and `<app>/Contents/embedded.provisionprofile`.
    - Signs with `--options runtime --timestamp` (`.dext` first, then `.app`).
    - If `NOTARIZE_PROFILE` is set, optionally zips via `ditto`, submits via `xcrun notarytool submit --wait`, and staples via `xcrun stapler staple`.
  - Runs `plutil -lint` on all plists & entitlements before copying.
  - Verifies with `codesign --verify --deep --strict --verbose=2`.
- Respects `DRIVERKIT_DEPLOYMENT_TARGET` (default `23.0`) and `MACOS_DEPLOYMENT_TARGET` (default `14.0`).

### `DriverKit/Makefile`
- Targets:
  - `build`: runs `scripts/build_bundle.sh`
  - `test`: compiles & runs `Tests/ProtocolAndValidationTests.cpp` with `-fsanitize=address,undefined` (if present; or prints clear message if Stage 05 hasn't run yet)
  - `verify`: runs `Tests/verify_bundle_and_env.sh` (if present) + `codesign --verify --deep --strict`
  - `preflight`: runs `Tests/hardware_acceptance_suite.sh --preflight`
  - `install`: copies `build/USBDriverHost.app` to `/Applications/USBDriverHost.app` (using `ditto`)
  - `clean`: removes `build/`

### `DriverKit/docs/ACTIVATION_AND_SIGNING.md`
- Concise, practical runbook covering:
  - Local development prerequisites (`csrutil disable` in Recovery, `systemextensionsctl developer on`, copy to `/Applications/USBDriverHost.app`, run `--activate`, approve in System Settings → Privacy & Security → Driver Extensions).
  - Production distribution prerequisites (Apple Developer Program request for `com.apple.developer.driverkit.transport.usb` scoped to `idVendor = 0x8086` and `com.apple.developer.driverkit.userclient-access`, DriverKit `Developer ID Application` provisioning profiles, `SIGNING_MODE=developer-id`, `notarytool`, `stapler`, `spctl`, MDM pre-approval payload).
  - Verification commands (`systemextensionsctl list`, `ioreg -p IOUSB -l`, `USBDriverHost --smoke-test`, deactivation restoring Apple stock drivers).

## Verification Before Finishing
```bash
set -euo pipefail
chmod +x DriverKit/scripts/build_bundle.sh
DriverKit/scripts/build_bundle.sh
codesign --verify --deep --strict --verbose=2 DriverKit/build/USBDriverHost.app
codesign -d --entitlements :- DriverKit/build/USBDriverHost.app/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext
codesign -d --entitlements :- DriverKit/build/USBDriverHost.app
```
Return your structured JSON result matching `stage_result.schema.json`.
