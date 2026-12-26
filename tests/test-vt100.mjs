// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Terminal control-sequence regression.
// Structure: write() passes escape sequences to the actual xterm Terminal;
// line() inspects the rendered buffer for graphics, features, cursor and
// scrolling behavior.
import assert from "node:assert/strict";
import {Terminal} from "../src/app/static/xterm-v6.mjs";
const t=new Terminal({cols:80,rows:24,allowProposedApi:true});
const write=s=>new Promise(r=>t.write(s,r));
const line=n=>t.buffer.active.getLine(n);
await write("\x1b[2J\x1b[H\x1b(0lqqk\x1b(B\r\n\x1b[7mInverse\x1b[0m");
assert.equal(line(0).translateToString(true),"┌──┐");
assert.equal(line(1).translateToString(true),"Inverse");
assert.ok(line(1).getCell(0).isInverse());
await write("\x1b[4;10H\x1b7\x1b[24;75H\x1b8Z");
assert.equal(line(3).getCell(9).getChars(),"Z");
await write("\x1b[2;4r\x1b[4;1H\n");
assert.equal(line(0).translateToString(true),"┌──┐");
let response="";
t.onData(s=>{response+=s});
await write("\x1b[6n");
assert.match(response,/^\x1b\[4;1R$/);
console.log("Pass: DEC graphics, reverse video, cursor save/restore, scrolling margins, cursor position report.");
