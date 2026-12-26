// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Actual WebAssembly cold-boot regression.
// Structure: verifyMedia() checks media pins; handle() drives serial
// responses, observeStatus() records indicators and
// checkPrompts()/requireOrdered() assert genuine boot progression.
// Actual WebAssembly cold boot via the browser runner, unpaced regression only.
// Runtime ROMs and synthetic disk media must be provided separately.
import assert from "node:assert/strict";
import {createHash} from "node:crypto";
import {createReadStream, readFileSync, openSync, readSync, closeSync, statSync} from "node:fs";
import {resolve, join} from "node:path";
import {pathToFileURL} from "node:url";
const [runnerArg, wasmArg, mediaArg, mode="cold"] = process.argv.slice(2);
if (!runnerArg || !wasmArg || !mediaArg || !["cold","fp","spu","direct"].includes(mode))
  throw new Error("Usage: node test-wasm-cold.mjs RUNNER WASM MEDIA [cold|fp|spu|direct]");
const root=resolve(mediaArg);
const {makeCore}=await import(pathToFileURL(resolve(runnerArg)));
const pins={
  "boot.bin":[16896,"27d8f10df33be70f2c02e5a1852678b4ce2421e13eb1cb0e499124e9f65ddf08"],
  "cop.bin":[32,"a2b57ff6de81b0d7a2d71abf0353485759ffcccc48c3b001c265344072975189"],
  "spu.img":[17694720,"317d0fe2b9d63933ae1bab338c1028bb7a5de5d5cb9510aa416351c1bcd7c7e1"],
  "da0.img":[436203520,"226972bfc86f3e3ada6e0912d4a57ebddf33ff249bba0a4053ef5430d691d3bb"],
  "da1.img":[436203520,"f2558ea95dcf7dc8802cfbaf795d29fbedcfc72d47aa20d8d4f2432de0bd423a"],
  "spu-rom.bin":[32768,"d4b4f3a011425ce5850f476532ab29133f009d9f1a35cafac85261798c73333e"],
  "iop-firmware/iop-even.bin":[8192,"39d0eb130184cd149f3a8e89247064591755ab6455196963bd1d42591d082aa5"],
  "iop-firmware/iop-odd.bin":[8192,"e80c858b8cd9fee4fb0073d7c35f9d0bbc13b1dfe18eec9c72e0aeb74b3fefdb"],
};
async function verifyMedia() {
  for (const [name,[size,sha]] of Object.entries(pins)) {
    const path=join(root,name);
    assert.equal(statSync(path).size,size,`size ${name}`);
    const digest=createHash("sha256");
    for await(const b of createReadStream(path)) digest.update(b);
    assert.equal(digest.digest("hex"),sha,`SHA-256 ${name}`);
  }
}
await verifyMedia();
console.log("All 8 pinned ROM/media files verified.");
const wasm=readFileSync(wasmArg);
console.log("WASM SHA-256:",createHash("sha256").update(wasm).digest("hex"),"size:",wasm.length);
const diskNames=["spu.img","da0.img","da1.img"], reads=[0,0,0], fds=diskNames.map(name=>openSync(join(root,name),"r"));
const files={"/boot.bin":readFileSync(join(root,"boot.bin")),"/cop.bin":readFileSync(join(root,"cop.bin")),
  "/spu-rom.bin":readFileSync(join(root,"spu-rom.bin")),
  "/iop-even.bin":readFileSync(join(root,"iop-firmware/iop-even.bin")),
  "/iop-odd.bin":readFileSync(join(root,"iop-firmware/iop-odd.bin"))};
const env={SPU_SCAN_PROFILE:"archive",SPU_SASI_OVERLAY:"1",C1_GUEST_TIMER:"1",C1_DA0:"@da0",C1_DA1:"@da1",
  C1_SPU_COLD_ROM:"/spu-rom.bin",SPU_IOP_ROM_EVEN:"/iop-even.bin",SPU_IOP_ROM_ODD:"/iop-odd.bin"};
if(mode==="direct") delete env.C1_SPU_COLD_ROM;
const media={
  size:id=>diskNames[id]?pins[diskNames[id]][0]:-1,
  read(id,offset,to) {
    assert.ok(diskNames[id] && offset>=0 && offset+to.length<=pins[diskNames[id]][0],"disk bounds");
    const n=readSync(fds[id],to,0,to.length,offset);
    assert.equal(n,to.length,"short read");
    ++reads[id];
    return n;
  }
};
let serial="",tail="",log="",phase=mode==="direct"?1:0,sent="",nextStatus=0,nextProgress=5e8,lastCycle=0;
const input=[], states=[], latches=new Set(), iopLatches=new Set(), modes=new Set(), lamps=new Map();
let core,finished=false,bootstrapPrompt=false;
function prompt(command){input.push(...Buffer.from(command,"ascii"));tail="";sent+=command;}
function handle(byte) {
  const ch=String.fromCharCode(byte);
  serial+=ch;
  tail=(tail+ch).slice(-4096);
}
function report(label) {
  console.log(`[C1 ${label} at ${core.cycles()} cycles]`);
}
function checkPrompts() {
  if(phase===0&&tail.endsWith("(fp)> ")){
    report("front-panel prompt");
    if(mode==="fp"){finished=true;return;}
    phase=1;prompt("boot\r");
  } else if(phase===1&&tail.includes("SPU UNIX boot sp1")&&/(?:^|[\r\n]): $/.test(tail)){
    bootstrapPrompt=true;report("interactive disk bootstrap prompt");phase=2;prompt("dk(1,0)unix\r");
  } else if((phase===1||phase===2)&&tail.endsWith("(spu)> ")){
    report("SPU prompt");
    if(mode==="spu"){finished=true;return;}
    phase=3;prompt("/mnt/os/boot\r");
  } else if(phase===3&&tail.endsWith("login: ")){
    report("Convex UNIX login");phase=4;prompt("user\r");
  } else if(phase===4&&/Password: ?$/.test(tail)){
    phase=5;prompt("user\r");
  } else if(phase===5&&tail.endsWith("c1% ")){
    report("shell");phase=6;prompt("echo C1_WASM_PARITY\r");
  } else if(phase===6&&/(?:^|\r?\n)C1_WASM_PARITY\r?\n/.test(tail)){
    report("independent shell output");finished=true;
  }
}
function observeStatus() {
  const status=core.status();
  assert.equal(status.cycles,core.cycles());
  assert.ok(Number.isInteger(status.spuDiagnosticLatch) && status.spuDiagnosticLatch>=0 && status.spuDiagnosticLatch<=15);
  assert.ok(Number.isInteger(status.iopDiagnosticLatch) && status.iopDiagnosticLatch>=0 && status.iopDiagnosticLatch<=15);
  latches.add(status.spuDiagnosticLatch); iopLatches.add(status.iopDiagnosticLatch); modes.add(status.mode);
  for(const [key,value] of Object.entries(status.boardLeds)){
    if(value!==null) {
      assert.equal(typeof value.green,"boolean");
      assert.ok(value.red===null||typeof value.red==="boolean");
    }
    if(!lamps.has(key)) lamps.set(key,new Set());
    lamps.get(key).add(JSON.stringify(value));
  }
  const key=JSON.stringify({...status,cycles:0});
  if(states.at(-1)!==key) states.push(key);
  return status;
}
try {
  core=await makeCore(wasm,{files,argv:["spu","--boot-block","/boot.bin","/cop.bin","@spu"],env,media,onSerial:handle,onLog:s=>{log=(log+s).slice(-65536);}});
  assert.equal(core.frontROM(),mode!=="direct","incorrect initial ROM mode");
  observeStatus();
  const start=performance.now();
  // Same unmodified runner and 24-slice quantum as the live browser worker.
  // We intentionally omit only host wall-time sleeping for this regression.
  while(!finished && core.cycles()<8e9 && performance.now()-start<1800000){
    while(input.length&&core.input(input[0])) input.shift();
    assert.equal(core.step(24),0,"emulator stopped");
    const cycles=core.cycles();
    assert.ok(cycles>=lastCycle,"nonmonotonic emulated clock"); lastCycle=cycles;
    if(cycles>=nextStatus){observeStatus();nextStatus=cycles+100000;}
    if(cycles>=nextProgress){console.log("progress",cycles,"phase",phase,"mode",core.status().mode);nextProgress+=5e8;}
    checkPrompts();
  }
  assert.ok(finished,"cycle/wall budget exhausted");
  const finalStatus=observeStatus();
  function requireOrdered(tokens) {
    let pos=0;
    for(const text of tokens){const found=serial.indexOf(text,pos);assert.ok(found>=0,`missing/out-of-order serial milestone: ${text}`);pos=found+text.length;}
  }
  if(mode!=="direct") requireOrdered(["123456789ABC","Convex-1 Front Panel","(fp)> "]);
  if(mode!=="fp"){
    assert.equal(core.frontROM(),false);
    if(mode!=="direct") assert.ok(bootstrapPrompt,"cold local-maintenance boot did not expose the real interactive SPU disk loader");
    requireOrdered([...(mode==="direct"?[]:["(fp)> boot"]), ...(bootstrapPrompt?["SPU UNIX boot sp1",": dk(1,0)unix"]:[]),
      "SPU Unix","(spu)> "]);
    assert.ok(modes.has("spu"),"no SPU mode status");
    console.log("Disk bootstrap path:",bootstrapPrompt?"interactive loader":"automatic loader (no intermediate prompt)");
  }
  if(mode==="cold"||mode==="direct"){
    requireOrdered(["(spu)> /mnt/os/boot","Booting Convex UNIX","CONVEX UNIX, RELEASE V7.1","login: ","c1% echo C1_WASM_PARITY","\nC1_WASM_PARITY\r"]);
    assert.equal(finalStatus.mode,"unix");
    assert.ok(modes.has("starting")&&modes.has("spu")&&modes.has("unix"));
    assert.ok(reads[0]>0 && reads[1]>0 && reads[2]>0,"all media must be read");
    assert.ok(iopLatches.size>1,"IOP diagnostic latch did not change");
    assert.ok([...lamps.values()].some(set=>set.size>1),"board lamp state unchanged");
    assert.ok([...lamps.values()].some(set=>[...set].some(x=>x!=="null")),"no actual board lamp data");
  }
  if(mode!=="direct") assert.ok(latches.size>1,"SPU selftest latch did not change");
  console.log("Observed SPU latches:",[...latches].join(","),"IOP latches:",[...iopLatches].join(","));
  console.log("Status transitions:",states.length,"Lamp states per board:",Object.fromEntries([...lamps].map(([k,v])=>[k,v.size])));
  console.log("Read-only media calls:",Object.fromEntries(diskNames.map((x,i)=>[x,reads[i]])));
  console.log("Final status:",JSON.stringify(finalStatus));
  console.log("PASS:",mode,"genuine guest execution via browser runner, serial and meaningful LED/state observations");
} catch(e) {
  console.error("Last guest serial bytes:",serial.slice(-4096));
  console.error("Bounded engine diagnostics:",log.slice(-4096));
  throw e;
} finally {
  for(const fd of fds)closeSync(fd);
  await verifyMedia();
  console.log("All 8 pinned ROM/media files unchanged.");
}
