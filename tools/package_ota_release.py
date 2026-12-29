#!/usr/bin/env python3
"""Build (but never upload) a signed, content-addressed OTA release directory."""
import argparse
import hashlib
import pathlib
import re
import shutil
import subprocess

MODEL = "esp32s3-usb-printserver-ota4m"
CHANNEL = "stable"
MAX_FW = 1966080  # 1.875 MiB min_spiffs app OTA slot
VERSION = re.compile(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)")
SEGMENT = re.compile(r"[A-Za-z0-9_.-]+")


def openssl(args, data=None):
    return subprocess.run(["openssl", *args], input=data, check=True,
                          stdout=subprocess.PIPE).stdout


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--firmware", type=pathlib.Path, required=True,
                   help="ESP32-S3 application .bin only, not bootloader/merged image")
    p.add_argument("--version", required=True, help="stable firmware version (must match config.h)")
    p.add_argument("--key", type=pathlib.Path, required=True, help="offline ECDSA P-256 private PEM")
    p.add_argument("--prefix", default="/printserver", help="root-relative object path prefix")
    p.add_argument("--config", type=pathlib.Path,
                   default=pathlib.Path(__file__).resolve().parents[1] / "config.h")
    p.add_argument("--output", type=pathlib.Path, required=True)
    args = p.parse_args()
    match = VERSION.fullmatch(args.version)
    if not match or any(int(v) > 4294967295 for v in match.groups()):
        p.error("Only stable MAJOR.MINOR.PATCH version is permitted")
    config = args.config.read_text(encoding="utf-8")
    found = re.search(r'^#define\s+FW_VERSION\s+"([^"]+)"', config, re.M)
    if not found or found.group(1) != args.version:
        p.error("Version must exactly match FW_VERSION in the release config.h (no -dev)")
    if not args.prefix.startswith("/") or args.prefix.endswith("/"):
        p.error("prefix must be an absolute, non-root object path without a trailing slash")
    segments = args.prefix[1:].split("/")
    if not all(SEGMENT.fullmatch(x) and x not in (".", "..") for x in segments):
        p.error("prefix contains invalid path segments")
    data = args.firmware.read_bytes()
    if not 4096 <= len(data) <= MAX_FW or data[0] != 0xe9 or int.from_bytes(data[12:14], "little") != 9 or int.from_bytes(data[32:36], "little") != 0xABCD5432:
        p.error("expected a fitting raw ESP32-S3 app image; confirm you selected the correct .ino.bin")
    sha = hashlib.sha256(data).hexdigest()
    image_path = f"{args.prefix}/releases/{args.version}/{sha}.bin"
    if len(image_path) > 255:
        p.error("object path is too long")
    canonical = (
        f"ESP32-PRINT-OTA-V1\nmodel={MODEL}\nchannel={CHANNEL}\n"
        f"version={args.version}\nsize={len(data)}\nsha256={sha}\npath={image_path}\n"
    ).encode("ascii")
    # Derive and inspect only the public key; no private key text appears in logs.
    public_key = openssl(["pkey", "-in", str(args.key), "-pubout"])
    key_info = openssl(["pkey", "-pubin", "-text", "-noout"], public_key)
    if b"prime256v1" not in key_info and b"P-256" not in key_info:
        p.error("ECDSA prime256v1 (NIST P-256) private key required")
    signature = openssl(["dgst", "-sha256", "-sign", str(args.key)], canonical)
    if not 8 <= len(signature) <= 72:
        p.error("unexpected ECDSA signature format")
    blob = args.output / image_path.lstrip("/")
    manifest_path = args.output / args.prefix.lstrip("/") / CHANNEL / "manifest.v1"
    blob.parent.mkdir(parents=True, exist_ok=True)
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    if blob.exists() and hashlib.sha256(blob.read_bytes()).hexdigest() != sha:
        p.error("refusing to replace an immutable blob with different contents")
    if not blob.exists():
        shutil.copyfile(args.firmware, blob)
    # The manifest points to a content-addressed immutable blob.
    tmp = manifest_path.with_suffix(".tmp")
    tmp.write_bytes(canonical + b"signature=" + signature.hex().encode("ascii") + b"\n")
    tmp.replace(manifest_path)
    print(f"Image:    {blob}")
    print(f"Manifest: {manifest_path}")
    print(f"SHA-256:  {sha}")
    print("Upload immutable image first, verify its HTTPS bytes; replace manifest last.")

if __name__ == "__main__":
    main()
