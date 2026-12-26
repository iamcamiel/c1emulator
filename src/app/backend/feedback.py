# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Anonymous usage summaries and optional feedback storage.
# Structure: Feedback.usage() aggregates validated daily counters and
# Feedback.share() accepts explicitly submitted plain-text reports.
# purge()/maintenance() expire session and report data; handle() selects
# allowed requests.
"""Store daily counters, and separate explicitly submitted plain-text reports."""
from collections import Counter, deque
from datetime import datetime, timezone
from pathlib import Path
import json
import os
import re
import secrets
import sqlite3
import threading
import time

ID = re.compile(r"[0-9a-f]{32}")
REPORT = re.compile(r"\d{8}T\d{12}Z-[0-9a-f]{16}\.txt")
MODES = {"local", "secure"}
FLAGS = {"fp", "spu", "unix", "diagnostic", "skip"}
WEEK = 7 * 86400
MAX_TEXT = 48_000
MAX_SESSION = 8 * 3600
BINS = (60, 300, 900, 1800, 3600)

class Feedback:
    def __init__(self, path):
        self.path = Path(path)
        self.reports = self.path / "transcripts"
        self.reports.mkdir(mode=0o700, exist_ok=True)
        self.lock = threading.Lock()
        self.sessions = {}
        self.posts = deque()
        self.shares = deque()
        self.db = sqlite3.connect(self.path / "usage.sqlite3", check_same_thread=False)
        self.db.execute("CREATE TABLE IF NOT EXISTS daily(day TEXT, metric TEXT, value INTEGER NOT NULL, PRIMARY KEY(day,metric)) WITHOUT ROWID")
        self.db.commit()
        self.purge()
        threading.Thread(target=self.maintenance, daemon=True).start()

    def purge(self):
        cutoff = time.time() - WEEK
        for p in self.reports.iterdir():
            if REPORT.fullmatch(p.name) and not p.is_symlink() and p.is_file() and p.stat().st_mtime < cutoff:
                p.unlink(missing_ok=True)
        now = time.monotonic()
        for key, session in list(self.sessions.items()):
            if session[2] < now - 20 * 60 or session[1] < now - MAX_SESSION:
                del self.sessions[key]

    def maintenance(self):
        while True:
            time.sleep(900)
            try:
                with self.lock:
                    self.purge()
            except OSError:
                continue

    def allow(self, queue, interval, cap):
        now = time.monotonic()
        while queue and queue[0] <= now - interval:
            queue.popleft()
        if len(queue) >= cap:
            return False
        queue.append(now)
        return True

    def usage(self, x):
        if not isinstance(x, dict) or set(x) != {"session", "mode", "seconds", "milestones"}:
            return 400
        sid, mode, seconds, flags = (x[k] for k in ("session","mode","seconds","milestones"))
        if (type(sid) is not str or not ID.fullmatch(sid) or type(mode) is not str or mode not in MODES
                or type(seconds) is not int or not 0 <= seconds <= MAX_SESSION
                or not isinstance(flags, list) or len(flags) > len(FLAGS)
                or any(type(f) is not str or f not in FLAGS for f in flags)):
            return 400
        flags = set(flags)
        now = time.monotonic()
        with self.lock:
            if not self.allow(self.posts, 60, 900):
                return 429
            previous = self.sessions.get(sid)
            delta = Counter()
            if previous is None:
                if len(self.sessions) >= 8192:
                    return 429
                if seconds > 5:  # no new session from a heartbeat after a restart
                    return 204
                previous = (datetime.now(timezone.utc).date().isoformat(), now, now, mode, 0, frozenset())
                delta.update(("sessions", mode + "_starts"))
            day, opened, _, original_mode, before, known = previous
            if original_mode != mode:
                return 400
            elapsed = max(before, min(seconds, int(now-opened)+5))
            if elapsed > before:
                delta["visible_seconds"] += elapsed - before
            for threshold in BINS:
                if before < threshold <= elapsed:
                    delta[f"visible_at_least_{threshold}s"] += 1
            delta.update(mode+"_"+f+"_sessions" for f in flags-known)
            if delta:
                with self.db:
                    self.db.executemany("INSERT INTO daily VALUES(?,?,?) ON CONFLICT(day,metric) DO UPDATE SET value=value+excluded.value",
                                        ((day, k, v) for k,v in delta.items()))
            self.sessions[sid] = (day, opened, now, mode, elapsed, flags | known)
            return 204

    def share(self, x):
        if not isinstance(x, dict) or set(x) != {"transcript"} or not isinstance(x["transcript"],str):
            return 400
        raw = x["transcript"].replace("\r\n","\n").replace("\r","\n")
        if not raw.strip() or any((ord(c)<32 and c not in "\n\t") or 127<=ord(c)<160 for c in raw):
            return 400
        try:
            data = raw.encode("utf-8")
        except UnicodeError:
            return 400
        if len(data) > MAX_TEXT:
            return 413
        with self.lock:
            self.purge()
            if not self.allow(self.shares,3600,30) or sum(1 for p in self.reports.iterdir() if REPORT.fullmatch(p.name)) >= 400:
                return 429
            name = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")+"-"+secrets.token_hex(8)+".txt"
            fd = os.open(self.reports/name, os.O_CREAT|os.O_EXCL|os.O_WRONLY|os.O_NOFOLLOW, 0o600)
            with os.fdopen(fd,"wb") as f:
                f.write(data)
            return 201

    def handle(self, request):
        path = request.path
        cap = 300_000 if path == "/feedback/transcript" else 1024
        size = request.headers.get("Content-Length","")
        if (request.headers.get("Transfer-Encoding") is not None
                or request.headers.get_content_type() != "application/json"
                or not re.fullmatch(r"[1-9][0-9]{0,5}",size)):
            return 400
        if int(size)>cap:
            return 413
        try:
            body=request.rfile.read(int(size))
            if len(body) != int(size):
                return 400
            payload=json.loads(body.decode("utf-8"))
            return self.share(payload) if path == "/feedback/transcript" else self.usage(payload)
        except (ValueError, RecursionError):
            return 400
        except (OSError, sqlite3.Error):
            return 503
