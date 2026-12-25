# USBDriverHost activation and signing

Run commands from `DriverKit/` on an Apple silicon Mac with full Xcode selected.
Check both SDKs with `xcrun --sdk driverkit --show-sdk-path` and
`xcrun --sdk macosx --show-sdk-path`. The arm64 build defaults to
`DRIVERKIT_DEPLOYMENT_TARGET=23.0` and `MACOS_DEPLOYMENT_TARGET=14.0`.

## Local development

Build and verify as your normal user. These steps do not require changes to SIP.

```sh
SIGNING_MODE=dev-adhoc make build
make verify
```

The host executable is `Contents/MacOS/USBDriverHost` inside the app. Its
`Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext/` directory
contains `Info.plist` and `com.d435avsr.usbhost.driver` at the extension root.

For activation testing, use a dedicated test Mac. Disabling System Integrity
Protection (SIP) weakens system security. In macOS Recovery, open Utilities →
Terminal, run `csrutil disable`, then restart. Follow [Apple's testing guidance](https://developer.apple.com/documentation/driverkit/debugging-and-testing-system-extensions)
and keep this interval short.

```sh
csrutil status
sudo systemextensionsctl developer on
sudo make install
```

`make install` copies the existing build to `/Applications/USBDriverHost.app`.
Quit any running host first. An ad hoc signature can pass file verification
while macOS still rejects restricted entitlements. If activation fails, check
the reported error and the provisioning for both bundle IDs.

## Developer ID distribution

Keep SIP enabled and system extension developer mode off on the release test Mac.
Through the Apple Developer Program, [request distribution entitlements](https://developer.apple.com/documentation/driverkit/requesting-entitlements-for-driverkit-development)
and register both explicit App IDs on the same team.

| Bundle ID | Capabilities to provision |
| --- | --- |
| `com.d435avsr.usbhost.driver` | `com.apple.developer.driverkit` and `com.apple.developer.driverkit.transport.usb` scoped to `idVendor = 0x8086`. The driver selects `idProduct = 0x0B3A`. |
| `com.d435avsr.usbhost` | `com.apple.developer.system-extension.install` and `com.apple.developer.driverkit.userclient-access` for `com.d435avsr.usbhost.driver`. |

Install the **Developer ID Application** certificate and private key. Download
separate Developer ID provisioning profiles for the DriverKit extension and
the macOS host. Confirm the [profile entitlements](https://developer.apple.com/documentation/technotes/tn3125-inside-code-signing-provisioning-profiles)
with `security cms -D -i /path/to/profile.provisionprofile | plutil -extract Entitlements xml1 -o - -`.
Substitute your identity and paths below. Store notarization credentials once.

```sh
security find-identity -v -p codesigning
xcrun notarytool store-credentials USBDriverNotary
SIGNING_MODE=developer-id \
CODE_SIGN_IDENTITY='Developer ID Application: Example Company (TEAMID1234)' \
DEXT_PROFILE="$HOME/Profiles/driver.provisionprofile" \
HOST_PROFILE="$HOME/Profiles/host.provisionprofile" \
NOTARIZE_PROFILE=USBDriverNotary make build
SIGNING_MODE=developer-id make verify
xcrun stapler validate build/USBDriverHost.app
spctl --assess --type execute --verbose=4 build/USBDriverHost.app
```

The build embeds `embedded.provisionprofile` at the extension root and
`Contents/embedded.provisionprofile` in the host. It signs the extension before the host with
hardened runtime and secure timestamps, then runs [notarytool and stapler](https://developer.apple.com/documentation/security/customizing-the-notarization-workflow).
Distribute `build/USBDriverHost.zip` after both checks pass. Omit
`NOTARIZE_PROFILE` for signing alone. To investigate a rejected submission,
run `xcrun notarytool log SUBMISSION_ID --keychain-profile USBDriverNotary`.

For managed Macs, deploy a device-channel [System Extensions payload](https://developer.apple.com/documentation/devicemanagement/systemextensions)
before activation. Set `PayloadType` to `com.apple.system-extension-policy`
and map your Team ID in `AllowedSystemExtensions` to an array containing
only `com.d435avsr.usbhost.driver`. Install the stapled app in `/Applications`.

## Activate and check the device

Run as the logged-in user. Leave the activation command running during approval.

```sh
host=/Applications/USBDriverHost.app/Contents/MacOS/USBDriverHost
"$host" --activate
```

If prompted, approve in **System Settings → Privacy & Security → Driver Extensions**.
On newer versions, check **[General → Login Items & Extensions → Drivers](https://support.apple.com/guide/mac-help/mtusr003/mac)**.
Restart if requested. Connect or reconnect the D435i, then run

```sh
systemextensionsctl list
"$host" --status
ioreg -p IOUSB -l
ioreg -p IOService -w0 -l | grep -F USBTransportDriver
"$host" --smoke-test
```

Look for `com.d435avsr.usbhost.driver` marked `[activated enabled]`, USB vendor
32902 and product 2874, and the driver service. The smoke test lists endpoints
and checks an 18-byte EP0 device descriptor against the device ID.

## Deactivate and restore Apple drivers

Stop streaming and close clients. Keep the host installed until deactivation finishes.

```sh
host=/Applications/USBDriverHost.app/Contents/MacOS/USBDriverHost
"$host" --deactivate
systemextensionsctl list
```

Authorize removal and restart if requested. Unplug and reconnect the camera
to let the stock drivers bind. Check the device subtree with `ioreg -p IOService -w0 -l`
and confirm the extension is no longer active. On the development Mac, run
`sudo systemextensionsctl developer off`, then [restore SIP](https://developer.apple.com/documentation/security/disabling-and-enabling-system-integrity-protection)
with `csrutil enable` in Recovery, restart and verify with `csrutil status`.
