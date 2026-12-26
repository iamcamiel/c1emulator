# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Static browser application and bounded guest-media HTTP
# server.
# Structure: safe_open() and the Media class validate files and bounded block
# I/O. Handler.do_GET()/do_POST() enforce host/origin and route policy, while
# make_server() and main() configure the HTTP server.
"""Public HTTPS C1 browser server, behind Traefik. No endpoint can mutate or select media files."""
import argparse
from collections import deque
from hashlib import sha256
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import stat
import threading
import time
from feedback import Feedback

PREFIX = "/fixture-blocks/v1"
SECTOR_BYTES = 512
MAX_SECTORS = 128
R4_SIZES = {
    "spu.img": 17_694_720, "da0.img": 436_203_520, "da1.img": 436_203_520,
    "boot.bin": 16_896, "cop.bin": 32, "spu-rom.bin": 32_768,
    "iop-even.bin": 8_192, "iop-odd.bin": 8_192,
}
IOP_FIRMWARE = frozenset({"iop-even.bin", "iop-odd.bin"})
DISKS = {"spu": "spu.img", "da0": "da0.img", "da1": "da1.img"}
BOOT = {"/boot/boot.bin": "boot.bin", "/boot/cop.bin": "cop.bin", "/boot/spu-rom.bin": "spu-rom.bin",
        "/boot/iop-even.bin": "iop-even.bin", "/boot/iop-odd.bin": "iop-odd.bin"}
BLOCK = re.compile(re.escape(PREFIX) + r"/(spu|da0|da1)/([0-9a-f]{64})/"
                   r"(0|[1-9][0-9]{0,8})/([1-9][0-9]{0,2})")
PIN = re.compile(r"([0-9a-f]{64}) [ *](\S+)")
TOKEN = re.compile(r"[A-Za-z0-9_-]{32,128}")
AUTH_COOKIE = "c1browser_r4_access"
HOST = re.compile(r"([0-9.]+):([0-9]{1,5})")
ASSET = re.compile(r"[A-Za-z0-9_.-]+\.(?:html|css|js|mjs|wasm|svg|png|woff2|bin|gz|txt)")
DEFAULT_ASSETS = (
    "core-config.mjs", "index.html", "style.css", "app.js", "xterm-v6.mjs",
    "xterm-v6.css", "xterm-license.txt", "local-console.mjs", "worker.mjs",
    "runner.mjs", "disk_blocks.mjs", "c1-core.wasm", "feedback.mjs",
    "cabinet.png", "grille.png", "keyswitch.png",
)
SNAPSHOT_ASSET = re.compile(r"boot-lit-(?:snapshots\.mjs|(?:spu|unix)(?:-[0-9]{3}\.gz|\.bin))")

TYPE = {".html": "text/html; charset=utf-8", ".css": "text/css; charset=utf-8",
        ".js": "text/javascript; charset=utf-8", ".mjs": "text/javascript; charset=utf-8",
        ".wasm": "application/wasm", ".svg": "image/svg+xml",
        ".png": "image/png", ".woff2": "font/woff2", ".bin": "application/octet-stream", ".gz": "application/gzip", ".txt": "text/plain; charset=utf-8"}

def json_bytes(value):
    return json.dumps(value, separators=(",", ":"), sort_keys=True).encode()

def identity(s):
    return s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns

def safe_open(path):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError(f"{path.name}: expected a regular file")
        return fd
    except BaseException:
        os.close(fd)
        raise

class Media:
    def __init__(self, directory, pins_file, *, sizes=R4_SIZES):
        self.fds = {}
        self.hashes = {}
        self.identities = {}
        self.sizes = dict(sizes)
        if self.sizes.keys() != R4_SIZES.keys():
            raise ValueError("Invalid media filename list")
        if any(self.sizes[n] < 512 or self.sizes[n] % 512 for n in DISKS.values()):
            raise ValueError("Invalid disk geometry")
        pins = {}
        firmware_path = Path(directory) / "iop-firmware"
        for root, pin_path, allowed in (
            (Path(directory), Path(pins_file), R4_SIZES.keys()-IOP_FIRMWARE),
            (firmware_path, firmware_path / "SHA256SUMS", IOP_FIRMWARE),
        ):
            for row in pin_path.read_text(encoding="ascii").splitlines():
                match = PIN.fullmatch(row)
                if not match:
                    raise ValueError("Malformed trusted checksum file")
                digest, name = match.groups()
                if name not in allowed or name in pins:
                    raise ValueError("Unexpected or duplicate entry in trusted checksum file")
                pins[name]=(digest, root)
        if pins.keys() != R4_SIZES.keys():
            raise ValueError("Trusted checksum file must pin all eight cold-start media files")
        try:
            for name in sorted(pins):
                pin, base = pins[name]
                fd = self.fds[name] = safe_open(base / name)
                before = os.fstat(fd)
                if before.st_size != self.sizes[name]:
                    raise ValueError(f"{name}: wrong R4 size")
                digest = sha256()
                for offset in range(0, before.st_size, 1024 * 1024):
                    length = min(1024 * 1024, before.st_size - offset)
                    b = os.pread(fd, length, offset)
                    if len(b) != length:
                        raise ValueError(f"{name}: short verification read")
                    digest.update(b)
                self.identities[name] = identity(before)
                if identity(os.fstat(fd)) != self.identities[name] or not hmac.compare_digest(digest.hexdigest(), pin):
                    raise ValueError(f"{name}: SHA-256 does not match trusted R4 pin")
                self.hashes[name] = pin
        except BaseException:
            self.close()
            raise
        self.manifest = json_bytes({
            "protocol": 1, "maxSectorsPerRequest": MAX_SECTORS,
            "disks": {disk: {"version": self.hashes[name], "sha256": self.hashes[name],
                             "sectorSize": SECTOR_BYTES, "sectorCount": self.sizes[name] // SECTOR_BYTES}
                      for disk, name in DISKS.items()},
        })

    def read(self, name, offset, length):
        fd = self.fds[name]
        if identity(os.fstat(fd)) != self.identities[name]:
            raise OSError("Pinned base changed")
        b = os.pread(fd, length, offset)
        if len(b) != length or identity(os.fstat(fd)) != self.identities[name]:
            raise OSError("Pinned base changed during read")
        return b

    def close(self):
        for fd in self.fds.values():
            os.close(fd)
        self.fds.clear()

class Access:
    def __init__(self, code_file, ttl=10800, clock=time.monotonic):
        secret = Path(code_file).read_text(encoding="ascii").rstrip("\r\n")
        if not TOKEN.fullmatch(secret):
            raise ValueError("Access code must be a high-entropy URL-safe token of 32–128 characters")
        if not 1 <= ttl <= 86400:
            raise ValueError("Invalid access lifetime")
        self.digest = sha256(secret.encode()).digest()
        self.ttl = ttl
        self.clock = clock
        self.sessions = {}
        self.limits = deque()
        self.lock = threading.Lock()

    def authorize_token(self, raw_cookie, authority):
        if not raw_cookie or len(raw_cookie) > 4096:
            return False
        candidates = [
            value for name, sep, value in (x.strip().partition("=") for x in raw_cookie.split(";"))
            if sep and name == AUTH_COOKIE
        ]
        if len(candidates) != 1 or not TOKEN.fullmatch(candidates[0]):
            return False
        key = sha256(candidates[0].encode()).digest()
        with self.lock:
            binding = self.sessions.get(key)
            if not binding:
                return False
            if binding[1] <= self.clock():
                self.sessions.pop(key, None)
                return False
            return binding[0] == authority

    def unlock(self, code, authority, address):
        with self.lock:
            now = self.clock()
            # Limit failed attempts across aliases and clients, but never block
            # a valid high-entropy token after someone else has tried guessing.
            while self.limits and self.limits[0][0] <= now - 60:
                self.limits.popleft()
            correct = isinstance(code, str) and TOKEN.fullmatch(code) and hmac.compare_digest(
                self.digest, sha256(code.encode()).digest()
            )
            if not correct:
                if len(self.limits) >= 48 or sum(a == address for _, a in self.limits) >= 8:
                    return 429, None
                self.limits.append((now, address))
                return 401, None
            self.sessions = {key: value for key, value in self.sessions.items() if value[1] > now}
            if len(self.sessions) >= 256:
                self.sessions.pop(next(iter(self.sessions)))
            token = secrets.token_urlsafe(32)
            self.sessions[sha256(token.encode()).digest()] = (authority, now + self.ttl)
            return 200, token

class Handler(BaseHTTPRequestHandler):
    def setup(self):
        self.request.settimeout(8)
        super().setup()

    def log_message(self, fmt, *args):
        # Never log URL, Authorization, Cookie, or body (including malformed
        # requests). Application startup may log fixed addresses only.
        pass

    def log_error(self, fmt, *args):
        pass

    def send_error(self, code, message=None, explain=None):
        # Do not reflect a malformed request into the response.
        self.status(code)

    def send(self, code, payload=b"", *, type="application/json", token=None, version=None):
        self.send_response(code)
        self.send_header("Content-Type", type)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; "
                         "worker-src 'self'; connect-src 'self'; img-src 'self'; "
                         "style-src 'self' 'unsafe-inline'; frame-ancestors 'none'; "
                         "base-uri 'none'; form-action 'self'; object-src 'none'")
        if token:
            self.send_header("Set-Cookie",
                             f"{AUTH_COOKIE}={token}; Path=/; Max-Age={self.server.access.ttl}; HttpOnly; SameSite=Strict")
        if version:
            self.send_header("X-Fixture-Version", version)
        if code == 429:
            self.send_header("Retry-After", "60")
        if code == 405:
            self.send_header("Allow", "POST" if self.path == "/unlock" and self.server.access is not None else "GET")
        self.end_headers()
        if self.command != "HEAD" and payload:
            self.wfile.write(payload)

    def authority(self, *, post=False):
        headers = self.headers
        for key in ("Host", "Origin", "Sec-Fetch-Site", "Cookie", "Content-Length", "Transfer-Encoding"):
            if len(headers.get_all(key) or ()) > 1:
                return None
        host = headers.get("Host")
        if host not in self.server.hosts:
            return None
        address = ipaddress.ip_address(self.client_address[0])
        if not any(address in net for net in self.server.client_nets):
            return None
        # Plain HTTP is permitted only for an explicitly local loopback Host.
        expected = self.server.origins[host]
        origin = headers.get("Origin")
        if (origin is not None and origin != expected) or (post and origin != expected):
            return None
        fetch_site = headers.get("Sec-Fetch-Site")
        if fetch_site not in (None, "same-origin", "none"):
            # External links may navigate to the public HTML shell, not
            # fetch APIs, assets or disk blocks or embed the page in a frame.
            public_entry = (not post and self.server.access is None
                            and host == "c1.vaxbarn.com"
                            and self.command in ("GET", "HEAD")
                            and self.path in ("/", "/index.html")
                            and origin is None
                            and fetch_site in ("same-site", "cross-site")
                            and headers.get_all("Sec-Fetch-Mode") == ["navigate"]
                            and headers.get_all("Sec-Fetch-Dest") == ["document"])
            if not public_entry:
                return None
        if post and headers.get("Sec-Fetch-Site") not in (None, "same-origin"):
            return None
        return host

    def status(self, code, authorized=False, **kwargs):
        self.send(code, json_bytes({"authorized": authorized}), **kwargs)

    def do_GET(self):
        host = self.authority()
        if not host:
            self.status(403)
            return
        # No unlock in explicit LAN mode, but authority() above still checks
        # exact Host/Origin and a permitted private peer network for every read.
        authorized = self.server.access is None or self.server.access.authorize_token(self.headers.get("Cookie"), host)
        if self.path == "/browser-access":
            self.status(200, authorized)
            return
        if self.path == "/unlock":
            self.status(405)
            return
        if self.path == "/guest-help":
            if not authorized:
                self.status(401)
            elif self.server.guest_help is None:
                self.status(404)
            else:
                self.send(200, self.server.guest_help)
            return
        match = BLOCK.fullmatch(self.path)
        is_archive = self.path == PREFIX + "/manifest" or self.path.startswith(PREFIX + "/") or self.path.startswith("/boot/")
        if is_archive and not authorized:
            self.status(401)
            return
        try:
            if is_archive and self.headers.get("Range") is not None:
                self.status(400)
                return
            if self.path == PREFIX + "/manifest":
                self.send(200, self.server.media.manifest)
                return
            if self.path in BOOT:
                name = BOOT[self.path]
                self.send(200, self.server.media.read(name, 0, self.server.media.sizes[name]),
                          type="application/octet-stream")
                return
            if match:
                disk, version, first, count = match.groups()
                name = DISKS[disk]
                media = self.server.media
                if version != media.hashes[name]:
                    self.status(404)
                    return
                first, count = int(first), int(count)
                max_sectors = media.sizes[name] // SECTOR_BYTES
                if count > MAX_SECTORS or first >= max_sectors or count > max_sectors - first:
                    self.status(416)
                    return
                self.send(200, media.read(name, first * SECTOR_BYTES, count * SECTOR_BYTES),
                          type="application/octet-stream", version=version)
                return
        except OSError:
            self.status(503)
            return

        asset = self.server.static_routes.get(self.path)
        if asset:
            try:
                fd = safe_open(asset)
                try:
                    size = os.fstat(fd).st_size
                    if size > 16 * 1024 * 1024:
                        self.status(503)
                        return
                    payload = os.pread(fd, size, 0)
                    if len(payload) != size:
                        raise OSError("Static asset changed")
                finally:
                    os.close(fd)
            except (OSError, ValueError):
                self.status(404)
                return
            self.send(200, payload, type=TYPE[asset.suffix])
            return
        self.status(404)

    def do_POST(self):
        host = self.authority(post=True)
        if not host:
            self.status(403)
            return
        if self.path in {"/feedback/usage", "/feedback/transcript"} and self.server.feedback is not None:
            code = self.server.feedback.handle(self)
            if code == 204:
                self.send(204)
            else:
                self.status(code)
            return
        if self.path != "/unlock" or self.server.access is None:
            self.status(405)
            return
        # No transfer encoding, form posts, multipart operations or uploads.
        length = self.headers.get("Content-Length")
        if (self.headers.get("Transfer-Encoding") is not None or not length
            or not re.fullmatch(r"[1-9][0-9]{0,2}", length)
            or int(length) > 256 or self.headers.get_content_type() != "application/json"):
            self.status(400)
            return
        try:
            payload = self.rfile.read(int(length))
            if len(payload) != int(length):
                raise ValueError("incomplete body")
            obj = json.loads(payload)
            if not isinstance(obj, dict) or set(obj) != {"code"} or not isinstance(obj["code"], str):
                raise ValueError("invalid shape")
        except (ValueError, OSError):
            self.status(400)
            return
        code, token = self.server.access.unlock(obj["code"], host, self.client_address[0])
        self.status(code, code == 200, token=token)

    def deny(self):
        if not self.authority():
            self.status(403)
        else:
            self.status(405)
    do_HEAD = do_PUT = do_PATCH = do_DELETE = do_OPTIONS = do_TRACE = do_CONNECT = deny

class BrowserServer(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        pass

def make_server(bind, port, hosts, client_nets, media, access, static_root,
                assets=DEFAULT_ASSETS, guest_help=None):
    server = BrowserServer((bind, port), Handler)
    try:
        server.feedback = None
        server.hosts = frozenset(hosts or [f"127.0.0.1:{server.server_port}"])
        for host in server.hosts:
            match = HOST.fullmatch(host)
            if host != "c1.vaxbarn.com" and not (
                match and match.group(1) == "127.0.0.1" and int(match.group(2)) == server.server_port
                and ipaddress.IPv4Address(bind).is_loopback
            ):
                raise ValueError("Use exact public Host or loopback address and port")
        server.origins = {host: ("https://" if host=="c1.vaxbarn.com" else "http://") + host
                          for host in server.hosts}
        server.client_nets = tuple(ipaddress.IPv4Network(n) for n in client_nets)
        if not server.client_nets or not all(n.is_private for n in server.client_nets):
            raise ValueError("Client networks must be explicitly permitted private IPv4 ranges")
        server.media = media
        server.access = access
        server.guest_help = None
        if guest_help is not None:
            data = json.loads(Path(guest_help).read_text(encoding="utf-8"))
            if not isinstance(data, dict) or set(data) != {"root", "user"} or not all(
                isinstance(x, str) and 1 <= len(x) <= 64 and x.isascii() and x.isprintable()
                for x in data.values()
            ):
                raise ValueError("Invalid optional guest-help configuration")
            server.guest_help = json_bytes(data)
        names = set(assets) | {"index.html"}
        if not all(ASSET.fullmatch(n) and not n.startswith(".") for n in names):
            raise ValueError("Bad static asset allowlist")
        root = Path(static_root)
        # Only explicitly generated snapshot names, not arbitrary runtime files.
        snapshot_list = root / "boot-assets.txt"
        if snapshot_list.is_file():
            snapshot_names = snapshot_list.read_text(encoding="ascii").splitlines()
            if len(snapshot_names)>256 or not all(SNAPSHOT_ASSET.fullmatch(n) for n in snapshot_names):
                raise ValueError("Invalid generated snapshot allowlist")
            names.update(snapshot_names)
        server.static_routes = {"/" + name: root / name for name in names}
        server.static_routes["/"] = root / "index.html"
        return server
    except BaseException:
        server.server_close()
        raise

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--container-bind-all", action="store_true",
                        help="Allow a wildcard only inside a dedicated container with explicit published IPs")
    parser.add_argument("--port", type=int, default=18743)
    parser.add_argument("--host", action="append", default=[])
    parser.add_argument("--client-net", action="append", default=["127.0.0.0/8"])
    parser.add_argument("--media", type=Path, default=Path("runtime/media"))
    parser.add_argument("--pins", type=Path, default=Path("runtime/media/SHA256SUMS"))
    parser.add_argument("--code-file", type=Path, default=Path("runtime/access-code"))
    parser.add_argument("--lan-open", action="store_true",
                        help="Omit the access code; still enforce explicit private peer networks and exact Host/Origin")
    parser.add_argument("--static-root", type=Path, default=Path("src/app/static"))
    parser.add_argument("--asset", action="append", default=[])
    parser.add_argument("--guest-help-file", type=Path)
    parser.add_argument("--ttl", type=int, default=10800)
    parser.add_argument("--feedback-dir", type=Path)
    args = parser.parse_args()
    address = ipaddress.IPv4Address(args.bind)
    if address.is_unspecified:
        if not (args.container_bind_all and args.host and len(args.client_net) > 1):
            parser.error("Wildcard bind requires --container-bind-all, exact --host entries, and explicit --client-net")
    elif not address.is_private:
        parser.error("--bind must be a private or loopback IPv4 address")
    access = None if args.lan_open else Access(args.code_file, args.ttl)
    media = Media(args.media, args.pins)
    try:
        with make_server(args.bind, args.port, args.host, args.client_net, media, access,
                         args.static_root, [*DEFAULT_ASSETS, *args.asset], args.guest_help_file) as server:
            server.feedback = Feedback(args.feedback_dir) if args.feedback_dir else None
            print(f"Verified eight pinned C1 files. Browser service: {args.bind}:{server.server_port}", flush=True)
            server.serve_forever()
    finally:
        media.close()

if __name__ == "__main__":
    main()
