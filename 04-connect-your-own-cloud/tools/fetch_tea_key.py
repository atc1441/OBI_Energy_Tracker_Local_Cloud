#!/usr/bin/env python3
"""
fetch_tea_key.py — get a bridge's 16-byte TEA key from the OBI cloud.

Needs any valid OBI login + the device's BLE name (OBI-XXXXXX). The device does NOT have to be on
your account -- the cloud endpoint returns the key for whatever OBI-XXXXXX you ask for (weak auth).
Use it for your own device. Dead simple: run it and enter three things -- email, password, BLE name.

    python fetch_tea_key.py

No third-party packages needed (Python standard library only).

If it stops with "SSL: CERTIFICATE_VERIFY_FAILED", Python does not trust the cloud's certificate -- see
the help text the script prints in that case. The short version: `pip install truststore` (the script
then uses the operating system's certificate store), or on a python.org macOS build run
"Install Certificates.command" once.
"""
import json
import ssl
import sys
import getpass
import urllib.request
import urllib.error

# Trust whatever the OPERATING SYSTEM trusts, if truststore is installed (pip install truststore,
# needs Python 3.10+). Two common setups fail without it, both as "SSL: CERTIFICATE_VERIFY_FAILED" on
# the login below: a python.org build on macOS, whose own CA bundle a fresh install leaves empty, and a
# company network that inspects TLS, whose root CA sits in the OS store and nowhere Python looks.
# Entirely optional -- without the package nothing changes, so this still needs no third-party package.
try:
    import truststore
    truststore.inject_into_ssl()
except Exception:
    pass

# Shown instead of a bare "network error: [SSL: CERTIFICATE_VERIFY_FAILED] ..." -- that line tells you
# what happened but not what to do about it.
TLS_HELP = """certificate verification failed for %s
  %s

Python did not trust the server's certificate chain. The usual causes, and what fixes them:
  * macOS with a python.org build: run "Install Certificates.command" once
    (/Applications/Python 3.x/Install Certificates.command) -- it fills Python's own CA bundle.
  * A company network that inspects TLS, or any other private root CA: pip install truststore
    This script picks that up automatically and then trusts the operating system's store.
  * Or point Python at the CA bundle yourself: SSL_CERT_FILE=/path/to/ca.pem python fetch_tea_key.py

Do not switch verification off: your OBI account password goes over this connection."""

LOGIN_URL = "https://www.obi.de/regi/auth/api/public/login"
API       = "https://energy-tracking-backend.prod-eks.dbs.obi.solutions"


def _post(url, body, headers):
    data = json.dumps(body).encode()
    req = urllib.request.Request(
        url, data=data, method="POST",
        headers={"Content-Type": "application/json", "Accept-Encoding": "identity", **headers},
    )
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            return json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        sys.exit("HTTP %s from %s: %s" % (e.code, url, e.read().decode(errors="replace")[:200]))
    except urllib.error.URLError as e:
        if isinstance(e.reason, ssl.SSLCertVerificationError):
            sys.exit(TLS_HELP % (url, e.reason))
        sys.exit("network error: %s" % e.reason)


def get_tea_key(email, password, ble_name):
    # 1) log in -> JWT token
    tok = _post(LOGIN_URL,
                {"email": email, "password": password, "country": "DE"},
                {"x-app-type": "b2c", "x-obi-locale": "de-DE",
                 "User-Agent": "heyOBI APP / Android Phone 30"})
    token = tok.get("token")
    if not token:
        sys.exit("login failed: no token in response")

    # 2) challenge the device BLE name -> {"key": "<32 hex>"}
    res = _post(API + "/bluetooth-challenges",
                {"btChallengeId": ble_name},
                {"Authorization": "Bearer " + token,
                 "Accept": "application/vnd.obi.companion.energy-tracking.bluetooth-challenge.v1+json",
                 "User-Agent": "app_client"})
    return res.get("key")


def main():
    print("Fetch a device's TEA key via the OBI cloud (any login + the BLE name).\n")
    email    = (sys.argv[1] if len(sys.argv) > 1 else input("OBI account email:    ")).strip()
    password = (sys.argv[2] if len(sys.argv) > 2 else getpass.getpass("OBI account password: "))
    ble_name = (sys.argv[3] if len(sys.argv) > 3 else input("Device BLE name (OBI-XXXXXX): ")).strip()

    key = get_tea_key(email, password, ble_name)
    if not key:
        sys.exit("no key returned (check the BLE name OBI-XXXXXX and that the login succeeded)")
    print("\nTEA key for %s:\n  %s" % (ble_name, key))


if __name__ == "__main__":
    main()
