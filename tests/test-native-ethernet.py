#!/usr/bin/env python3
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Real guest Ethernet regression on a private Linux namespace.
# Structure: require_empty_namespace() and setup() establish a virtual pair;
# the console harness drives genuine guest commands, a local TCP peer
# exchanges markers, and offline capture validation proves ARP/ICMP/TCP.
"""Test native C1 Ethernet with a real guest and a private Linux network.

Run on Linux or WSL Ubuntu with iproute2, ethtool, tcpdump, ping, Python and libpcap.
The launcher makes a new network namespace before creating any virtual
interfaces. No host interface, bridge, forwarding, DNS or external route is
used. The guest uses the pinned demonstration media in overlay mode.
"""
import argparse
import ipaddress
import json
import os
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import pwd
import queue
import re
import secrets
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
spec = spec_from_file_location("cold_test", HERE / "test-native-cold.py")
cold_test = module_from_spec(spec)
spec.loader.exec_module(cold_test)

EMU, PEER = "c1emu", "c1peer"
GUEST_IP, PEER_IP, PORT = "192.0.2.2", "192.0.2.1", 8080
GUEST_MAC, PEER_MAC = "02:00:00:c1:00:02", "02:00:00:c1:00:01"
HOST_IF_MAC = "02:00:00:c1:00:fe"
PROBE = b"C1_GUEST_ETHERNET_PROBE"
READY = b"C1_PRIVATE_PEER_READY"
ROOT_PROMPT = rb"(?:^|[\r\n])c1# $"

def run(*cmd, **kwargs):
    return subprocess.run(cmd, check=True, **kwargs)

def ip_json(*args):
    return json.loads(run("ip", "-j", *args, stdout=subprocess.PIPE, text=True).stdout)

def netns():
    return os.readlink("/proc/self/ns/net")

def require_empty_namespace(parent_netns):
    # This check happens BEFORE any interface is created or capture is opened.
    if not parent_netns or netns() == parent_netns:
        raise RuntimeError("Not in a new private network namespace")
    links = ip_json("link", "show")
    if len(links) != 1 or links[0].get("ifname") != "lo" or "UP" in links[0].get("flags", []):
        raise RuntimeError("Private namespace must initially contain only down loopback")
    for af in ("-4", "-6"):
        if ip_json(af, "route", "show", "table", "all"):
            raise RuntimeError("Private namespace unexpectedly has routes")
    print("Verified fresh private network namespace; only down loopback, no routes.", flush=True)

def setup():
    run("ip", "link", "add", EMU, "type", "veth", "peer", "name", PEER)
    run("ip", "link", "set", "dev", EMU, "address", HOST_IF_MAC)
    run("ip", "link", "set", "dev", PEER, "address", PEER_MAC)
    # A virtual peer can expose CHECKSUM_PARTIAL TCP frames to pcap before
    # the physical adapter would complete the checksum. Make this disposable
    # peer actually emit wire-format frames; never repair protocol checksums
    # in the emulator or modify an interface outside the private namespace.
    run("ethtool", "-K", PEER, "tx", "off", "tso", "off", "gso", "off", "gro", "off")
    for name in ("lo", EMU, PEER):
        run("ip", "link", "set", "dev", name, "up")
    run("ip", "addr", "add", PEER_IP + "/24", "dev", PEER)
    if {x["ifname"] for x in ip_json("link", "show")} != {"lo", EMU, PEER}:
        raise RuntimeError("Unexpected network interface")
    for af in ("-4", "-6"):
        for route in ip_json(af, "route", "show", "table", "all"):
            if route.get("dst") == "default":
                raise RuntimeError("A default route appeared in the private namespace")
    if any(link.get("addr_info") for link in ip_json("-4", "addr", "show", "dev", EMU)):
        raise RuntimeError("Emulator's host-side Ethernet interface acquired an IP address")
    print(f"Private veth {EMU}<->{PEER}; peer {PEER_IP}/24, guest {GUEST_IP}/24, no default route.", flush=True)

class Peer(socketserver.TCPServer):
    allow_reuse_address = True
    def __init__(self):
        self.marker = b"C1_REAL_TCP_REPLY_" + secrets.token_hex(12).encode("ascii")
        self.request_received = threading.Event()
        self.error = None
        self.peer_address = None
        super().__init__((PEER_IP, PORT), Handler)

class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        try:
            self.request.settimeout(20)
            self.request.sendall(READY + b"\r\n")
            data = bytearray()
            while PROBE not in data and len(data) < 4096:
                chunk = self.request.recv(1024)
                if not chunk:
                    break
                data.extend(chunk)
            if PROBE not in data:
                raise RuntimeError("Test peer did not receive complete guest marker")
            self.server.peer_address = self.client_address[0]
            self.request.sendall(self.server.marker + b"\r\n")
            self.server.request_received.set()
        except (OSError, RuntimeError) as exc:
            self.server.error = str(exc)
            self.server.request_received.set()

class Guest:
    def __init__(self, process, timeout):
        self.process = process
        self.deadline = time.monotonic() + timeout
        self.chunks = queue.Queue()
        self.pending = b""
        self.transcript = bytearray()
        def reader():
            while True:
                block = process.stdout.read(4096)
                if not block:
                    break
                self.chunks.put(block)
            self.chunks.put(None)
        threading.Thread(target=reader, daemon=True).start()

    def send(self, data):
        if self.process.poll() is not None:
            raise RuntimeError(f"Native C1 exited {self.process.returncode}")
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def expect(self, pattern, seconds=60):
        deadline = min(self.deadline, time.monotonic() + seconds)
        if isinstance(pattern, bytes):
            pattern = re.compile(pattern)
        while time.monotonic() < deadline:
            match = pattern.search(self.pending)
            if match:
                result = self.pending[:match.end()]
                self.pending = self.pending[match.end():]
                return result
            try:
                block = self.chunks.get(timeout=min(0.5, max(0, deadline-time.monotonic())))
            except queue.Empty:
                continue
            if block is None:
                raise RuntimeError(f"Unexpected emulator EOF: {self.process.poll()}")
            self.transcript.extend(block)
            self.pending += block
            if len(self.transcript) > 1024*1024 or len(self.pending) > 256*1024:
                raise RuntimeError("Guest serial exceeded finite regression buffer")
        raise TimeoutError(f"Guest did not reach expected prompt {pattern.pattern!r}")

    def command(self, command, seconds=60):
        self.send(command.encode("ascii") + b"\r")
        return self.expect(ROOT_PROMPT, seconds)

    def boot(self, timeout):
        actual = self.expect(rb"login: $", timeout)
        milestones = [b"123456789ABC", b"Convex-1 Front Panel", b"(fp)> boot",
                      b"SPU UNIX boot sp1", b": dk(1,0)unix", b"SPU Unix (Generated:",
                      b"SPU Unix booted", b"(spu)> /mnt/os/boot", b"Booting Convex UNIX",
                      b"CONVEX UNIX, RELEASE V7.1", b"login: "]
        offset = 0
        for token in milestones:
            found = actual.find(token, offset)
            if found < 0:
                raise RuntimeError(f"Missing authentic cold-boot milestone: {token!r}")
            offset = found + len(token)
        self.send(b"root\r")
        self.expect(rb"Password: ?$", 40)
        self.send(b"toor\r")
        self.expect(ROOT_PROMPT, 60)
        # This historical guest does not provide a modern `id` command.
        # The real root login and root shell prompt above are followed by
        # privileged interface configuration, which independently validates
        # the authenticated guest session. Also verify the guest's own MAC.
        if b"ex0: address = " + GUEST_MAC.encode() not in actual.lower():
            raise RuntimeError("Guest EXOS did not report the configured Ethernet MAC")
        print("Authentic cold SPU/IOP/Convex UNIX boot, root login and guest MAC verified.", flush=True)

    def configure(self, interface):
        table = self.command("/usr/ucb/netstat -i")
        if not interface:
            # Standard netstat columns start with the actual interface name.
            names = set()
            for line in table.splitlines():
                m = re.match(rb"^([a-zA-Z][a-zA-Z0-9]*\d+)\*?\s+", line)
                if m and not m.group(1).lower().startswith((b"lo", b"sl", b"ppp")):
                    names.add(m.group(1).decode("ascii"))
            if len(names) != 1:
                raise RuntimeError(f"Could not identify unique EXOS interface: {sorted(names)!r}; specify --guest-interface")
            interface = names.pop()
        if not re.fullmatch(r"[A-Za-z][A-Za-z0-9]{0,15}", interface):
            raise RuntimeError("Invalid guest interface name")
        self.command(f"/etc/ifconfig {interface} inet {GUEST_IP} netmask 255.255.255.0 up")
        status = self.command(f"/etc/ifconfig {interface}")
        if GUEST_IP.encode() not in status:
            raise RuntimeError("Guest did not report configured private IPv4 address")
        print(f"Guest reports {interface} configured as {GUEST_IP}.", flush=True)

    def ping_peer(self, syntax):
        # Both supported historical styles are bounded; prefer the specified
        # exact syntax, otherwise try the old BSD positional count first.
        commands = {"legacy": f"/usr/etc/ping {PEER_IP} 56 3", "bsd": f"/usr/etc/ping -c 3 {PEER_IP}"}
        order = ["legacy", "bsd"] if syntax == "auto" else [syntax]
        for style in order:
            try:
                response = self.command(commands[style], 45)
            except TimeoutError:
                self.send(b"\x03")
                response = self.expect(ROOT_PROMPT, 30)
            if re.search(rb"bytes from\s+" + re.escape(PEER_IP.encode()), response, re.I):
                print("Guest-to-peer real ICMP echo replies verified.", flush=True)
                return
            if re.search(rb"\b[1-9]\d*\s+(?:packets?\s+)?received\b", response, re.I):
                print("Guest-to-peer real ICMP receive count verified.", flush=True)
                return
        raise RuntimeError("Guest ping failed or syntax unsupported; specify --guest-ping-syntax if necessary")

    def tcp(self, server):
        self.send(f"/usr/ucb/telnet {PEER_IP} {PORT}\r".encode("ascii"))
        self.expect(re.escape(READY), 60)
        self.send(PROBE + b"\r")
        self.expect(re.escape(server.marker), 60)
        if not server.request_received.wait(5) or server.error or server.peer_address != GUEST_IP:
            raise RuntimeError(f"TCP peer did not verify guest request: {server.error!r}, {server.peer_address!r}")
        self.expect(ROOT_PROMPT, 60)
        print("Genuine guest telnet TCP request and independent peer reply verified.", flush=True)

def native_command(args):
    command = [str(args.exe), "--media", str(args.media), "--overlay", "--profile", "secure",
               "--ethernet", EMU, "--ethernet-mac", GUEST_MAC, "--max-cycles", str(args.max_cycles)]
    if args.fast:
        command.append("--fast")
    if args.run_as:
        user = pwd.getpwnam(args.run_as)
        if user.pw_uid == 0:
            raise RuntimeError("--run-as must select a non-root user")
        # No persistent setcap on the executable; only this child can use raw
        # sockets, in a namespace with exactly the isolated veth pair.
        command = ["setpriv", f"--reuid={user.pw_uid}", f"--regid={user.pw_gid}",
                   "--clear-groups", "--inh-caps=+net_raw", "--ambient-caps=+net_raw",
                   "--bounding-set=-all,+net_raw", *command]
    return command

def stop_process(process, signal_number=signal.SIGTERM):
    if process.poll() is None:
        process.send_signal(signal_number)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=10)

def wait_capture(proc, err_path):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"tcpdump failed: {err_path.read_text(errors='replace')[-1000:]}")
        if "listening on " + PEER in err_path.read_text(errors="replace"):
            return
        time.sleep(0.1)
    raise RuntimeError("Private peer packet capture did not become ready")

def read_pcap(path):
    """Read only our temporary private Ethernet capture, not host traffic."""
    with path.open("rb") as f:
        header = f.read(24)
        if len(header) != 24:
            raise RuntimeError("Incomplete pcap header")
        endian = {b"\xd4\xc3\xb2\xa1":"<", b"\xa1\xb2\xc3\xd4":">",
                  b"\x4d\x3c\xb2\xa1":"<", b"\xa1\xb2\x3c\x4d":">"}.get(header[:4])
        if not endian or struct.unpack_from(endian+"I", header, 20)[0] & 0xffff != 1:
            raise RuntimeError("Expected classic Ethernet pcap")
        count = 0
        while True:
            rh = f.read(16)
            if not rh:
                return
            if len(rh) != 16:
                raise RuntimeError("Truncated pcap record")
            _, _, size, original = struct.unpack(endian+"IIII", rh)
            if not 14 <= size <= 65535 or original != size:
                raise RuntimeError("Unexpected truncated/oversize frame in capture")
            packet = f.read(size)
            if len(packet) != size:
                raise RuntimeError("Truncated pcap frame")
            count += 1
            if count > 10000:
                raise RuntimeError("Unexpected excessive traffic in isolated regression")
            yield packet

def verify_capture(path, marker):
    arp, icmp = set(), set()
    guest, peer = ipaddress.IPv4Address(GUEST_IP).packed, ipaddress.IPv4Address(PEER_IP).packed
    gmac = bytes.fromhex(GUEST_MAC.replace(":", ""))
    pmac = bytes.fromhex(PEER_MAC.replace(":", ""))
    directions = {(guest, peer), (peer, guest)}
    syn, synack, ack = set(), set(), set()
    payload = {}
    tcp_observed = []
    for frame in read_pcap(path):
        dstmac, srcmac, etype = frame[:6], frame[6:12], struct.unpack_from(">H", frame, 12)[0]
        if etype == 0x0806 and len(frame) >= 42:
            htype, ptype, hlen, plen, op = struct.unpack_from(">HHBBH", frame, 14)
            if (htype, ptype, hlen, plen) != (1, 0x0800, 6, 4):
                continue
            sender_mac, src, dst = frame[22:28], frame[28:32], frame[38:42]
            if (src, dst) in directions and sender_mac == srcmac == (gmac if src == guest else pmac):
                arp.add((src, dst, op))
        if etype != 0x0800 or len(frame) < 34:
            continue
        ip = frame[14:]
        ihl = (ip[0] & 15)*4
        size = struct.unpack_from(">H", ip, 2)[0]
        if ip[0] >> 4 != 4 or ihl < 20 or size > len(ip) or size < ihl:
            continue
        src, dst = ip[12:16], ip[16:20]
        if (src, dst) not in directions:
            continue
        if srcmac != (gmac if src == guest else pmac) or dstmac != (pmac if dst == peer else gmac):
            continue
        body = ip[ihl:size]
        if ip[9] == 1 and len(body) >= 8 and body[0] in (0, 8):
            icmp.add((src, dst, body[0]))
        if ip[9] != 6 or len(body) < 20:
            continue
        sport, dport = struct.unpack_from(">HH", body)
        if not ((src == guest and dport == PORT) or (src == peer and sport == PORT)):
            continue
        conn = sport if src == guest else dport
        flags = body[13]
        if src == guest and flags & 0x12 == 0x02:
            syn.add(conn)
        if src == peer and flags & 0x12 == 0x12:
            synack.add(conn)
        if src == guest and flags & 0x10 and not flags & 0x02:
            ack.add(conn)
        tcp_observed.append((conn, "guest->peer" if src == guest else "peer->guest", flags, len(body)))
        offset = (body[12] >> 4)*4
        if 20 <= offset <= len(body):
            flow = payload.setdefault(conn, {(guest, peer): bytearray(), (peer, guest): bytearray()})
            flow[(src, dst)].extend(body[offset:])
    expected_arp = {(guest, peer, 1), (peer, guest, 2), (peer, guest, 1), (guest, peer, 2)}
    expected_icmp = {(guest, peer, 8), (peer, guest, 0), (peer, guest, 8), (guest, peer, 0)}
    if not expected_arp <= arp:
        raise RuntimeError("Private capture lacks both ARP request/reply directions")
    if not expected_icmp <= icmp:
        raise RuntimeError("Private capture lacks both ICMP echo directions")
    complete = syn & synack & ack
    if not complete:
        raise RuntimeError(f"Private capture lacks a real TCP three-way handshake; observed {tcp_observed!r}")
    if not any(PROBE in payload[conn][(guest, peer)] and marker in payload[conn][(peer, guest)]
               for conn in complete if conn in payload):
        raise RuntimeError(f"Private capture lacks bidirectional TCP application payload; observed {tcp_observed!r}")
    print("Private wire capture confirms ARP resolution and ICMP in both directions, TCP handshake and payload.", flush=True)

def inside(args):
    require_empty_namespace(args._parent_netns)
    if not args.mechanics_only:
        if args.media is None:
            raise RuntimeError("--media is required")
        args.media = args.media.resolve(strict=True)
        args.exe = args.exe.resolve(strict=True)
        cold_test.verify_media(args.media)
    setup()
    with Peer() as server:
        server_thread = threading.Thread(target=server.serve_forever, daemon=True)
        server_thread.start()
        try:
            if args.mechanics_only:
                # A local socket in the isolated namespace checks server
                # startup/marker protocol only; no emulator or pcap capture.
                with socket.create_connection((PEER_IP, PORT), timeout=5) as s:
                    received = bytearray()
                    while READY not in received:
                        block = s.recv(1024)
                        if not block:
                            raise RuntimeError("Private marker server closed early")
                        received.extend(block)
                    s.sendall(PROBE + b"\r\n")
                    while server.marker not in received:
                        block = s.recv(1024)
                        if not block:
                            raise RuntimeError("Private marker server closed early")
                        received.extend(block)
                if not server.request_received.wait(5) or server.error:
                    raise RuntimeError("Private marker server failed")
                print("PASS namespace/veth/marker-server setup mechanics only; no guest Ethernet tested.", flush=True)
                return
            with tempfile.TemporaryDirectory(prefix="c1-ethernet-test-") as directory:
                directory = Path(directory)
                capture, capture_err = directory/"private.pcap", directory/"tcpdump.txt"
                with capture_err.open("wb") as err, subprocess.Popen(
                    ["tcpdump", "-n", "-U", "--immediate-mode", "-s", "0", "-i", PEER, "-y", "EN10MB", "-w", str(capture),
                     "arp or icmp or tcp port " + str(PORT)],
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err) as cap:
                    try:
                        wait_capture(cap, capture_err)
                        with (directory/"native-status.txt").open("w+b") as native_err, subprocess.Popen(
                            native_command(args), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=native_err, bufsize=0) as proc:
                            guest = Guest(proc, args.timeout)
                            try:
                                guest.boot(args.timeout)
                                guest.configure(args.guest_interface)
                                guest.ping_peer(args.guest_ping_syntax)
                                # Force reverse ARP independently of the guest's
                                # earlier ARP; this affects only the test peer.
                                for entry in ip_json("neigh", "show", "dev", PEER):
                                    if entry.get("dst") == GUEST_IP:
                                        run("ip", "neigh", "del", GUEST_IP, "dev", PEER)
                                        break
                                result = run("ping", "-n", "-I", PEER, "-c", "3", "-W", "3", GUEST_IP,
                                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=20)
                                print("Peer-to-guest real ICMP echo replies verified:", result.stdout.splitlines()[-2], flush=True)
                                neighbors = ip_json("neigh", "show", "dev", PEER)
                                if not any(x.get("dst") == GUEST_IP and x.get("lladdr", "").lower() == GUEST_MAC for x in neighbors):
                                    raise RuntimeError("Peer did not resolve actual guest Ethernet MAC")
                                guest.tcp(server)
                                guest.send(b"\x1d")
                                if proc.wait(timeout=10) != 0:
                                    raise RuntimeError(f"Native C1 exited {proc.returncode}")
                                native_err.seek(0)
                                if f"[C1 Ethernet: {EMU}; guest MAC {GUEST_MAC}]".encode() not in native_err.read():
                                    raise RuntimeError("Native host did not log the selected interface and configured MAC")
                                print("Native host, guest console and independent peer agree on the guest MAC.", flush=True)
                            except Exception:
                                sys.stderr.buffer.write(guest.transcript[-4096:])
                                native_err.seek(0)
                                sys.stderr.buffer.write(native_err.read()[-4096:])
                                raise
                            finally:
                                stop_process(proc)
                    finally:
                        # Short successful TCP exchanges can finish before a
                        # capture buffer's timer fires. Immediate-mode plus
                        # this bounded drain allows all test packets to reach
                        # tcpdump before its normal SIGINT flush/close.
                        time.sleep(1)
                        stop_process(cap, signal.SIGINT)
                try:
                    verify_capture(capture, server.marker)
                except RuntimeError:
                    # Only this disposable namespace's peer capture is read.
                    # A summary aids diagnosis without preserving captured data.
                    summary = run("tcpdump", "-nn", "-e", "-r", str(capture), "tcp", stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True).stdout
                    print("Private test TCP capture summary:\n" + summary, flush=True)
                    raise
        finally:
            server.shutdown()
            server_thread.join(timeout=5)
            if not args.mechanics_only:
                cold_test.verify_media(args.media)
    print("PASS native C1 real Ethernet/ARP/ICMP/TCP, pinned base media unchanged.", flush=True)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--media", type=Path, help="Pinned reference synthetic media directory")
    parser.add_argument("--exe", type=Path, default=HERE.parent/"runtime/build/native/c1-native")
    parser.add_argument("--guest-interface", default="ex0", help="Actual Convex UNIX EXOS interface name (default ex0); empty string auto-detects with netstat -i")
    parser.add_argument("--guest-ping-syntax", choices=("auto", "legacy", "bsd"), default="legacy")
    parser.add_argument("--timeout", type=int, default=1800, help="Overall guest serial wall-time budget, seconds")
    parser.add_argument("--max-cycles", type=int, default=15000000000)
    parser.add_argument("--fast", action="store_true", help="Unpaced emulator test; omit for normal guest clock rate")
    parser.add_argument("--run-as", help="Optional non-root local account for emulator; retains only CAP_NET_RAW")
    parser.add_argument("--mechanics-only", action="store_true", help="Test isolated namespace/veth/marker server only")
    parser.add_argument("--_parent-netns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if sys.platform != "linux" or os.geteuid() != 0:
        raise SystemExit("Run on Linux/WSL as root to create the isolated test network namespace.")
    if args._parent_netns:
        inside(args)
        return
    if not args.mechanics_only and args.media is None:
        parser.error("--media is required")
    # Child learns the parent's namespace identity and must prove separation
    # before doing any network configuration or opening a capture interface.
    result = subprocess.run(["unshare", "--net", "--", sys.executable, str(Path(__file__).resolve()),
                             *sys.argv[1:], "--_parent-netns", netns()])
    raise SystemExit(result.returncode)

if __name__ == "__main__":
    main()
