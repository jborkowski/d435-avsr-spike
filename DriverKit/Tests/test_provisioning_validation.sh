#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for cert in signing other; do
    /usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days 1 -addext '1.2.840.113635.100.6.1.13=DER:05:00' \
        -subj '/OU=TEAMID1234/CN=Developer ID Application: Example (TEAMID1234)' \
        -keyout "$tmp/$cert.key" -outform DER -out "$tmp/$cert.der" 2>"$tmp/$cert.log"
done
/usr/bin/python3 -B - "$tmp" <<'PY'
import datetime
import hashlib
import plistlib
import sys
from pathlib import Path
from scripts.validate_provisioning import (APP, TEAM, DK, DRIVER, USB, authorize, certificate_info,
                                           select_identity, validate_entitlements)

def reject(function, *args):
    try:
        function(*args)
    except ValueError:
        return
    sys.exit(f"{function.__name__} accepted invalid provisioning")

tmp = Path(sys.argv[1])
der = (tmp / "signing.der").read_bytes()
other = (tmp / "other.der").read_bytes()
certificate = certificate_info(der)
digest = hashlib.sha1(der).hexdigest().upper()
label = "Developer ID Application: Example (TEAMID1234)"
listing = f'  1) {digest} "{label}"'
assert select_identity(label, listing) == digest
reject(select_identity, label, "")
reject(select_identity, digest, listing.replace("Developer ID Application", "Apple Development"))
reject(select_identity, label, listing + listing.replace(digest, hashlib.sha1(other).hexdigest()))

for bundle, path in [(DRIVER, "Dext/USBTransportDriver.entitlements"), ("com.d435avsr.usbhost", "HostApp/HostApp.entitlements")]:
    ent = plistlib.loads(Path(path).read_bytes())
    ids = {TEAM: "TEAMID1234", APP: "TEAMID1234." + bundle}
    ent.update(ids)
    profile = dict(Entitlements=ent, DeveloperCertificates=[other, der], TeamIdentifier=["TEAMID1234"],
                   ExpirationDate=datetime.datetime.utcnow() + datetime.timedelta(days=1))
    with (tmp / "profile.plist").open("wb") as file:
        plistlib.dump(profile, file)
    profile = plistlib.loads((tmp / "profile.plist").read_bytes())
    assert authorize(profile, bundle, certificate) == ids
    for changes in [dict(ExpirationDate=datetime.datetime(2001, 1, 1)), dict(TeamIdentifier=["OTHER"]),
                    dict(DeveloperCertificates=[other])]:
        reject(authorize, {**profile, **changes}, bundle, certificate)
    negatives = [{APP: "TEAMID1234.other"}, {TEAM: "OTHER"}, {"com.example.unexpected-capability": True}]
    if bundle == DRIVER:
        vendor = {**ent, USB: [{"idVendor": 32902}]}
        assert authorize(dict(profile, Entitlements=vendor), bundle, certificate) == ids
        reject(validate_entitlements, vendor, bundle, ids)
        negatives += [{DK: 1}, {USB: [{"idVendor": 32902, "idProduct": 2875}]},
                      {USB: [{"idVendor": 32902, "idProduct": 2874.0}]},
                      {USB: [{"idVendor": 32902, "idProduct": 1}, {"idVendor": 1, "idProduct": 2874}]}]
    else:
        negatives += [{"com.apple.developer.system-extension.install": False},
                      {DK + ".userclient-access": ["another.driver"]}, {DK + ".userclient-access": DRIVER}]
    for changes in negatives:
        reject(authorize, dict(profile, Entitlements={**ent, **changes}), bundle, certificate)
        reject(validate_entitlements, {**ent, **changes}, bundle, ids)
PY
