// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: WebAssembly serial/host interface smoke test.
// Structure: The top-level harness loads the actual makeCore() browser runner
// and generated serial demonstration, then asserts step, input/output and
// modeled indicator behavior.
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { pathToFileURL } from "node:url";
const [runner, wasm, demo] = process.argv.slice(2);
if (!runner || !wasm || !demo) throw new Error("Usage: node test-wasm.mjs RUNNER WASM DEMO");
const {makeCore} = await import(pathToFileURL(runner));
const output=[];
const program=await readFile(demo);
const core=await makeCore(await readFile(wasm), {
  argv:["spu","--boot-block","/boot.bin"],
  files:{"/boot.bin":new Uint8Array(program)},
  onSerial:b=>output.push(b),
  onLog:s=>process.stderr.write(s),
});
for(let i=0;i<20;i++) assert.equal(core.step(24),0);
assert.ok(core.cycles()>0);
assert.match(Buffer.from(output).toString(),/SPU SERIAL DEMO/);
const first=output.length;
assert.ok(core.input(90));
assert.ok(!core.input(89));
for(let i=0;i<20;i++) assert.equal(core.step(24),0);
assert.equal(output[first],90);
assert.ok(Object.keys(core.status().boardLeds).length>0);
assert.equal(core.frontROM(),false);
console.log("PASS: WASI reactor initialization, generated serial demo, serial input/output, timing and board LED ABI via current browser runner");
