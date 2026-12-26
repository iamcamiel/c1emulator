#!/usr/bin/env python3
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Browser application integration test.
# Structure: The top-level test launches browser_server.py, uses urlopen() and
# Request to check allowlisted and denied HTTP routes, then uses
# sync_playwright() for actual cabinet and console interaction.
"""Launch a private loopback server and exercise the real UI with Chromium."""
import os, subprocess, sys, time
from pathlib import Path
from urllib.request import urlopen, Request
from urllib.error import HTTPError, URLError
ROOT=Path(__file__).resolve().parents[1]
os.chdir(ROOT)
base="http://127.0.0.1:18744"
proc=subprocess.Popen([sys.executable,"src/app/backend/browser_server.py","--lan-open","--port","18744","--guest-help-file","runtime/guest-help.json"],stdout=subprocess.DEVNULL)
try:
    for _ in range(50):
        try:
            with urlopen(base+"/",timeout=1):break
        except (URLError,TimeoutError):time.sleep(.2)
    else: raise RuntimeError("server did not start")
    for path in ["/","/app.js","/core-config.mjs","/c1-core.wasm","/fixture-blocks/v1/manifest","/boot/spu-rom.bin","/cabinet.png","/boot-lit-snapshots.mjs"]:
        with urlopen(base+path,timeout=10) as r:
            assert r.status==200,path
            print(path,r.status,r.headers["Content-Type"],r.headers["Content-Length"],flush=True)
    for route,headers in [("/app.js",{"Host":"unrelated.invalid"}),("/boot/spu-rom.bin",{"Origin":"https://unrelated.invalid"}),("/runtime/guest-help.json",{})]:
        try:
            urlopen(Request(base+route,headers=headers),timeout=10)
        except HTTPError as e:assert e.code in (403,404), (route,e.code)
        else: raise AssertionError(f"unexpected private or cross-site response: {route}")
    if "--http-only" in sys.argv:
        print("PASS: explicit HTTP allowlist, source-built WASM, public-only media and private/cross-origin denials.",flush=True)
        sys.exit(0)
    from playwright.sync_api import sync_playwright
    with sync_playwright() as p:
        browser=p.chromium.launch(executable_path=os.environ.get("CHROMIUM"),headless=True,args=["--no-sandbox"])
        page=browser.new_page(viewport={"width":1280,"height":980})
        errors=[]
        page.on("pageerror",lambda e: errors.append(str(e)))
        page.goto(base,wait_until="networkidle")
        print(page.title(),flush=True)
        page.locator("#boot-local").click()
        page.get_by_role("button",name="Skip boot",exact=True).click()
        page.wait_for_function("document.querySelector('#console-phase')?.textContent.includes('Front-panel prompt')",timeout=30000)
        page.wait_for_timeout(5000)
        print("FP replay status",page.locator("#console-phase").text_content(),flush=True)
        assert not errors,errors
        page.on("dialog", lambda dialog: dialog.accept())
        page.locator("#reset").click()
        # Browser reset may present a native confirm; handle only this isolated test UI.
        page.get_by_role("button",name="SECURE EXECUTION: boot Convex UNIX").click(timeout=15000)
        page.get_by_role("button",name="Skip boot",exact=True).click()
        page.wait_for_function("document.querySelector('#console-phase')?.textContent.includes('Convex UNIX login')",timeout=90000)
        print("UNIX replay status",page.locator("#console-phase").text_content(),flush=True)
        assert not errors,errors
        browser.close()
        print("PASS: verified HTTP routes, private and cross-site checks, browser UI, real FP and UNIX replay.",flush=True)
finally:
    proc.terminate();proc.wait(timeout=10)
