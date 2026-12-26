#!/usr/bin/env python3
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Native launcher persistent-media regression.
# Structure: digest() checks inputs; guest_run() drives the actual guest
# startup, filesystem write/read and shutdown. main() creates disposable
# working copies, reboots and verifies data and hashes.
"""Verify native persistence only on disposable copies of pinned demo media."""
import argparse
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import os
from pathlib import Path
import queue
import shutil
import stat
import subprocess
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
spec = spec_from_file_location("cold_test", HERE / "test-native-cold.py")
cold = module_from_spec(spec)
spec.loader.exec_module(cold)
DISKS = ("spu.img", "da0.img", "da1.img")
MARKER = b"C1_PERSISTENT_MEDIA_OK"
GUEST_FILE = b"c1_persistence_test"


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def guest_run(exe, media, create, timeout):
    """Drive only the real Secure Execution console and complete each command."""
    commands = [(b"login: ", b"user\r", None),
                (b"Password:", b"user\r", None)]
    if create:
        commands += [(b"c1% ", b"echo " + MARKER + b" > " + GUEST_FILE + b"\r", None)]
    commands += [(b"c1% ", b"cat " + GUEST_FILE + b"\r", None),
                 (b"c1% ", b"sync\r", b"\n" + MARKER + b"\n"),
                 (b"c1% ", b"sleep 5\r", None),
                 (b"c1% ", b"sync\r", None),
                 (b"c1% ", b"su root\r", None),
                 (b"Password:", b"toor\r", None),
                 (b"c1% ", b"/etc/halt\r", None),
                 (b"(spu)> ", b"sysreset\r", None),
                 (b"(spu)> ", b"pwrdwn\r", None),
                 (b"^D to abort", b"\x1d", None)]
    q = queue.Queue()
    cmd = [str(exe), "--media", str(media), "--profile", "secure", "--fast",
           "--max-cycles", "8000000000"]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, bufsize=0) as proc:
        def reader():
            while True:
                part = proc.stdout.read(4096)
                q.put(part or None)
                if not part:
                    break
        threading.Thread(target=reader, daemon=True).start()
        tail = b""
        index = 0
        deadline = time.monotonic() + timeout
        try:
            while time.monotonic() < deadline:
                try:
                    part = q.get(timeout=.5)
                except queue.Empty:
                    continue
                if part is None:
                    raise RuntimeError(f"Guest exited before command {index}: {tail[-2048:]!r}")
                tail = (tail + part)[-32768:]
                prompt, command, expected = commands[index]
                # Password prompt may or may not have a final space.
                if not tail.rstrip().endswith(prompt.rstrip()):
                    continue
                normalized = tail.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
                if expected and expected not in normalized:
                    raise RuntimeError(f"Expected guest command output absent: {normalized[-2048:]!r}")
                if index >= 2 and any(x in normalized.lower() for x in (b"not found", b"permission denied", b"cannot create", b"no such file")):
                    raise RuntimeError(f"Guest command failed: {normalized[-2048:]!r}")
                proc.stdin.write(command)
                proc.stdin.flush()
                index += 1
                tail = b""
                if index == len(commands):
                    if proc.wait(timeout=10):
                        raise RuntimeError("Native host exit failed")
                    print("PASS: guest file " + ("created, read, and synced" if create else "reopened, content verified, and synced"), flush=True)
                    return
            raise RuntimeError(f"Guest timed out waiting for command {index}: {tail[-2048:]!r}")
        finally:
            if proc.poll() is None:
                proc.terminate(); proc.wait(timeout=10)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--media", type=Path, required=True)
    p.add_argument("--exe", type=Path, default=HERE.parent / "runtime/build/native" /
                   ("c1-native.exe" if os.name == "nt" else "c1-native"))
    p.add_argument("--timeout", type=int, default=600)
    args = p.parse_args()
    source = args.media.resolve(strict=True)
    exe = args.exe.resolve(strict=True)
    cold.verify_media(source)
    # Never open the supplied source images for writes; every writable image is
    # an independent, verified copy in a new disposable temporary directory.
    with tempfile.TemporaryDirectory(prefix="c1-persistent-test-") as temporary:
        media = Path(temporary)
        for name in cold.MEDIA:
            dst = media / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / name, dst)
        cold.verify_media(media)
        try:
            for name in DISKS:
                (media / name).chmod(stat.S_IREAD)
            denied = subprocess.run([str(exe), "--media", str(media), "--until", "fp", "--fast"],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
            if denied.returncode != 2 or b"Cannot open writable media" not in denied.stderr:
                raise RuntimeError(f"Default mode did not reject read-only disks: {denied.stderr[-2048:]!r}")
            print("PASS: default mode rejects read-only disks", flush=True)
            readonly = subprocess.run([str(exe), "--media", str(media), "--overlay", "--until", "fp", "--fast"],
                                      stdin=subprocess.DEVNULL, capture_output=True, timeout=args.timeout)
            if readonly.returncode or b"(fp)> " not in readonly.stdout:
                raise RuntimeError(f"Overlay mode failed on read-only disk: {readonly.stderr[-2048:]!r}")
            cold.verify_media(media)
            print("PASS: overlay opens read-only disks and preserves hashes", flush=True)
        finally:
            for name in DISKS:
                (media / name).chmod(stat.S_IREAD | stat.S_IWRITE)
        guest_run(exe, media, True, args.timeout)
        changed = [name for name in DISKS if digest(media / name) != cold.MEDIA[name][1]]
        if "da0.img" not in changed:
            raise RuntimeError(f"No persistent Convex UNIX disk changes: {changed}")
        print("Changed disposable images: " + ", ".join(changed), flush=True)
        guest_run(exe, media, False, args.timeout)
        for name, (_, expected) in cold.MEDIA.items():
            if name not in DISKS and digest(media / name) != expected:
                raise RuntimeError(f"ROM/bootstrap data changed: {name}")
        print("PASS: ROM/bootstrap files unchanged", flush=True)
    cold.verify_media(source)
    print("PASS: persistent guest file survived restart; input media unchanged")


if __name__ == "__main__":
    main()
