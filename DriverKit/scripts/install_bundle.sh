#!/bin/bash
set -euo pipefail

source_app=$1
destination="$2/USBDriverHost.app"
stage=$(mktemp -d "$2/.USBDriverHost.XXXXXXXX")
replacement="$stage/USBDriverHost.app"
previous="$stage/previous.app"
committed=false
cleanup() {
    if ! $committed; then
        if [[ ${installing:-false} == true && ! -e $replacement && -d $destination ]]; then
            mv "$destination" "$stage/failed.app"
        fi
        if [[ -d $previous ]]; then mv "$previous" "$destination"; fi
    fi
    rm -rf "$stage"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

verify() {
    codesign --verify --strict "$1/Contents/Library/SystemExtensions/com.d435avsr.usbhost.driver.dext"
    codesign --verify --deep --strict "$1"
}

ditto "$source_app" "$replacement"
verify "$replacement"
if [[ -L $destination || ( -e $destination && ! -d $destination ) ]]; then exit 1; fi
if [[ -d $destination ]]; then mv "$destination" "$previous"; fi
installing=true
mv "$replacement" "$destination"
verify "$destination"
committed=true
