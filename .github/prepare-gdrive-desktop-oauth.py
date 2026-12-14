"""Prepare the public profile from a Google Desktop export supplied to release CI."""

import json
import os
import re
from pathlib import Path

INPUT = "STM_PUBLIC_GDRIVE_DESKTOP_OAUTH_JSON"
DESTINATION = Path("dist/gdrive-desktop-oauth.json")
METADATA = {"project_id", "auth_uri", "token_uri", "auth_provider_x509_cert_url"}
FIELDS = {"client_id", "client_secret", "redirect_uris"} | METADATA
LOOPBACK = r"http://(?:localhost|127\.0\.0\.1|\[::1\])(?::[0-9]+)?/?"


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError
    return obj


def reject_constant(_):
    raise ValueError


def public_profile(raw):
    if not raw:
        raise SystemExit(f"Set the Actions secret {INPUT} to the Desktop OAuth export intended for public distribution.")
    try:
        export = json.loads(raw, object_pairs_hook=unique_object, parse_constant=reject_constant)
    except (ValueError, RecursionError):
        raise SystemExit(f"{INPUT} must contain valid JSON without duplicate fields.") from None

    if not isinstance(export, dict) or export.keys() != {"installed"}:
        raise SystemExit(f"{INPUT} must be a Google Desktop export with only the 'installed' object, not web, service-account or token JSON.")
    desktop = export["installed"]
    if not isinstance(desktop, dict) or desktop.keys() - FIELDS or any(
        not isinstance(desktop[field], str) for field in desktop.keys() & METADATA
    ):
        raise SystemExit("Unexpected fields in the Google Desktop OAuth export. Use the original Console export without tokens.")
    redirects = desktop.get("redirect_uris")
    if not isinstance(redirects, list) or not redirects or any(
        not isinstance(uri, str) or not re.fullmatch(LOOPBACK, uri) for uri in redirects
    ):
        raise SystemExit("The Google Desktop OAuth export must list HTTP loopback redirect URIs.")

    client_id = desktop.get("client_id")
    client_secret = desktop.get("client_secret")
    if not (
        isinstance(client_id, str)
        and re.fullmatch(r"[A-Za-z0-9_-]+\.apps\.googleusercontent\.com", client_id)
        and isinstance(client_secret, str)
        and re.fullmatch(r"[A-Za-z0-9_-]+", client_secret)
    ):
        raise SystemExit("Invalid client_id or client_secret in the Google Desktop OAuth export.")

    profile = {"client_id": client_id, "client_secret": client_secret}
    payload = (json.dumps(profile, separators=(",", ":")) + "\n").encode("ascii")
    if len(payload) > 4096:
        raise SystemExit("The public Google Desktop OAuth profile exceeds 4096 bytes.")
    return payload


if __name__ == "__main__":
    payload = public_profile(os.environ.get(INPUT))
    try:
        DESTINATION.write_bytes(payload)
    except OSError:
        raise SystemExit("Could not write the public Google Desktop OAuth asset to dist/.") from None
