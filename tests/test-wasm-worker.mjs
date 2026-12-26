// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Actual browser worker protocol regression.
// Structure: input() sends actual serial bytes, post() observes worker events,
// and the injected startLoop() wrapper accelerates only the wall pacing of
// genuine core execution.
// Drive the real secure-execution browser worker with actual shared-core WASM.
// Host asset and disk IO are local read-only fixtures; only wall pacing is accelerated.
import assert from "node:assert/strict";
import {createHash} from "node:crypto";
import {readFileSync,openSync,readSync,closeSync,statSync} from "node:fs";
import {resolve,join} from "node:path";
import {pathToFileURL} from "node:url";
const [staticDir,wasmPath,mediaDir]=process.argv.slice(2);
if(!staticDir||!wasmPath||!mediaDir)throw new Error("Usage: node test-wasm-worker.mjs STATIC_DIR WASM MEDIA");
const {acceptWorker}=await import(pathToFileURL(resolve(staticDir,"worker.mjs")));
const {startLoop}=await import(pathToFileURL(resolve(staticDir,"runner.mjs")));
const root=resolve(mediaDir),wasm=readFileSync(wasmPath),sha=createHash("sha256").update(wasm).digest("hex");
const assets={
  "/c1-core.wasm":[wasm,"application/wasm"],
  "/boot/boot.bin":[readFileSync(join(root,"boot.bin")),"application/octet-stream"],
  "/boot/cop.bin":[readFileSync(join(root,"cop.bin")),"application/octet-stream"],
  "/boot/spu-rom.bin":[readFileSync(join(root,"spu-rom.bin")),"application/octet-stream"],
  "/boot/iop-even.bin":[readFileSync(join(root,"iop-firmware/iop-even.bin")),"application/octet-stream"],
  "/boot/iop-odd.bin":[readFileSync(join(root,"iop-firmware/iop-odd.bin")),"application/octet-stream"]
};
const names=["spu","da0","da1"], fd=Object.fromEntries(names.map(name=>[name,openSync(join(root,name+".img"),"r")])),
sizes=Object.fromEntries(names.map(name=>[name,statSync(join(root,name+".img")).size]));
const geometry=name=>({sectorCount:sizes[name]/512});
const manifest={disks:Object.fromEntries(names.map(name=>[name,{...geometry(name),version:"local-pinned-test-media"}]))};
const reads=Object.fromEntries(names.map(name=>[name,0]));
const blocks={geometry,read(name,offset,to){
  assert.ok(fd[name]!==undefined&&offset>=0&&offset+to.length<=sizes[name]);
  const n=readSync(fd[name],to,0,to.length,offset);assert.equal(n,to.length);
  ++reads[name];return n;
}};
const origin="https://c1-regression.invalid";
const fetcher=async url=>{
  const path=new URL(url).pathname,asset=assets[path];
  assert.ok(asset,`unexpected asset ${path}`);
  const [data,type]=asset;
  const r=new Response(data,{status:200,headers:{"content-type":type,"content-length":String(data.length)}});
  Object.defineProperty(r,"url",{value:url});
  return r;
};
const encoder=new TextEncoder(),queue=[],messages=[],statuses=[],spuLatch=new Set(),iopLatch=new Set();
let serial="",tail="",phase=0,done=false,error,ready=false,now=0,core,ticks=0,lastCycles=0,previousMode="",handler;
function input(command){tail="";void handler({data:{type:"input",bytes:encoder.encode(command)}});}
function post(m) {
  messages.push(m.type);
  if(m.type==="ready")ready=true;
  else if(m.type==="error"||m.type==="halted"||m.type==="input-rejected")error=new Error(m.message??m.type);
  else if(m.type==="status"&&m.running){
    assert.ok(m.cycles>=lastCycles);lastCycles=m.cycles;
    spuLatch.add(m.spuDiagnosticLatch); iopLatch.add(m.iopDiagnosticLatch);
    statuses.push(m);
    if(m.mode!==previousMode){console.log("Worker mode",m.mode,"cycles",m.cycles);previousMode=m.mode;}
  }else if(m.type==="serial"){
    const chunk=Buffer.from(m.bytes).toString("latin1");serial+=chunk;tail=(tail+chunk).slice(-4096);
    if(phase===0&&tail.endsWith("login: ")){phase=1;console.log("Worker auto-boot reached login at",core.cycles());input("user\r");}
    else if(phase===1&&/Password: ?$/.test(tail)){phase=2;input("user\r");}
    else if(phase===2&&tail.endsWith("c1% ")){phase=3;input("echo C1_WORKER_PARITY\r");}
    else if(phase===3&&/(?:^|\r?\n)C1_WORKER_PARITY\r?\n/.test(tail)){done=true;console.log("Worker actual guest echo at",core.cycles());}
  }
}
try {
  handler=acceptWorker(post,origin,{fetcher,readManifest:()=>manifest,blocksFor:()=>blocks,wasmSize:wasm.length,wasmSha:sha,
    loopFactory(c,options){
      core=c;
      return startLoop(c,{...options,now:()=>now,later(fn,delay){queue.push([fn,delay]);}});
    }
  });
  await handler({data:{type:"start",profile:"unix",skipBoot:false}});
  assert.equal(ready,true);
  if(error)throw error;
  const start=performance.now();
  // Run the exact scheduler and worker state machine, advancing only host
  // wall time virtually. Device timings are not altered.
  while(queue.length&&!done&&!error && core.cycles()<8e9 && performance.now()-start<1800000){
    const [fn,delay]=queue.shift();now+=Math.max(delay,1);fn();
    if(++ticks%100000===0)console.log("Worker regression progress",core.cycles(),ticks);
  }
  if(error)throw error;
  assert.ok(done,"secure worker did not boot/login/echo");
  let offset=0;
  for(const s of ["123456789ABC","Convex-1 Front Panel","(fp)> boot","SPU UNIX boot sp1",": dk(1,0)unix","SPU Unix","(spu)> /mnt/os/boot","Booting Convex UNIX","CONVEX UNIX, RELEASE V7.1","login: user","c1% echo C1_WORKER_PARITY","\nC1_WORKER_PARITY\r"]){
    const i=serial.indexOf(s,offset);assert.ok(i>=0,`actual secure worker guest milestone missing: ${s}`);offset=i+s.length;
  }
  assert.ok(statuses.some(s=>s.mode==="spu")&&statuses.some(s=>s.mode==="unix"));
  assert.ok(spuLatch.size>1&&iopLatch.size>1);
  assert.ok(statuses.some(s=>Object.values(s.boardLeds).some(l=>l&&l.green)));
  assert.ok(Object.values(reads).every(n=>n>0));
  console.log("PASS actual secure worker auto-boot, interactive loader prompt/command, login and shell output:",sha);
  console.log("Actual runner status frames",statuses.length,"SPU/IOP latch values",spuLatch.size,iopLatch.size,"disk reads",reads);
} catch(e) {
  console.error("Last guest serial",serial.slice(-4096));throw e;
} finally {
  if(handler)await handler({data:{type:"stop"}});
  for(const f of Object.values(fd))closeSync(f);
}
