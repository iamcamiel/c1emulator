// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Main-thread client for the emulator worker.
// Structure: LocalConsole.start() creates a worker; #append() tracks serial
// bytes and recognizes firmware/OS phases, while status() exposes current
// state. #wake() and #end() coordinate waiting callers and session lifecycle.
const LIMIT=256*1024;
const START_UNIX="Booting Convex UNIX.  Type ^C to abort";
const LOGIN=/^(?:[a-z0-9._-]+[ \t]+)?login:[ \t]+$/i;
const asciiBytes=value=>Uint8Array.from(value,c=>c.charCodeAt(0));
function error(message,status){return Object.assign(new Error(message),{status});}

export class LocalConsole {
  #session=null;
  #worker;
  #onAccessExpired;
  #onInputRejected;
  constructor({worker=()=>new Worker(new URL("./worker.mjs",import.meta.url),{type:"module"}),
                onAccessExpired=()=>{},onInputRejected=()=>{}}={}){
    this.#worker=worker;this.#onAccessExpired=onAccessExpired;this.#onInputRejected=onInputRejected;
  }
  #wake(s){
    for(const signal of s.waiters)signal();
    s.waiters.clear();
  }
  #end(s,reason){
    if(!s.running)return;
    s.running=false;s.reason=reason;s.worker.terminate();this.#wake(s);
  }
  // Serial prompts can cross transport boundaries; retain an incomplete line separately from scrollback.
  #append(s,bytes){
    let text="";
    for(let i=0;i<bytes.length;i+=4096)text+=String.fromCharCode(...bytes.subarray(i,i+4096));
    s.tail+=text;
    if(s.tail.length>LIMIT){
      const excess=s.tail.length-LIMIT;s.tail=s.tail.slice(excess);s.start+=excess;
    }
    const lines=(s.line+text).split(/[\r\n]+/);
    s.line=lines.pop().slice(-256);
    for(const [index,line] of [...lines,s.line].entries()){
      if(index<lines.length&&line===START_UNIX)s.phase="unix_boot";
      else if(/^\(fp\)>[ \t]+$/.test(line))s.phase="fp_ready";
      else if(/SPU UNIX boot sp1/.test(line))s.phase="spu_bootstrap";
      else if(/SPU Unix \(Generated:/.test(line))s.phase="spu_boot";
      else if(s.phase==="spu_bootstrap"&&index<lines.length&&/^(?::[ \t]*)?dk\(1,0\)unix[ \t]*$/.test(line))s.phase="spu_boot";
      else if(/^\(spu\)>[ \t]+$/.test(line)){
        if(s.phase==="spu_boot"||s.phase==="spu_bootstrap")s.phase=s.profile==="unix"?"unix_boot":"spu_ready";
        else if(s.phase==="unix_boot"&&index>=lines.length)s.phase="spu_ready";
      }
      else if(s.phase==="unix_boot"&&LOGIN.test(line))s.phase="unix_ready";
    }
    this.#wake(s);
  }
  status(){
    return {active:this.#session?.running?1:0,attached:!!this.#session?.running};
  }
  start(profile,skipBoot=false){
    if(profile!=="spu"&&profile!=="unix")throw error("Unknown keyswitch position.",400);
    if(this.#session?.running)throw error("End the current browser session first.",409);
    const worker=this.#worker();
    const s={worker,running:true,reason:null,profile,start:0,tail:"",
             line:"",phase:"fp_boot",status:{},revision:0,seen:-1,waiters:new Set(),inputReady:false,queue:[]};
    this.#session=s;
    worker.onmessage=({data})=>{
      if(this.#session!==s||!s.running)return;
      if(data?.type==="replay-frame"){
        if(data.state){
          const {boardLeds,spuDiagnosticLatch,iopDiagnosticLatch,mode}=data.state;
          s.status={...s.status,boardLeds,spuDiagnosticLatch,iopDiagnosticLatch,mode};
          s.revision++;
        }
        if(data.bytes instanceof Uint8Array)this.#append(s,data.bytes);
        else if(data.state)this.#wake(s);
      }else if(data?.type==="serial"&&data.bytes instanceof Uint8Array)this.#append(s,data.bytes);
      else if(data?.type==="status"||data?.type==="ready"){
        s.status={...s.status,...data};s.revision++;
        if(!s.inputReady&&data.type==="ready"){
          s.inputReady=true;
          for(const bytes of s.queue)s.worker.postMessage({type:"input",bytes},[bytes.buffer]);
          s.queue=[];
        }
        this.#wake(s);
      }else if(data?.type==="input-rejected")this.#onInputRejected();
      else if(data?.type==="halted")this.#end(s,"guest_exited");
      else if(data?.type==="error"){
        const denied=data.status===401||data.code==="access_expired";
        this.#end(s,denied?"access_expired":"guest_exited");
        if(denied)this.#onAccessExpired();
      }
    };
    worker.onerror=()=>{if(this.#session===s)this.#end(s,"guest_exited");};
    worker.postMessage({type:"start",profile,skipBoot:skipBoot===true});
    return {started:true};
  }
  activate(){
    const s=this.#session;
    if(s?.running&&s.status.snapshot==="restored"&&!s.activated){
      s.activated=true;s.worker.postMessage({type:"activate"});
    }
  }
  stop(){
    if(this.#session)this.#end(this.#session,"guest_exited");
    this.#session=null;return {stopped:true};
  }
  input(keys){
    const s=this.#session;
    if(!s?.running)throw error("No running browser session.",404);
    if(typeof keys!=="string"||keys.length>2048||!/^[\x00-\x7f]+$/.test(keys))throw error("Expected serial characters.",400);
    const bytes=asciiBytes(keys);
    if(s.inputReady)s.worker.postMessage({type:"input",bytes},[bytes.buffer]);
    else if(s.queue.reduce((n,x)=>n+x.length,0)+bytes.length<=16384)s.queue.push(bytes);
    else throw error("The browser input queue is full.",429);
    return {accepted:keys.length};
  }
  async output(offset,wait){
    const s=this.#session;
    if(!s)throw error("No browser session.",404);
    if(s.running&&wait&&offset===s.start+s.tail.length&&s.seen===s.revision){
      await new Promise(resolve=>{
        const signal=()=>{clearTimeout(timer);s.waiters.delete(signal);resolve();};
        const timer=setTimeout(signal,250);
        s.waiters.add(signal);
      });
    }
    const begin=Math.min(Math.max(offset,s.start),s.start+s.tail.length);
    s.seen=s.revision;
    return {output:btoa(s.tail.slice(begin-s.start)),offset:s.start+s.tail.length,profile:s.profile,
      truncated:begin===s.start&&s.start>0,running:s.running,endReason:s.reason,
      state:{...s.status,bootPhase:s.phase}};
  }
}
