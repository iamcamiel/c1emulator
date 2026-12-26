#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Camiel Vanderhoeven
# Module purpose: Native launcher cold-boot regression.
# Structure: verify_media() checks reference hashes; main() launches the native
# executable in overlay mode, drives real serial prompts and both guest OS
# boots, logs in, asserts shell output and rechecks input hashes.
"""Run the authentic cold-ROM path with the shared native emulator.

Checks image identity and immutability, actual serial prompts, boot commands,
and a distinct shell output line, without replay or diagnostic shortcuts.
Historical boot media is not part of this test source.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
# Pins of the verified public synthetic media and ROMs used in parity tests.
MEDIA = {
    "boot.bin": (16896, "27d8f10df33be70f2c02e5a1852678b4ce2421e13eb1cb0e499124e9f65ddf08"),
    "cop.bin": (32, "a2b57ff6de81b0d7a2d71abf0353485759ffcccc48c3b001c265344072975189"),
    "da0.img": (436203520, "226972bfc86f3e3ada6e0912d4a57ebddf33ff249bba0a4053ef5430d691d3bb"),
    "da1.img": (436203520, "f2558ea95dcf7dc8802cfbaf795d29fbedcfc72d47aa20d8d4f2432de0bd423a"),
    "spu-rom.bin": (32768, "d4b4f3a011425ce5850f476532ab29133f009d9f1a35cafac85261798c73333e"),
    "spu.img": (17694720, "317d0fe2b9d63933ae1bab338c1028bb7a5de5d5cb9510aa416351c1bcd7c7e1"),
    "iop-firmware/iop-even.bin": (8192, "39d0eb130184cd149f3a8e89247064591755ab6455196963bd1d42591d082aa5"),
    "iop-firmware/iop-odd.bin": (8192, "e80c858b8cd9fee4fb0073d7c35f9d0bbc13b1dfe18eec9c72e0aeb74b3fefdb"),
}


def verify_media(directory):
    for name, (size, expected) in MEDIA.items():
        path = directory / name
        if path.stat().st_size != size:
            raise RuntimeError(f"Unexpected size: {name}")
        with path.open("rb") as stream:
            actual = hashlib.file_digest(stream, "sha256").hexdigest()
        if actual != expected:
            raise RuntimeError(f"SHA-256 mismatch: {name}: {actual}")
    print("All 8 pinned ROM/media files verified.", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--media", required=True, type=Path)
    p.add_argument("--exe", type=Path,
                   default=ROOT / "runtime/build/native" / ("c1-native.exe" if os.name == "nt" else "c1-native"))
    p.add_argument("--check-media", action="store_true", help="verify hashes only")
    p.add_argument("--timeout", type=int, default=1800, help="host timeout seconds")
    args = p.parse_args()
    media = args.media.resolve(strict=True)
    verify_media(media)
    if args.check_media:
        return
    # Do not set inherited emulator feature overrides: native CLI selects the
    # real front panel and IOP ROM filenames from the pinned media directory.
    # --verify-login sends boot, dk(1,0)unix, /mnt/os/boot, user login, and echo
    # only at actual guest prompts. A return code and final marker alone do
    # not suffice: verify the authentic boot transcript in order below.
    result = subprocess.run([str(args.exe.resolve(strict=True)), "--media", str(media),
                             "--overlay", "--verify-login", "--fast", "--max-cycles", "8000000000"],
                            stdin=subprocess.DEVNULL, capture_output=True,
                            timeout=args.timeout)
    verify_media(media)  # proves the native run did not alter guest base images
    serial = result.stdout.replace(b"\r\n", b"\n")
    if result.returncode:
        sys.stderr.buffer.write(result.stderr[-8192:])
        sys.stderr.buffer.write(serial[-8192:])
        raise RuntimeError(f"Native cold boot returned {result.returncode}")
    expected = [b"123456789ABC", b"Convex-1 Front Panel", b"(fp)> boot",
                b"SPU UNIX boot sp1", b": dk(1,0)unix", b"SPU Unix (Generated:", b"SPU Unix booted",
                b"(spu)> /mnt/os/boot", b"Booting Convex UNIX",
                b"CONVEX UNIX, RELEASE V7.1", b"login: ", b"c1% ",
                b"echo C1_NATIVE_PARITY", b"\nC1_NATIVE_PARITY\n"]
    offset = 0
    for token in expected:
        found = serial.find(token, offset)
        if found < 0:
            raise RuntimeError(f"Authentic serial milestone missing or out of order: {token!r}")
        offset = found + len(token)
    # Native CLI's status stream includes emulator cycle counts, not guest
    # credentials. The serial transcript itself remains in this process only.
    for line in result.stderr.splitlines():
        if b"[C1: reached" in line:
            print(line.decode("ascii", errors="replace"))
    print("PASS: authentic ROM diagnostics, FP boot input, SPU and Convex UNIX startup, guest login and command output; media unchanged.")


if __name__ == "__main__":
    main()
