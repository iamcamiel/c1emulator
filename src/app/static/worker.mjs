// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Dedicated browser emulator worker.
// Structure: acceptWorker() handles lifecycle and input; getAsset() and
// diskAdapter() validate and connect runtime assets.
// restoreBoot()/replayBoot() handle verified fast start; submitBoot() sends
// actual boot commands at guest prompts.
import { CORE_BYTES, CORE_SHA256 } from "./core-config.mjs";
import { makeCore, startLoop } from "./runner.mjs";
import { DiskBlocks, synchronousFixtureManifest } from "./disk_blocks.mjs";

const names = Object.freeze(["spu","da0","da1"]);
const sectors = Object.freeze([34560,760*19*59,760*19*59]);
const P = new TextEncoder().encode("(spu)> ");
const B = new TextEncoder().encode("/mnt/os/boot\r");
const args = Object.freeze(["spu","--boot-block","/boot.bin","/cop.bin","@spu"]);
const env = Object.freeze({
  SPU_SCAN_PROFILE:"archive",SPU_SASI_OVERLAY:"1",C1_GUEST_TIMER:"1",
  C1_DA0:"@da0",C1_DA1:"@da1",C1_SPU_COLD_ROM:"/spu-rom.bin",
  SPU_IOP_ROM_EVEN:"/iop-even.bin",SPU_IOP_ROM_ODD:"/iop-odd.bin",
});
const typeIs = (r,type) => r.headers.get("content-type")?.split(";",1)[0].trim()===type;

// Allocate only the declared length and stop on oversize/short data; the browser never chooses a server filesystem path.
async function getAsset(fetcher,origin,path,type,length) {
  const url = new URL(path,origin).href;
  const r = await fetcher(url,{method:"GET",credentials:"same-origin",redirect:"error",cache:"no-store"});
  if(!r.ok||r.url!==url||!typeIs(r,type)||!r.body)
    throw Object.assign(new Error("Cannot read "+path+" ("+r.status+")."),{status:r.status});
  const declared=r.headers.get("content-length");
  if(declared!==null&&Number(declared)!==length)throw new Error("Wrong size for "+path+".");
  const out=new Uint8Array(length), reader=r.body.getReader();
  let n=0;
  try {
    for(;;){
      const {value,done}=await reader.read();
      if(done)break;
      if(value.length>length-n)throw new Error("Oversized "+path+".");
      out.set(value,n);n+=value.length;
    }
  }finally{ await reader.cancel(); }
  if(n!==length)throw new Error("Incomplete "+path+".");
  return out;
}

async function restoreBoot({fetcher,origin,manifest,profile,core,wasm}){
  const {default:index}=await import("./boot-lit-snapshots.mjs");
  const snap=index.profiles[profile];
  if(!snap||names.some(name=>manifest.disks[name].version!==index.versions[name]))
    throw new Error("Boot snapshot does not match the disks.");
  if(globalThis.crypto?.subtle){
    const sha=Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256",wasm)),
      n=>n.toString(16).padStart(2,"0")).join("");
    if(sha!==index.core)throw new Error("Boot snapshot does not match the emulator.");
  }
  const memory=core.prepareSnapshot(snap.size,snap.wasi);
  let end=0;
  for(const [name,compressed,offset,length] of snap.chunks){
    if(offset<end||length<1||length>4*1024*1024||offset+length>memory.length)
      throw new Error("Invalid boot snapshot segment.");
    const gz=await getAsset(fetcher,origin,"/"+name,"application/gzip",compressed);
    const reader=new Blob([gz]).stream().pipeThrough(new DecompressionStream("gzip")).getReader();
    let n=offset;
    try{
      for(;;){
        const {value,done}=await reader.read();
        if(done)break;
        if(n+value.length>offset+length)throw new Error("Oversized boot snapshot segment.");
        memory.set(value,n);n+=value.length;
      }
    }finally{await reader.cancel();}
    if(n!==offset+length)throw new Error("Incomplete boot snapshot segment.");
    end=n;
  }
  const [name,length]=snap.transcript;
  let time=-1,position=0;
  const validLatch=n=>n===null||Number.isInteger(n)&&n>=0&&n<=15;
  const validState=state=>state===null||(
    state&&["starting","spu","unix"].includes(state.mode)&&
    validLatch(state.spuDiagnosticLatch)&&validLatch(state.iopDiagnosticLatch)&&
    state.boardLeds&&typeof state.boardLeds==="object"&&!Array.isArray(state.boardLeds)&&
    Object.entries(state.boardLeds).length<=32&&Object.entries(state.boardLeds).every(([key,v])=>
      /^[a-z0-9_]{1,24}$/i.test(key)&&(v===null||v&&typeof v.green==="boolean"&&(v.red===null||typeof v.red==="boolean")))
  );
  if(!Array.isArray(snap.timeline)||snap.timeline.length>10000||length<1||length>256*1024)
    throw new Error("Invalid boot replay timeline.");
  for(const [ms,end,state] of snap.timeline){
    if(!Number.isSafeInteger(ms)||ms<time||ms>3600000||
       !Number.isSafeInteger(end)||end<position||end>length||!validState(state))
      throw new Error("Invalid boot replay frame.");
    time=ms;position=end;
  }
  if(position!==length)throw new Error("Incomplete boot replay.");

  return {bytes:await getAsset(fetcher,origin,"/"+name,"application/octet-stream",length),timeline:snap.timeline};
}

export function diskAdapter(manifest, blocks=new DiskBlocks(manifest)) {
  if(Object.keys(manifest.disks).sort().join(",")!=="da0,da1,spu")
    throw new Error("The disk manifest must list exactly SPU, DA0, and DA1.");
  for(const [id,name] of names.entries()){
    if(blocks.geometry(name).sectorCount!==sectors[id])
      throw new Error("Unexpected "+name+" disk geometry.");
  }
  return {
    size(id){return Number.isInteger(id)&&id>=0&&id<names.length?sectors[id]*512:-1;},
    read(id,offset,to){
      if(!Number.isInteger(id)||id<0||id>=names.length||!Number.isSafeInteger(offset)||
         offset<0||!(to instanceof Uint8Array)||offset>sectors[id]*512-to.length)
        throw new Error("Invalid C1 disk request.");
      const n=blocks.read(names[id],offset,to);
      if(n!==to.length)throw new Error("Incomplete "+names[id]+" disk request.");
      return n;
    },
  };
}

// Timing is based on the recorded boot, not on faster guest execution.
async function replayBoot(post,bytes,timeline,current,{now,sleep}){
  let offset=0;
  const start=now();
  for(const [ms,end,state] of timeline){
    const delay=start+ms/20-now();
    if(delay>0)await sleep(delay);
    if(!current())return false;
    const frame=end>offset?bytes.slice(offset,end):null;
    offset=end;
    if(frame||state)post({type:"replay-frame",bytes:frame,state},frame?[frame.buffer]:[]);
  }
  if(offset!==bytes.length)throw new Error("Incomplete boot replay.");
  return true;
}

export function acceptWorker(post,origin,{
  fetcher=globalThis.fetch, readManifest=synchronousFixtureManifest, blocksFor=m=>new DiskBlocks(m,{cacheWindows:512,sectorsPerWindow:128,overlaySectors:0}),
  coreFactory=makeCore, loopFactory=startLoop, replayClock={now:()=>performance.now(),sleep:ms=>new Promise(resolve=>setTimeout(resolve,ms))}, wasmPath="/c1-core.wasm", wasmSize=CORE_BYTES, wasmSha=CORE_SHA256,
}={}) {
  // Generation invalidation prevents a late download/restore from resurrecting a stopped session.
  let seq=0,session=null,active=false;
  return async ({data})=>{
    if(data?.type==="activate"){session?.activate?.();return;}
    if(data?.type==="input"){
      if(!session||(data?.bytes?.byteLength??0)>16384||!session.input(data.bytes))
        post({type:"input-rejected",message:"Console input not accepted."});
      return;
    }
    if(data?.type==="stop"){++seq;session?.stop();session=null;active=false;return;}
    if(data?.type!=="start")return;
    if(active||!["spu","unix"].includes(data.profile)){
      post({type:"error",message:"Invalid C1 start request."});return;
    }
    const generation=++seq;active=true;
    try {
      const [wasm,boot,cop,rom,even,odd]=await Promise.all([
        getAsset(fetcher,origin,wasmPath,"application/wasm",wasmSize),
        getAsset(fetcher,origin,"/boot/boot.bin","application/octet-stream",16896),
        getAsset(fetcher,origin,"/boot/cop.bin","application/octet-stream",32),
        getAsset(fetcher,origin,"/boot/spu-rom.bin","application/octet-stream",32768),
        getAsset(fetcher,origin,"/boot/iop-even.bin","application/octet-stream",8192),
        getAsset(fetcher,origin,"/boot/iop-odd.bin","application/octet-stream",8192),
      ]);
      // Pin the bytes to the locally installed source build before executing it.
      // Loopback HTTP and HTTPS provide Web Crypto; other contexts must not run it.
      if(!globalThis.crypto?.subtle)throw new Error("Secure context required for core verification.");
      const digest=Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256",wasm)),
        n=>n.toString(16).padStart(2,"0")).join("");
      if(digest!==wasmSha)throw new Error("WASM source-build checksum mismatch.");
      if(generation!==seq)return;
      const manifest=readManifest(), media=diskAdapter(manifest,blocksFor(manifest));
      const output=[];let booted=data.profile==="spu",loop=null,tail="",phase=0;
      const send=text=>{if(!loop.input(new TextEncoder().encode(text)))throw new Error("Cannot queue the Convex boot command.");};
      function submitBoot(){
        if(!loop||booted)return;
        if(phase===0&&tail.endsWith("(fp)> ")){phase=1;tail="";send("boot\r");}
        else if(phase===1&&tail.includes("SPU UNIX boot sp1")&&/(?:^|[\r\n]): $/.test(tail)){
          phase=2;tail="";send("dk(1,0)unix\r");
        }else if((phase===1||phase===2)&&tail.endsWith("(spu)> ")){booted=true;tail="";send("/mnt/os/boot\r");}
      }
      const options={
        argv:args,env,media,files:{"/boot.bin":boot,"/cop.bin":cop,"/spu-rom.bin":rom,
          "/iop-even.bin":even,"/iop-odd.bin":odd},
        onSerial(b){
          output.push(b);
          if(!booted){tail=(tail+String.fromCharCode(b)).slice(-1024);submitBoot();}
        },
      };
      let core=await coreFactory(wasm,options),snapshot,replay;
      if(data.skipBoot===true){
        try {
          replay=await restoreBoot({fetcher,origin,manifest,profile:data.profile,core,wasm});
          if(generation!==seq)return;
          output.length=0;booted=true;snapshot="restored";
          post({type:"status",snapshot:"replaying"});
          if(!await replayBoot(post,replay.bytes,replay.timeline,()=>generation===seq,replayClock))return;
        }catch(error){
          if(generation!==seq)return;
          // A partial restore never runs. Start a pristine instance through its ROM.
          output.length=0;tail="";phase=0;booted=data.profile==="spu";
          core=await coreFactory(wasm,options);snapshot="fallback";
        }
      }
      if(generation!==seq)return;
      const activate=()=>{
        if(loop||generation!==seq)return;
        loop=loopFactory(core,{output,post(m,transfer){
        if(generation!==seq)return;
        if(m.type==="status")m={...m,running:true};
        if(m.type==="error"||m.type==="halted"){session=null;active=false;}
        post(m,transfer);
        }});
        submitBoot();
      };
      session={stop:()=>loop?.stop(),input:bytes=>booted&&!!loop&&loop.input(bytes),activate};
      post({type:"ready",snapshot});
      if(snapshot!=="restored")activate();
    }catch(error){
      if(generation===seq){session=null;active=false;post({type:"error",message:String(error.message??error),status:error.status});}
    }
  };
}

if(typeof WorkerGlobalScope!=="undefined"&&globalThis instanceof WorkerGlobalScope)
  self.onmessage=acceptWorker((m,x=[])=>self.postMessage(m,x),self.location.origin);
