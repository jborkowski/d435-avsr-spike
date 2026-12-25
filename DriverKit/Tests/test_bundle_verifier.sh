#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

driver=com.d435avsr.usbhost.driver
app=build/USBDriverHost.app
dext="$app/Contents/Library/SystemExtensions/$driver.dext"
mkdir -p "$tmp/Tests" "$tmp/scripts" "$tmp/Dext" "$tmp/HostApp" "$tmp/$app/Contents/MacOS" "$tmp/$dext"
cp Tests/verify_bundle_and_env.sh "$tmp/Tests/"
cp scripts/validate_provisioning.py "$tmp/scripts/"
cp Dext/Info.plist Dext/*.entitlements "$tmp/Dext/"
cp HostApp/Info.plist HostApp/*.entitlements "$tmp/HostApp/"
cp HostApp/Info.plist "$tmp/$app/Contents/"
cd "$tmp"
cp /usr/bin/true "$app/Contents/MacOS/USBDriverHost"
cp /usr/bin/true "$dext/$driver"
cp Dext/Info.plist "$dext/"

reject() {
    local reason=$1
    shift
    if ./Tests/verify_bundle_and_env.sh "$@" >output 2>&1 || ! grep -Fxq "FAIL $reason" output; then
        cat output >&2
        printf 'Expected rejection for %s\n' "$reason" >&2
        exit 1
    fi
}

for info in Dext/Info.plist "$dext/Info.plist"; do
    cp "$info" original
    plutil -insert OSBundleUsageDescriptionKey -string 'USB access' "$info"
    reject "$info contains OSBundleUsageDescriptionKey"
    plutil -remove OSBundleUsageDescriptionKey "$info"
    plutil -replace OSBundleUsageDescription -string '  ' "$info"
    reject "$info requires a nonempty OSBundleUsageDescription string"
    plutil -replace OSBundleUsageDescription -integer 1 "$info"
    reject "$info requires a nonempty OSBundleUsageDescription string"
    plutil -remove OSBundleUsageDescription "$info"
    reject "$info requires a nonempty OSBundleUsageDescription string"
    mv original "$info"
done
reject "Missing profile $dext/embedded.provisionprofile" --signing-mode developer-id
echo driver > "$dext/embedded.provisionprofile"
reject "Missing profile $app/Contents/embedded.provisionprofile" --signing-mode developer-id
echo host > "$app/Contents/embedded.provisionprofile"
codesign --force --sign - "$dext"
codesign --force --sign - "$app"
codesign --verify --deep --strict "$app"
reject 'Expected Developer ID Application signatures' --signing-mode developer-id
mkdir -p "$dext/Contents/MacOS"
cp "$dext/Info.plist" "$dext/Contents/"
cp "$dext/$driver" "$dext/Contents/MacOS/"
reject "Unexpected $dext/Contents"
rm -rf "$dext/Contents"

echo client > build/USBDriverClient.o
for role in host driver; do
    /usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days 1 -addext '1.2.840.113635.100.6.1.13=DER:05:00' \
        -subj '/OU=TEAMID1234/CN=Developer ID Application: Example (TEAMID1234)' \
        -keyout "$role.key" -outform DER -out "$role.der" 2>"$role.log"
done
cat > codesign <<'SH'
#!/bin/bash
set -eu
[[ $1 == --verify ]] && exit 0
case "${!#}" in
    *.app) role=host ;;
    *.dext) role=driver ;;
    *) exit 1 ;;
esac
case "$2" in
    --extract-certificates=*) cp "$role.der" "${2#*=}0" ;;
    --xml) cat "$role.signed" ;;
    *) exit 1 ;;
esac
SH
cat > security <<'SH'
#!/bin/bash
[[ $1 == cms && $2 == -D && $3 == -i ]] && cat "$4"
SH
chmod +x codesign security
export PATH="$tmp:$PATH"

/usr/bin/python3 -B - <<'PY'
import datetime
import plistlib
from pathlib import Path
from scripts.validate_provisioning import APP, TEAM, DRIVER, HOST, USB, ACCESS

for role, bundle, source in [("driver", DRIVER, "Dext/USBTransportDriver.entitlements"),
                             ("host", HOST, "HostApp/HostApp.entitlements")]:
    ent = plistlib.loads(Path(source).read_bytes())
    ent.update({APP: "TEAMID1234." + bundle, TEAM: "TEAMID1234"})
    Path(role + ".signed").write_bytes(plistlib.dumps(ent))
    if role == "driver":
        ent[USB] = [{"idVendor": 32902}]
    profile = dict(Entitlements=ent, DeveloperCertificates=[Path(role + ".der").read_bytes()],
                   TeamIdentifier=["TEAMID1234"], ExpirationDate=datetime.datetime.utcnow() + datetime.timedelta(days=1))
    unauthorized = {USB: [{"idVendor": 32902, "idProduct": 1}]} if role == "driver" else {ACCESS: ["another.driver"]}
    for name, changes in [
        ("valid", {}),
        ("expired", dict(ExpirationDate=datetime.datetime(2001, 1, 1))),
        ("mismatch", dict(Entitlements={**ent, APP: "TEAMID1234.other"})),
        ("wrong-cert", dict(DeveloperCertificates=[Path("host.der" if role == "driver" else "driver.der").read_bytes()])),
        ("unauthorized", dict(Entitlements={**ent, **unauthorized})),
    ]:
        Path(f"{role}.{name}").write_bytes(plistlib.dumps({**profile, **changes}))
PY

cp driver.valid "$dext/embedded.provisionprofile"
cp host.valid "$app/Contents/embedded.provisionprofile"
for role in driver host; do
    bundle=$driver
    profile=$dext/embedded.provisionprofile
    reason='Missing D435i transport authorization'
    if [[ $role == host ]]; then
        bundle=com.d435avsr.usbhost
        profile=$app/Contents/embedded.provisionprofile
        reason='Missing host authorization'
    fi
    cp "$role.expired" "$profile"
    reject "$bundle profile expired or missing expiration" --signing-mode developer-id
    cp "$role.mismatch" "$profile"
    reject "$bundle application identifier mismatch" --signing-mode developer-id
    cp "$role.wrong-cert" "$profile"
    reject "$bundle does not authorize this certificate" --signing-mode developer-id
    cp "$role.unauthorized" "$profile"
    reject "$reason" --signing-mode developer-id
    cp "$role.valid" "$profile"
    plutil -replace com\\.apple\\.developer\\.team-identifier -string OTHER "$role.signed"
    reject "$bundle signed identifiers differ from profile" --signing-mode developer-id
    plutil -replace com\\.apple\\.developer\\.team-identifier -string TEAMID1234 "$role.signed"
done
