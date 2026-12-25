#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."

app=build/USBDriverHost.app
driver_id=com.d435avsr.usbhost.driver
dext="$app/Contents/Library/SystemExtensions/$driver_id.dext"
host_bin="$app/Contents/MacOS/USBDriverHost"
driver_bin="$dext/$driver_id"
client=build/USBDriverClient.o

fail() { printf 'FAIL %s\n' "$*" >&2; exit 1; }

if (( $# )); then
    [[ $# == 2 && $1 == --signing-mode && $2 == developer-id ]] ||
        fail 'Expected --signing-mode developer-id'
fi

[[ ! -e $dext/Contents && ! -L $dext/Contents ]] || fail "Unexpected $dext/Contents"
for binary in "$host_bin" "$driver_bin"; do
    [[ -f $binary && -x $binary ]] || fail "Missing executable $binary"
done
for info in Dext/Info.plist "$dext/Info.plist"; do
    if plutil -type OSBundleUsageDescriptionKey "$info" >/dev/null 2>&1; then
        fail "$info contains OSBundleUsageDescriptionKey"
    fi
    description=$(plutil -extract OSBundleUsageDescription raw -expect string "$info") &&
        [[ $description =~ [^[:space:]] ]] || fail "$info requires a nonempty OSBundleUsageDescription string"
done
if (( $# )); then
    for profile in "$dext/embedded.provisionprofile" "$app/Contents/embedded.provisionprofile"; do
        [[ -f $profile && -s $profile ]] || fail "Missing profile $profile"
    done
    requirement='anchor apple generic and certificate leaf[field.1.2.840.113635.100.6.1.13] exists'
    codesign --verify -R="$requirement" "$dext" "$app" || fail 'Expected Developer ID Application signatures'
fi
[[ -s $client ]] || fail "Missing client object $client"
plutil -lint Dext/*.plist HostApp/*.plist Dext/*.entitlements HostApp/*.entitlements \
    "$app/Contents/Info.plist" "$dext/Info.plist"

codesign --verify --deep --strict --verbose=2 "$dext"
codesign --verify --deep --strict --verbose=2 "$app"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for role in host driver; do
    bundle=$app
    contents=$app/Contents
    if [[ $role == driver ]]; then
        bundle=$dext
        contents=$dext
    fi
    codesign -d --xml --entitlements - "$bundle" > "$tmp/$role.plist"
    if (( $# )); then
        security cms -D -i "$contents/embedded.provisionprofile" > "$tmp/$role.profile" ||
            fail "Cannot decode $role profile"
        codesign -d --extract-certificates="$tmp/$role.cert" "$bundle"
        [[ -s $tmp/$role.cert0 ]] || fail "Missing $role signing certificate"
    fi
done
plutil -lint "$tmp/host.plist" "$tmp/driver.plist"

# Preserve plist types and literal dots in entitlement names.
/usr/bin/python3 -B - "$app" "$dext" "$tmp" "$#" <<'PY'
import plistlib
import subprocess
import sys
from pathlib import Path
from scripts.validate_provisioning import DEVICE, DRIVER, HOST, authorize, certificate_info, validate_entitlements

app, dext, tmp = map(Path, sys.argv[1:4])
developer_id = int(sys.argv[4]) != 0

def require(condition, message):
    if not condition:
        sys.exit(f"FAIL {path}: {message}")

def load():
    with path.open("rb") as source:
        data = plistlib.load(source)
    require(isinstance(data, dict), "expected a dictionary")
    return data

def expect(data, key, value):
    actual = data.get(key)
    require(type(actual) is type(value) and actual == value,
            f"{key} expected {value!r}, found {actual!r}")

for path in [Path("HostApp/Info.plist"), app / "Contents/Info.plist"]:
    info = load()
    expect(info, "CFBundlePackageType", "APPL")
    expect(info, "CFBundleIdentifier", HOST)
    expect(info, "CFBundleExecutable", "USBDriverHost")

for path in [Path("Dext/Info.plist"), dext / "Info.plist"]:
    info = load()
    expect(info, "CFBundlePackageType", "DEXT")
    expect(info, "CFBundleIdentifier", DRIVER)
    expect(info, "CFBundleExecutable", DRIVER)
    personalities = info.get("IOKitPersonalities")
    require(isinstance(personalities, dict) and personalities, "missing IOKitPersonalities")
    for entry in personalities.values():
        require(isinstance(entry, dict), "invalid personality")
        for key, value in dict(DEVICE, IOProviderClass="IOUSBHostDevice",
                               IOUserClass="USBTransportDriver", IOUserClientClass="USBTransportUserClient",
                               IOUserServerName=DRIVER, IOProbeScore=100000).items():
            expect(entry, key, value)

try:
    for role, bundle, path in [("driver", DRIVER, Path("Dext/USBTransportDriver.entitlements")),
                               ("host", HOST, Path("HostApp/HostApp.entitlements"))]:
        validate_entitlements(load(), bundle)
        identifiers = None
        if developer_id:
            path = tmp / f"{role}.profile"
            certificate = certificate_info((tmp / f"{role}.cert0").read_bytes())
            identifiers = authorize(load(), bundle, certificate)
        path = tmp / f"{role}.plist"
        validate_entitlements(load(), bundle, identifiers)
except (ValueError, plistlib.InvalidFileException, subprocess.CalledProcessError) as error:
    sys.exit(f"FAIL {error}")
PY

otool -L "$driver_bin" | awk '
    NR == 1 { next }
    $1 == "/System/DriverKit/System/Library/Frameworks/DriverKit.framework/DriverKit" { dk++; next }
    $1 == "/System/DriverKit/System/Library/Frameworks/USBDriverKit.framework/USBDriverKit" { usb++; next }
    $1 == "/System/DriverKit/usr/lib/libc++.dylib" { next }
    { print "Unexpected dext dependency: " $0 > "/dev/stderr"; bad = 1 }
    END { exit (bad || !dk || !usb) }
' || fail "Expected DriverKit and USBDriverKit linkage"

# Link each SDK in isolation so unresolved imports and autolinked frameworks
# are checked independently of the menu application's dependencies.
xcrun --sdk macosx clang -dynamiclib "$client" -framework IOKit -framework CoreFoundation -o "$tmp/C.dylib"
xcrun --sdk macosx swiftc -emit-library -module-cache-path "$PWD/build/ModuleCache" \
    -import-objc-header ClientSDK/C/include/USBDriverClient.h -I Shared/include \
    ClientSDK/Swift/USBDriverClientSwift.swift build/libUSBDriverClient.a \
    -framework IOKit -framework CoreFoundation -o "$tmp/Swift.dylib"
for sdk in C Swift; do
    otool -L "$tmp/$sdk.dylib" | awk -v sdk="$sdk" '
        NR <= 2 { next }
        $1 == "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit" { io++; next }
        $1 == "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation" { cf++; next }
        $1 == "/usr/lib/libSystem.B.dylib" { next }
        sdk == "Swift" && ($1 == "/usr/lib/libobjc.A.dylib" ||
            $1 ~ /^\/usr\/lib\/swift\/libswift(Core|CoreFoundation|Dispatch|IOKit|ObjectiveC|_Builtin_float|_Concurrency|_StringProcessing|_RegexParser)\.dylib$/) { next }
        { print "Unexpected " sdk " SDK dependency " $1 > "/dev/stderr"; bad = 1 }
        END { exit (bad || !io || !cf) }
    ' || fail "$sdk SDK dependency check failed"
done

otool -L "$host_bin" "$client" > "$tmp/links"
nm -u "$client" >> "$tmp/links"
if grep -Ei 'libusb|librealsense|_rs2_' "$tmp/links"; then
    fail "Unexpected host/client USB dependency"
fi
printf 'Verified %s and %s\n' "$app" "$dext"
