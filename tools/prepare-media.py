#!/usr/bin/env python3
"""Download and verify the public synthetic disk archive and assemble six EPROMs."""
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Prepare checked reference ROM and synthetic disk media.
# Structure: obtain_archive() fetches the pinned public disk ZIP; verify()
# checks data and write_or_verify()/publish_verified() preserve existing
# matching files. main() validates the EPROMs and assembles interleaved ROM
# byte lanes.
import argparse, hashlib, os, tempfile, zipfile
from pathlib import Path
from urllib.parse import quote
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[1]
MEDIA = ROOT / "runtime/media"
ROM_CACHE = ROOT / "runtime/eproms"
BASE = "https://www.vaxbarn.com/pub/rom/Convex/"
ARCHIVE_NAME = "Convex-C1-public-synthetic-v7-xfoil.zip"
ARCHIVE_URL = "https://www.vaxbarn.com/pub/bits/convex/" + ARCHIVE_NAME
ARCHIVE_CACHE = ROOT / "runtime/downloads" / ARCHIVE_NAME
ARCHIVE_SIZE = 39822023
ARCHIVE_SHA = "0e6f170cba8e72115ec7e9314422faaddd02481bc94926684e25f584bf6cb32a"
DISK_PINS = {
    "boot.bin": (16896, "27d8f10df33be70f2c02e5a1852678b4ce2421e13eb1cb0e499124e9f65ddf08"),
    "cop.bin": (32, "a2b57ff6de81b0d7a2d71abf0353485759ffcccc48c3b001c265344072975189"),
    "da0.img": (436203520, "226972bfc86f3e3ada6e0912d4a57ebddf33ff249bba0a4053ef5430d691d3bb"),
    "da1.img": (436203520, "f2558ea95dcf7dc8802cfbaf795d29fbedcfc72d47aa20d8d4f2432de0bd423a"),
    "spu.img": (17694720, "317d0fe2b9d63933ae1bab338c1028bb7a5de5d5cb9510aa416351c1bcd7c7e1"),
}
ROM_PINS = {
    "Convex C1 IOP U021P2.bin": "e80c858b8cd9fee4fb0073d7c35f9d0bbc13b1dfe18eec9c72e0aeb74b3fefdb",
    "Convex C1 IOP U039P2.bin": "39d0eb130184cd149f3a8e89247064591755ab6455196963bd1d42591d082aa5",
    "Convex C1 SPU U011W6 - 181-030003-123 - 1988-10-24.bin": "989c8286b9924bb5183ac16ed9291edc815bedccdc6935eab9c81071e9fce51d",
    "Convex C1 SPU U011X3 - 181-030004-123 - 1988-10-24.bin": "50d2ceb519ad7603e1f53c01e107170aa80c3c3d0541c2a6cb7c8b900a49452a",
    "Convex C1 SPU U028W6 - 181-030005-123 - 1988-10-24.bin": "797108b5d4d27fab1c84ace3d47c8e8c335c0fd9ac84ae4ecf279ad97c6271ee",
    "Convex C1 SPU U028X3 - 181-030006-123 - 1988-10-24.bin": "a58fb7cc26e02e72271a6ea915999119b6c3363d6587a0afc103273e5ab2e316",
}
SPU_PIN = "d4b4f3a011425ce5850f476532ab29133f009d9f1a35cafac85261798c73333e"


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def verify(path, size, sha):
    if path.stat().st_size != size or digest(path) != sha:
        raise ValueError(f"{path.name}: unexpected length or SHA-256")


def write_or_verify(path, data, sha):
    if hashlib.sha256(data).hexdigest() != sha:
        raise ValueError(f"{path.name}: assembly checksum mismatch")
    if path.exists():
        verify(path,len(data),sha)
    else:
        with path.open("xb") as f:
            f.write(data)


def publish_verified(path, size, sha, source):
    """Stage and verify a bounded stream, then publish without overwriting.

    Use a temporary file in the same directory and an exclusive hard link so
    a failed download/extraction or concurrent run cannot leave a partial image.
    Existing media is checked, never replaced; the temporary file is deleted.
    """
    if path.exists():
        verify(path, size, sha)
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, prefix=path.name+".",
                                         suffix=".part", delete=False) as out:
            tmp = Path(out.name)
            remaining = size
            while remaining:
                chunk = source.read(min(1024*1024, remaining))
                if not chunk:
                    raise ValueError(f"{path.name}: truncated stream")
                out.write(chunk)
                remaining -= len(chunk)
            if source.read(1):
                raise ValueError(f"{path.name}: stream exceeds pinned length")
        verify(tmp, size, sha)
        try:
            os.link(tmp, path)
        except FileExistsError:
            verify(path, size, sha)
    finally:
        if tmp is not None:
            tmp.unlink(missing_ok=True)


def obtain_archive(archive, offline):
    if archive is not None:
        verify(archive, ARCHIVE_SIZE, ARCHIVE_SHA)
        return archive
    if ARCHIVE_CACHE.exists():
        verify(ARCHIVE_CACHE, ARCHIVE_SIZE, ARCHIVE_SHA)
        return ARCHIVE_CACHE
    if offline:
        raise FileNotFoundError(f"Missing cached synthetic archive: {ARCHIVE_CACHE}")
    print("Downloading pinned synthetic disk archive from", ARCHIVE_URL, flush=True)
    with urlopen(Request(ARCHIVE_URL, headers={"User-Agent":"Convex-C1-setup/1.0"}), timeout=120) as response:
        if response.geturl() != ARCHIVE_URL:
            raise ValueError("redirected synthetic disk download")
        publish_verified(ARCHIVE_CACHE, ARCHIVE_SIZE, ARCHIVE_SHA, response)
    return ARCHIVE_CACHE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive",type=Path,help="optional local copy of the exact public synthetic ZIP; default downloads/caches it")
    parser.add_argument("--offline",action="store_true",help="use only a verified local/cached archive and all six cached EPROMs; no network")
    args = parser.parse_args()
    archive = obtain_archive(args.archive, args.offline)
    MEDIA.mkdir(parents=True,exist_ok=True)
    ROM_CACHE.mkdir(parents=True,exist_ok=True)
    fw=MEDIA/"iop-firmware";fw.mkdir(exist_ok=True)
    with zipfile.ZipFile(archive) as z:
        expected = set(DISK_PINS) | {"SHA256SUMS"}
        if len(z.namelist()) != len(expected) or set(z.namelist()) != expected:
            raise ValueError("unexpected archive members")
        for name,(size,sha) in DISK_PINS.items():
            dest=MEDIA/name
            if z.getinfo(name).file_size!=size:raise ValueError(f"{name}: wrong declared size")
            if not dest.exists():
                with z.open(name) as src:
                    publish_verified(dest,size,sha,src)
            verify(dest,size,sha)
    roms={}
    for name,sha in ROM_PINS.items():
        dest=ROM_CACHE/name
        if not dest.exists():
            if args.offline:raise FileNotFoundError(dest)
            with urlopen(Request(BASE+quote(name),headers={"User-Agent":"Convex-C1-setup/1.0"}),timeout=60) as r:
                if r.geturl()!=BASE+quote(name):
                    raise ValueError("redirected ROM download")
                data=r.read(8193)
            if len(data)!=8192:raise ValueError(f"{name}: wrong ROM size")
            write_or_verify(dest,data,sha)
        verify(dest,8192,sha)
        roms[name.split()[3]]=dest.read_bytes()
    # Two 16 KiB banks; W6/X3 select bank, U011/U028 carry even/odd byte lanes.
    # This yields reset SSP 0x00080000, PC 0x00000400; assembled SHA is pinned.
    spu=b"".join(bytes(pair) for a,b in (("U011W6","U028W6"),("U011X3","U028X3"))
                 for pair in zip(roms[a],roms[b]))
    write_or_verify(MEDIA/"spu-rom.bin",spu,SPU_PIN)
    # IOP U039P2 is even, U021P2 odd; pass separate chips to the core.
    io_pins = {"iop-even.bin":ROM_PINS["Convex C1 IOP U039P2.bin"],"iop-odd.bin":ROM_PINS["Convex C1 IOP U021P2.bin"]}
    for name,chip in (("iop-even.bin","U039P2.bin"),("iop-odd.bin","U021P2.bin")):
        write_or_verify(fw/name,roms[chip],io_pins[name])
    # Generate check lists once. Preserve matching existing files on subsequent runs.
    for path, text in ((MEDIA/"SHA256SUMS", "".join(f"{sha}  {n}\n" for n,(_,sha) in DISK_PINS.items())+f"{SPU_PIN}  spu-rom.bin\n"),
                       (fw/"SHA256SUMS", "".join(f"{sha}  {n}\n" for n,sha in io_pins.items()))):
        if path.exists():
            # Accept older Windows CRLF check lists without replacing them.
            if path.read_text(encoding="ascii") != text:
                raise ValueError(f"{path.name}: existing check list differs")
        else:
            data = text.encode("ascii")
            write_or_verify(path, data, hashlib.sha256(data).hexdigest())
    print("Verified synthetic runtime disk media and six EPROM dumps at",MEDIA)
if __name__=="__main__":
    main()
