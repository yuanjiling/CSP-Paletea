"""Local two-peer CSP file-object probe. Requires Pillow."""

import argparse
import hashlib
import io
import os
import tempfile
import time
from pathlib import Path

from PIL import Image


def publish(destination: Path, image: bytes) -> None:
    with tempfile.NamedTemporaryFile(dir=destination.parent, delete=False) as staged:
        temporary_path = Path(staged.name)
        try:
            staged.write(image)
            staged.close()
            os.replace(temporary_path, destination)
        finally:
            staged.close()
            temporary_path.unlink(missing_ok=True)


def relay(source: Path, destination: Path, delivered: bytes | None) -> bytes | None:
    try:
        payload = source.read_bytes()
        revision = hashlib.sha256(payload).digest()
        if revision == delivered:
            return delivered
        with Image.open(io.BytesIO(payload), formats=["PNG"]) as image:
            image.load()
        publish(destination, payload)
    except (OSError, SyntaxError, ValueError):
        # An incomplete export or a locked reference can be retried on the next poll.
        return delivered
    print(f"{source.parent.name} -> {destination.parent.name}: {len(payload)} bytes", flush=True)
    return revision


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    alice = args.directory / "alice"
    bob = args.directory / "bob"
    for peer in (alice, bob):
        peer.mkdir(parents=True, exist_ok=True)

    alice_revision = bob_revision = None
    try:
        while True:
            alice_revision = relay(alice / "local.png", bob / "remote.png", alice_revision)
            bob_revision = relay(bob / "local.png", alice / "remote.png", bob_revision)
            time.sleep(0.15)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
