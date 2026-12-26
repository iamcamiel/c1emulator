// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: WebAssembly instantiation and host execution adapter.
// Structure: makeWasi() supplies constrained file operations; makeCore()
// instantiates the module and connects the bounded media/serial APIs.
// startLoop() schedules core stepping and reports state without executing
// guest instructions itself.
const text = new TextEncoder();
const str = new TextDecoder();
const MAX_INPUT = 16384;
const ACCESS = 2, BADF = 8, INVAL = 28, NOENT = 44, NOSYS = 52;
// The WASI adapter exposes only the pre-supplied ROM files; disk sectors use the separate bounded media interface.
function makeWasi(getMem, files, environment, onLog) {
  const view = () => new DataView(getMem().buffer);
  const bytes = (p, n) => new Uint8Array(getMem().buffer, p, n);
  const env = Object.entries(environment).map(([k,v])=>text.encode(k+"="+v+"\0"));
  const fds = new Map();
  let nextFd=4, logBytes=0;
  const calls = {
    environ_sizes_get(n,s){ const d=view();d.setUint32(n,env.length,true);d.setUint32(s,env.reduce((n,x)=>n+x.length,0),true);return 0; },
    environ_get(p,s){ const d=view(); for(const val of env){d.setUint32(p,s,true);bytes(s,val.length).set(val);p+=4;s+=val.length;}return 0; },
    clock_time_get(id,precision,p){if(id!==0&&id!==1)return INVAL;view().setBigUint64(p,BigInt(Math.floor((id===0?Date.now():performance.now())*1e6)),true);return 0;},
    fd_prestat_get(fd,p){if(fd!==3)return BADF;const d=view();d.setUint32(p,0,true);d.setUint32(p+4,1,true);return 0;},
    fd_prestat_dir_name(fd,p,n){if(fd!==3)return BADF;if(n<1)return INVAL;bytes(p,1)[0]=47;return 0;},
    path_open(fd,lookup,p,n,flags,rights,inherit,fdFlags,out){
      if(fd!==3)return BADF;if(n>256||flags||(rights&64n)||fdFlags)return ACCESS;
      const key="/"+str.decode(bytes(p,n)).replace(/^\/+/, "");
      const data=files[key];
      if(!(data instanceof Uint8Array))return NOENT;
      if(fds.size>=32)return ACCESS;
      const id=nextFd++;fds.set(id,{key,data, offset:0});view().setUint32(out,id,true);return 0;
    },
    fd_fdstat_get(fd,p){if(fd>3&&!fds.has(fd))return BADF;bytes(p,24).fill(0);bytes(p,1)[0]=fd===3?3:fd<=2?2:4;const d=view();d.setBigUint64(p+8,~0n,true);d.setBigUint64(p+16,~0n,true);return 0;},
    fd_fdstat_set_flags(){return NOSYS;},
    fd_close(fd){return fds.delete(fd)||fd<=3?0:BADF;},
    fd_read(fd,ios,count,out){
      const f=fds.get(fd);if(!f&&fd!==0)return BADF;
      let total=0;const d=view();
      for(let i=0;f&&i<count;i++){const p=d.getUint32(ios+i*8,true), len=d.getUint32(ios+i*8+4,true);const part=f.data.subarray(f.offset,f.offset+len);bytes(p,part.length).set(part);f.offset+=part.length;total+=part.length;if(part.length<len)break;}
      d.setUint32(out,total,true);return 0;
    },
    fd_seek(fd,delta,from,out){
      const f=fds.get(fd);if(!f)return BADF;
      if(from<0||from>2)return INVAL;
      const off=BigInt(from===0?0:from===1?f.offset:f.data.length)+delta;
      if(off<0n||off>BigInt(Number.MAX_SAFE_INTEGER))return INVAL;
      f.offset=Number(off);view().setBigUint64(out,off,true);return 0;
    },
    fd_write(fd,ios,count,out){
      if(fd!==1&&fd!==2)return BADF;
      let total=0;const d=view();
      for(let i=0;i<count;i++){const p=d.getUint32(ios+i*8,true),len=d.getUint32(ios+i*8+4,true);total+=len;
        const keep=Math.min(len,65536-logBytes);if(keep>0){logBytes+=keep;onLog(str.decode(bytes(p,keep)));}
      }
      d.setUint32(out,total,true);return 0;
    },
    proc_exit(code){throw new Error("WASI exited: "+code);}
  };
  return {calls,
    save:()=>({nextFd,fds:Array.from(fds,([id,f])=>[id,f.key,f.offset])}),
    load(state) {
      if(!Number.isSafeInteger(state?.nextFd)||state.nextFd<4||!Array.isArray(state.fds)||state.fds.length>32)throw new Error("Invalid snapshot file state.");
      fds.clear();
      for(const [id,key,offset] of state.fds){
        if(!Number.isSafeInteger(id)||id<4||id>=state.nextFd||fds.has(id)||!Object.hasOwn(files,key)||
           !Number.isSafeInteger(offset)||offset<0)throw new Error("Invalid snapshot descriptor.");
        fds.set(id,{key,data:files[key],offset});
      }
      nextFd=state.nextFd;
    }
  };
}
export async function makeCore(wasm, {files=Object.create(null),argv,env={},media=null,onSerial,onLog=()=>{}}) {
  let e;
  const wasi = makeWasi(()=>e.memory,files,env,onLog);
  const x = await WebAssembly.instantiate(wasm, {
    wasi_snapshot_preview1:wasi.calls,
    env:{c1_host_tx:onSerial,tmpfile:()=>0},
    c1_host:{
      media_size:id=>media?.size(id)??0,
      media_read:(id,offset,ptr,n)=>media?.read(id,offset>>>0,new Uint8Array(e.memory.buffer,ptr,n))??-1
    },
  });
  e=(x.instance??x).exports;
  e._initialize();
  const ptr=e.malloc(4*(argv.length+1)), args=[];
  if(!ptr)throw new Error("WASM argument allocation failed");
  let rc;
  try {
    for(let i=0;i<argv.length;i++){
      const b=text.encode(argv[i]+"\0"), p=e.malloc(b.length);
      if(!p)throw new Error("WASM string allocation failed");
      args.push(p);
      new Uint8Array(e.memory.buffer,p,b.length).set(b);
      new DataView(e.memory.buffer).setUint32(ptr+i*4,p,true);
    }
    new DataView(e.memory.buffer).setUint32(ptr+argv.length*4,0,true);
    rc=e.c1_start(argv.length,ptr);
  } finally {for(const p of args)e.free(p);e.free(ptr);}
  if(rc!==0)throw new Error("C1 initialization failed ("+rc+").");
  const keys=[];
  for(let i=0;i<e.c1_led_count();i++){
    const m=new Uint8Array(e.memory.buffer),start=e.c1_led_key(i);
    keys.push(str.decode(m.subarray(start,m.indexOf(0,start))));
  }
  return {
    // At a step boundary the reactor state is resident in linear memory; preserve its WASI file descriptors too.
    saveState(){return {memory:new Uint8Array(e.memory.buffer),wasi:wasi.save()};},
    prepareSnapshot(size,state){
      const initial=e.memory.buffer.byteLength;
      if(!Number.isSafeInteger(size)||size<initial||size%65536||size>384*1024*1024)throw new Error("Invalid CPU snapshot size.");
      if(size>initial)e.memory.grow((size-initial)/65536);
      wasi.load(state);
      const memory=new Uint8Array(e.memory.buffer);memory.fill(0);
      return memory;
    },
    frontROM:()=>typeof e.c1_front_rom==="function"&&!!e.c1_front_rom(), step:n=>e.c1_step(n), input:b=>e.c1_put_byte(b)===1,cycles:()=>e.c1_cycles(),
    probeDisk:()=>e.c1_probe_block_fixture(),
    status(){
      const boardLeds={};
      for(const [i,key] of keys.entries()){
        const v=e.c1_led(i), code=v&7, lights=code-1;
        boardLeds[key]=!code?null:{red:v&8?null:Boolean(lights&1),green:Boolean(lights&2)};
      }
      return {type:"status",mode:["starting","spu","unix"][e.c1_mode()]??"starting",spuDiagnosticLatch:e.c1_latch(),iopDiagnosticLatch:typeof e.c1_iop_latch==="function"?e.c1_iop_latch():null,boardLeds,cycles:e.c1_cycles()};
    },
  };
}

export function startLoop(core, {output,post,now=()=>performance.now(),later=(f,delay)=>setTimeout(f,delay)}) {
  const queue=new Uint8Array(MAX_INPUT);let head=0,tail=0,active=true;
  let previousState="", nextStatus=0;
  function tick() {
    if(!active)return;
    try {
      while(head!==tail&&core.input(queue[head%MAX_INPUT]))head++;
      const start=now(),cycles=core.cycles(),cyclesPerMs=core.frontROM?.()?5400:8000;
      const rc=core.step(24);
      const data=output.splice(0,output.length);
      if(data.length){const bytes=Uint8Array.from(data);post({type:"serial",bytes},[bytes.buffer]);}
      const t=now();
      if(t>=nextStatus){
        const status=core.status(), key=JSON.stringify({...status,cycles:0});
        if(key!==previousState){post(status);previousState=key;}
        nextStatus=t+250;
      }
      if(rc!==0){active=false;post(rc===1?{type:"halted"}:{type:"error",message:"C1 execution stopped ("+rc+")."});return;}
      // Simulated time never accumulates debt while this worker is throttled.
      const duration=(core.cycles()-cycles)/cyclesPerMs;
      later(tick,Math.ceil(Math.max(0,duration-(t-start))));
    }catch(error){active=false;post({type:"error",message:String(error.message??error),status:error.status});}
  }
  later(tick,0);
  return {
    input(data){
      if(!active)return false;
      if(!(data instanceof Uint8Array))return false;
      if(data.length>MAX_INPUT-(tail-head))return false;
      for(const b of data){queue[tail%MAX_INPUT]=b;tail++;}
      return true;
    },
    stop(){active=false;}
  };
}
