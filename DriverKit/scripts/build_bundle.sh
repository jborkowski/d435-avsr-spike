#!/bin/bash
set -euo pipefail

fail() {
    printf 'build_bundle: %s\n' "$*" >&2
    exit 1
}

if [[ -z ${SIGNING_MODE:-} ]]; then
    SIGNING_MODE=dev-adhoc
    if [[ -n ${CODE_SIGN_IDENTITY:-} ]]; then
        SIGNING_MODE=developer-id
    fi
fi

case "$SIGNING_MODE" in
    dev-adhoc)
        sign_args=(--sign - --timestamp=none)
        ;;
    developer-id)
        : "${CODE_SIGN_IDENTITY:?developer-id requires CODE_SIGN_IDENTITY}"
        : "${DEXT_PROFILE:?developer-id requires DEXT_PROFILE}"
        : "${HOST_PROFILE:?developer-id requires HOST_PROFILE}"
        [[ $CODE_SIGN_IDENTITY != - ]] || fail "developer-id requires a Developer ID Application identity"
        for name in DEXT_PROFILE HOST_PROFILE; do
            path=${!name}
            [[ -f $path && -r $path ]] || fail "$name is not a readable file: $path"
            if [[ $path != /* ]]; then
                printf -v "$name" '%s/%s' "$PWD" "$path"
            fi
        done
        ;;
    *) fail "Unknown SIGNING_MODE '$SIGNING_MODE' (expected dev-adhoc or developer-id)" ;;
esac

cd "$(dirname "$0")/.."
app=build/USBDriverHost.app
driver_id=com.d435avsr.usbhost.driver
dext="$app/Contents/Library/SystemExtensions/$driver_id.dext"
driver_ent=Dext/USBTransportDriver.entitlements
host_ent=HostApp/HostApp.entitlements
dk_target=${DRIVERKIT_DEPLOYMENT_TARGET:-23.0}
mac_target=${MACOS_DEPLOYMENT_TARGET:-14.0}
plutil -lint Dext/Info.plist HostApp/Info.plist "$driver_ent" "$host_ent"

mkdir -p build/tmp build/generated
export TMPDIR="$PWD/build/tmp"
export CLANG_MODULE_CACHE_PATH="$PWD/build/ModuleCache"
dk_sdk=$(xcrun --sdk driverkit --show-sdk-path)
dk_frameworks="$dk_sdk/System/DriverKit/System/Library/Frameworks"

if [[ $SIGNING_MODE == developer-id ]]; then
    cp "$DEXT_PROFILE" "$TMPDIR/driver.provisionprofile"
    cp "$HOST_PROFILE" "$TMPDIR/host.provisionprofile"
    DEXT_PROFILE="$TMPDIR/driver.provisionprofile"
    HOST_PROFILE="$TMPDIR/host.provisionprofile"
    for role in driver host; do
        security cms -D -i "$TMPDIR/$role.provisionprofile" > "$TMPDIR/$role.plist"
    done
    identity=$(/usr/bin/python3 -B scripts/validate_provisioning.py "$CODE_SIGN_IDENTITY")
    sign_args=(--sign "$identity" --options runtime --timestamp)
    plutil -lint build/driver.entitlements build/host.entitlements
    driver_ent=build/driver.entitlements
    host_ent=build/host.entitlements
fi

rm -rf "$app"
rm -f build/USBDriverHost.zip build/libUSBDriverClient.a
mkdir -p "$dext" "$app/Contents/MacOS"
cp Dext/Info.plist "$dext/Info.plist"
cp HostApp/Info.plist "$app/Contents/Info.plist"
plutil -replace LSMinimumSystemVersion -string "$mac_target" "$app/Contents/Info.plist"
if [[ $SIGNING_MODE == developer-id ]]; then
    cp "$DEXT_PROFILE" "$dext/embedded.provisionprofile"
    cp "$HOST_PROFILE" "$app/Contents/embedded.provisionprofile"
fi

dk_flags=(-std=c++20 -isysroot "$dk_sdk" -iframework "$dk_frameworks"
          -IShared/include -IDext -Ibuild/generated)
for class in USBTransportDriver USBTransportUserClient; do
    xcrun --sdk driverkit iig --def "Dext/$class.iig" \
        --header "build/generated/$class.h" --impl "build/generated/$class.iig.cpp" \
        --deployment-target "$dk_target" -- -D__IIG=1 -x c++ "${dk_flags[@]}"
done
xcrun --sdk driverkit clang++ -target "arm64-apple-driverkit$dk_target" \
    "${dk_flags[@]}" -fno-exceptions -fno-rtti -Wall -Wextra \
    Shared/src/USBDriverValidation.cpp \
    build/generated/USBTransportDriver.iig.cpp build/generated/USBTransportUserClient.iig.cpp \
    Dext/USBTransportDriver.cpp Dext/USBTransportUserClient.cpp \
    -F"$dk_frameworks" -framework DriverKit -framework USBDriverKit \
    -o "$dext/$driver_id"

xcrun --sdk macosx clang -target "arm64-apple-macos$mac_target" -std=c11 -Wall -Wextra -Werror \
    -IShared/include -IClientSDK/C/include -c ClientSDK/C/src/USBDriverClient.c \
    -o build/USBDriverClient.o
ZERO_AR_DATE=1 xcrun --sdk macosx libtool -static -o build/libUSBDriverClient.a build/USBDriverClient.o
xcrun --sdk macosx swiftc -swift-version 6 -target "arm64-apple-macos$mac_target" \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    -import-objc-header ClientSDK/C/include/USBDriverClient.h -I Shared/include \
    ClientSDK/Swift/USBDriverClientSwift.swift HostApp/SystemExtensionController.swift HostApp/main.swift \
    build/libUSBDriverClient.a -framework IOKit -framework CoreFoundation \
    -framework SystemExtensions -framework AppKit -o "$app/Contents/MacOS/USBDriverHost"

codesign --force "${sign_args[@]}" --entitlements "$driver_ent" "$dext"
codesign --force "${sign_args[@]}" --entitlements "$host_ent" "$app"
if [[ $SIGNING_MODE == developer-id ]]; then
    requirement='anchor apple generic and certificate leaf[field.1.2.840.113635.100.6.1.13] exists'
    codesign --verify -R="$requirement" "$dext" "$app"
fi
codesign --verify --strict --verbose=2 "$dext"
codesign --verify --deep --strict --verbose=2 "$app"

if [[ $SIGNING_MODE == developer-id && -n ${NOTARIZE_PROFILE:-} ]]; then
    ditto -c -k --keepParent "$app" "$TMPDIR/submission.zip"
    xcrun notarytool submit "$TMPDIR/submission.zip" --keychain-profile "$NOTARIZE_PROFILE" \
        --wait --output-format plist > "$TMPDIR/notarization.plist"
    plutil -p "$TMPDIR/notarization.plist"
    status=$(plutil -extract status raw "$TMPDIR/notarization.plist")
    [[ $status == Accepted ]] || fail "Notarization returned $status"
    xcrun stapler staple "$app"
    codesign --verify --deep --strict --verbose=2 "$app"
    ditto -c -k --keepParent "$app" build/USBDriverHost.zip
fi
