// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Fast-start and restoration integration regression.
// Structure: blocksFor() provides read-only media; setup() runs the real
// worker through acceptWorker(). wait() observes serial and indicators through
// restore, reset, fallback and full boot.
import assert from "node:assert/strict";
import {existsSync,readFileSync,openSync,readSync} from "node:fs";
import {acceptWorker} from "../src/app/static/worker.mjs";
import {LocalConsole} from "../src/app/static/local-console.mjs";
import index from "../src/app/static/boot-lit-snapshots.mjs";
const names=["spu","da0","da1"];
const diskFiles=Object.fromEntries(names.map(name=>[name,openSync("runtime/media/"+name+".img","r")]));
const manifest={protocol:1,maxSectorsPerRequest:128,disks:Object.fromEntries(names.map((name,i)=>[name,{version:index.versions[name],sha256:index.versions[name],sectorSize:512,sectorCount:[34560,760*19*59,760*19*59][i]}]))};
const mime={wasm:"application/wasm",bin:"application/octet-stream",gz:"application/gzip"};
function blocksFor(){
  return {geometry(name){return manifest.disks[name]},read(name,off,to){return readSync(diskFiles[name],to,0,to.length,off)}};
}
function worker({corrupt=false}={}){
  const origin="http://c1.test";
  let clock=0;
  const proxy={dead:false,reports:[],postMessage(data){void processMessage({data});},terminate(){this.dead=true;void processMessage({data:{type:"stop"}});}};
  const processMessage=acceptWorker(data=>{
    proxy.reports.push(data);
    if(!proxy.dead)proxy.onmessage?.({data});
  },origin,{readManifest:()=>manifest,blocksFor,replayClock:{now:()=>clock,async sleep(ms){clock+=ms}},async fetcher(url){
    const path=new URL(url).pathname, name=path.split("/").pop();
    const file=path.startsWith("/boot/")?
      (name.startsWith("iop")?"runtime/media/iop-firmware/":"runtime/media/")+name:
      "src/app/static"+path;
    const bytes=readFileSync(file);
    if(corrupt&&name.endsWith(".gz"))bytes[0]^=255;
    const response=new Response(bytes,{headers:{"content-type":mime[name.split(".").pop()],"content-length":String(bytes.length)}});
    Object.defineProperty(response,"url",{value:url});
    return response;
  }});
  return proxy;
}
function setup(profile,opts,skip){
  const w=worker(opts),c=new LocalConsole({worker:()=>w,onInputRejected:()=>assert.fail("Input rejected")});
  c.start(profile,skip);
  return {w,c};
}
async function wait(c,match,seconds=25){
  const end=Date.now()+seconds*1000;let offset=0,all="";
  while(Date.now()<end){
    const got=await c.output(offset,true);
    all+=atob(got.output);offset=got.offset;
    assert.equal(got.running,true,JSON.stringify(got.state)+" "+all.slice(-400));
    if(match.test(all)&&got.state.snapshot==="restored")return {all,state:got.state,offset};
  }
  throw Error("No match "+match+" "+all.slice(-500));
}
async function next(c,offset,match,seconds=45){
  const end=Date.now()+seconds*1000;let all="";
  while(Date.now()<end){
    const got=await c.output(offset,true);all+=atob(got.output);offset=got.offset;
    assert.equal(got.running,true,JSON.stringify(got.state)+" "+all.slice(-400));
    if(match.test(all))return {all,offset};
  }
  throw Error("No reply "+match+" "+all.slice(-400));
}
for(const profile of Object.keys(index.profiles)){
  const {c,w}=setup(profile,{},true);
  const target=profile==="spu"?/\(fp\)> $/:/login: $/i;
  const got=await wait(c,target);
  assert.equal(got.all,readFileSync("runtime/snapshots/"+profile+".serial").toString("latin1"));
  const history=w.reports.filter(r=>r.type==="replay-frame");
  const lampFrames=history.map(r=>r.state).filter(Boolean);
  assert.deepEqual(lampFrames,index.profiles[profile].timeline.map(x=>x[2]).filter(Boolean));
  assert.ok(lampFrames.length>2,"expected changing lamp frames");
  if(profile==="unix"){
    assert.ok(new Set(lampFrames.map(r=>r.spuDiagnosticLatch)).size>3);
    assert.ok(new Set(lampFrames.map(r=>JSON.stringify(r.boardLeds))).size>2);
  }
  assert.deepEqual(got.state.boardLeds,lampFrames.at(-1).boardLeds);

  assert.equal(got.state.bootPhase,profile==="spu"?"fp_ready":"unix_ready");
  await new Promise(resolve=>setTimeout(resolve,1500));
  assert.equal(w.reports.some(r=>r.type==="status"&&Number.isFinite(r.cycles)),false,"guest must remain paused before handoff");
  c.activate();
  if(profile==="spu"){
    c.input("help\r");
    const result=await next(c,got.offset,/\(fp\)> $/);
    assert.ok(result.all.length>80);
  }else{
    c.input("user\r");
    const pass=await next(c,got.offset,/password:/i);
    c.input("user\r");
    const shell=await next(c,pass.offset,/c1% /i);
    c.input("echo REAL_SNAPSHOT\r");
    const command=await next(c,shell.offset,/(?:\r|\n)REAL_SNAPSHOT(?:\r|\n)/);
    assert.match(command.all,/REAL_SNAPSHOT/);
    c.input("pwd\r");
    assert.match((await next(c,command.offset,/\/mnt\/user/)).all,/\/mnt\/user/);
  }
  assert.ok(w.reports.some(r=>r.type==="status"&&Number.isFinite(r.cycles)),"restored guest hands off to live lamp state");
  c.stop();
  const second=setup(profile,{},true).c;
  assert.equal((await wait(second,target)).all,got.all);
  second.stop();console.log(profile,"snapshot, exact transcript, live input and fresh reset passed");
}
for(const [corrupt,skip] of [[true,true],[false,false]]){
  const {w,c}=setup("spu",{corrupt},skip);
  let ready;const end=Date.now()+5000;
  while(Date.now()<end&&!(ready=w.reports.find(r=>r.type==="ready")))await new Promise(r=>setTimeout(r,10));
  assert.equal(ready?.snapshot,corrupt?"fallback":undefined);
  assert.equal(w.reports.some(r=>r.type==="serial"&&r.bytes.length>100),false);
  c.stop();console.log(corrupt?"corrupt snapshot fell back cleanly":"full boot skipped the snapshot");
}
