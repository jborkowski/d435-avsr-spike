import datetime
import hashlib
import plistlib
import re
import ssl
import subprocess
import sys
from pathlib import Path

DRIVER = "com.d435avsr.usbhost.driver"
HOST = "com.d435avsr.usbhost"
DK = "com.apple.developer.driverkit"
USB = DK + ".transport.usb"
DEVICE = {"idVendor": 32902, "idProduct": 2874}
INSTALL = "com.apple.developer.system-extension.install"
ACCESS = DK + ".userclient-access"
TEAM = "com.apple.developer.team-identifier"
APP = "com.apple.application-identifier"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def select_identity(name, listing):
    matches = set()
    for digest, label in re.findall(r'\) ([0-9a-fA-F]{40}) "([^"]+)"', listing):
        if label.startswith("Developer ID Application: ") and (name == label or name.upper() == digest.upper()):
            matches.add(digest.upper())
    require(len(matches) == 1, "Expected one valid Developer ID Application identity")
    return matches.pop()


def certificate_info(der):
    details = subprocess.check_output(
        ["/usr/bin/openssl", "x509", "-inform", "DER", "-noout", "-subject",
         "-nameopt", "sep_multiline", "-text", "-checkend", "0"], input=der
    ).decode()
    subject = details.partition("Certificate:")[0]
    team = re.findall(r"^\s*OU=([A-Z0-9]{10})$", subject, re.M)
    require(len(team) == 1 and re.search(r"^\s*CN=Developer ID Application: .+", subject, re.M)
            and re.search(r"^\s*1\.2\.840\.113635\.100\.6\.1\.13:", details, re.M),
            "Invalid Developer ID Application certificate")
    return team[0], hashlib.sha256(der).digest()


def signer(name):
    listing = subprocess.check_output(["/usr/bin/security", "find-identity", "-v", "-p", "codesigning"])
    identity = select_identity(name, listing.decode())
    certificates = subprocess.check_output(
        ["/usr/bin/security", "find-certificate", "-a", "-p", "-c", "Developer ID Application:"]
    ).decode()
    for pem in re.findall(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", certificates, re.S):
        der = ssl.PEM_cert_to_DER_cert(pem)
        # codesign selects the keychain identity by SHA-1.
        if hashlib.sha1(der).hexdigest().upper() == identity:
            return identity, certificate_info(der)
    raise ValueError("Signing certificate missing from keychain")


def validate_entitlements(ent, bundle, identifiers=None, *, profile=False):
    identifiers = identifiers or {}
    require(bundle in (DRIVER, HOST), f"Unexpected bundle {bundle}")
    keys = {DK, USB} if bundle == DRIVER else {INSTALL, ACCESS}
    require(isinstance(ent, dict) and ent.keys() == keys.union(identifiers),
            f"{bundle} unexpected or missing entitlement")
    require(all(ent[key] == value for key, value in identifiers.items()),
            f"{bundle} signed identifiers differ from profile")
    if bundle == HOST:
        require(ent[INSTALL] is True and ent[ACCESS] == [DRIVER], "Missing host authorization")
        return
    require(ent[DK] is True, "Invalid DriverKit authorization")
    scopes = [DEVICE]
    if profile:
        scopes.append({"idVendor": DEVICE["idVendor"]})
    devices = ent[USB]
    require(isinstance(devices, list) and devices and all(
        device in scopes and all(type(value) is int for value in device.values())
        for device in devices
    ), "Missing D435i transport authorization")


def authorize(profile, bundle, certificate):
    team, fingerprint = certificate
    expiry = profile.get("ExpirationDate")
    require(isinstance(expiry, datetime.datetime) and expiry > datetime.datetime.utcnow(),
            f"{bundle} profile expired or missing expiration")
    ent = profile.get("Entitlements", {})
    require(isinstance(ent, dict) and profile.get("TeamIdentifier") == [team] and ent.get(TEAM) == team,
            f"{bundle} team mismatch")
    app = ent.get(APP, "")
    prefixes = profile.get("ApplicationIdentifierPrefix", [team])
    require(isinstance(prefixes, list) and any(app == f"{prefix}.{bundle}" for prefix in prefixes),
            f"{bundle} application identifier mismatch")
    certs = profile.get("DeveloperCertificates")
    require(isinstance(certs, list) and any(isinstance(c, bytes) and hashlib.sha256(c).digest() == fingerprint
                                          for c in certs), f"{bundle} does not authorize this certificate")
    identifiers = {APP: app, TEAM: team}
    validate_entitlements(ent, bundle, identifiers, profile=True)
    return identifiers


def main():
    identity, certificate = signer(sys.argv[1])
    for role, source in [("driver", "Dext/USBTransportDriver.entitlements"), ("host", "HostApp/HostApp.entitlements")]:
        path = Path(source)
        bundle = plistlib.loads(path.with_name("Info.plist").read_bytes())["CFBundleIdentifier"]
        profile = plistlib.loads(Path(f"build/tmp/{role}.plist").read_bytes())
        entitlements = plistlib.loads(path.read_bytes())
        validate_entitlements(entitlements, bundle)
        entitlements.update(authorize(profile, bundle, certificate))
        Path(f"build/{role}.entitlements").write_bytes(plistlib.dumps(entitlements))
    print(identity)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Provisioning failed: {error}")
