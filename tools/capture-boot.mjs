// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Capture genuine boot execution for optional fast start.
// Structure: makeCore() executes real guest startup; sample() records
// serial/indicator changes and save() writes emulator state and captured
// timing for later packing.
import {mkdirSync,readFileSync,openSync,readSync,writeFileSync} from "node:fs";
import {setTimeout as sleep} from "node:timers/promises";
import {makeCore} from "../src/app/static/runner.mjs";
const args=["spu","--boot-block","/boot.bin","/cop.bin","@spu"];
const env={SPU_SCAN_PROFILE:"archive",SPU_SASI_OVERLAY:"1",C1_GUEST_TIMER:"1",C1_DA0:"@da0",C1_DA1:"@da1",C1_SPU_COLD_ROM:"/spu-rom.bin",SPU_IOP_ROM_EVEN:"/iop-even.bin",SPU_IOP_ROM_ODD:"/iop-odd.bin"};
const disks=["spu","da0","da1"].map(n=>openSync("runtime/media/"+n+".img","r"));
const sizes=[34560,760*19*59,760*19*59].map(n=>n*512);
const media={size(id){return sizes[id]??-1},read(id,off,to){return readSync(disks[id],to,0,to.length,off)}};
const files={};
for(const name of ["boot.bin","cop.bin","spu-rom.bin","iop-even.bin","iop-odd.bin"])
  files["/"+name]=readFileSync((name.startsWith("iop")?"runtime/media/iop-firmware/":"runtime/media/")+name);
const wasm=readFileSync("src/app/static/c1-core.wasm");
const txt=new TextEncoder();
const out=[];let tail="",pending=[];
const opts={argv:args,env,files,media,onSerial(b){out.push(b);tail=(tail+String.fromCharCode(b)).slice(-1024)}};
const core=await makeCore(wasm,opts);
const enqueue=s=>pending.push(...txt.encode(s));
mkdirSync("runtime/snapshots",{recursive:true});
// Optional test/CI capture follows guest nominal clock time instead of wall time.
const unpaced=process.argv.includes("--unpaced");
let elapsedMs=0;
const started=performance.now();
const sampleTime=()=>unpaced?started+elapsedMs:performance.now();
const frames=[];let lastEnd=-1,lastKey="",nextSample=0;
function sample(now,force=false){
  if(now<nextSample&&out.length===lastEnd&&!force)return;
  nextSample=now+75;
  const {boardLeds,spuDiagnosticLatch,iopDiagnosticLatch,mode}=core.status();
  const state={boardLeds,spuDiagnosticLatch,iopDiagnosticLatch,mode};
  const key=JSON.stringify(state);
  if(lastEnd===out.length&&lastKey===key&&!force)return;
  frames.push([Math.round(now-started),out.length,lastKey===key?null:state]);
  lastEnd=out.length;lastKey=key;
}
sample(started,true);
function save(profile){
  sample(sampleTime(),true);
  writeFileSync("runtime/snapshots/"+profile+".frames",JSON.stringify(frames));
  const s=core.saveState();
  writeFileSync("runtime/snapshots/"+profile+".ram",s.memory);writeFileSync("runtime/snapshots/"+profile+".json",JSON.stringify({wasi:s.wasi}));
  writeFileSync("runtime/snapshots/"+profile+".serial",Buffer.from(out));
  console.log(profile,"saved",s.memory.length,out.length,JSON.stringify(core.status()),JSON.stringify(s.wasi));
  const tailBefore=tail;
  return {s,tailBefore};
}
let region=0;
for(let i=0;;i++){
  if(core.cycles()>8e9)throw Error("Boot capture exceeded cycle limit: "+tail);
  const t=performance.now(), n=core.cycles(), rate=core.frontROM()?5400:8000;
  while(pending.length&&core.input(pending[0]))pending.shift();
  const rc=core.step(24);
  if(rc!==0)throw Error("core stopped "+rc+" "+tail);
  elapsedMs+=(core.cycles()-n)/rate;
  sample(sampleTime());
  if(region===0&&tail.endsWith("(fp)> ")){save("spu");region=1;enqueue("boot\r");tail="";}
  else if(region===1&&tail.includes("SPU UNIX boot sp1")&&/(?:^|[\r\n]): $/.test(tail)){region=2;enqueue("dk(1,0)unix\r");tail="";}
  else if((region===1||region===2)&&tail.endsWith("(spu)> ")){region=3;enqueue("/mnt/os/boot\r");tail="";}
  else if(region===3&&/(?:^|\r|\n)login: $/i.test(tail)){save("unix"); break;}
  if(i%300===0){console.log(region,core.cycles(),JSON.stringify(tail.slice(-160)));}
  if(!unpaced)await sleep(Math.max(0,(core.cycles()-n)/rate-(performance.now()-t)));
}
