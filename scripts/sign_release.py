#!/usr/bin/env python3
"""Sign AxeForge release files, so miners can check an update came from you.

Each firmware file gets a `<file>.sig` next to it: an ECDSA P-256 signature of
the file's SHA-256, DER encoded. Upload the .sig files with the release; a miner
refuses a self-update whose signature is missing or doesn't match the public key
built into its firmware (main/net/release_key.h).

  python scripts/sign_release.py --new-key            make a key pair (once)
  python scripts/sign_release.py build_*/axeforge*.bin  sign files
  python scripts/sign_release.py --pubkey              print the public key

The private key lives in ~/.axeforge/release-signing-key.pem, outside the repo.
Back it up: firmware built with its public key only accepts files it signed.
"""
import argparse
import os
import sys
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

KEY = Path(os.environ.get("AXEFORGE_SIGNING_KEY", Path.home() / ".axeforge" / "release-signing-key.pem"))


def load_key():
    if not KEY.exists():
        sys.exit(f"no signing key at {KEY}: run with --new-key first")
    return serialization.load_pem_private_key(KEY.read_bytes(), password=None)


def pubkey_pem(key) -> str:
    return key.public_key().public_bytes(
        serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo).decode()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--new-key", action="store_true", help="make a new key pair (refuses to overwrite one)")
    ap.add_argument("--pubkey", action="store_true", help="print the public key as PEM")
    a = ap.parse_args()

    if a.new_key:
        if KEY.exists():
            sys.exit(f"{KEY} already exists; not overwriting it")
        KEY.parent.mkdir(parents=True, exist_ok=True)
        key = ec.generate_private_key(ec.SECP256R1())
        KEY.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                          serialization.NoEncryption()))
        print(f"new key: {KEY}\nback it up somewhere safe. Public key:\n{pubkey_pem(key)}")
        return
    if a.pubkey:
        print(pubkey_pem(load_key()), end="")
        return
    if not a.files:
        ap.error("no files to sign")
    key = load_key()
    for f in a.files:
        data = Path(f).read_bytes()
        sig = key.sign(data, ec.ECDSA(hashes.SHA256()))
        Path(f + ".sig").write_bytes(sig)
        print(f"signed {f} -> {f}.sig")


if __name__ == "__main__":
    main()
