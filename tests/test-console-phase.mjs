// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Console phase and help-state regression.
// Structure: check() exercises actual prompt observation and phase rendering
// using controlled terminal output and a minimal DOM fixture.
import {readFileSync} from "node:fs";
import assert from "node:assert/strict";
import {LocalConsole} from "../src/app/static/local-console.mjs";
const source=readFileSync(new URL("../src/app/static/app.js",import.meta.url),"utf8");
const code=source.slice(source.indexOf("function renderConsolePhase()"),source.indexOf("function renderSessionView()"));
const observe=source.slice(source.indexOf("function observeHelpOutput("),source.indexOf("function clearTerminal()"));
const phases={fp_boot:"fpBoot",fp_ready:"fpReady",spu_bootstrap:"spuBootstrap",spu_boot:"spuBoot",spu_ready:"spuReady",unix_boot:"unixBoot",unix_ready:"unixReady"};
const setMode=source.match(/const helpPhases=\{[^\n]+\};\n  if\(running&&helpPhases\[state.bootPhase\]\)helpPhase=helpPhases\[state.bootPhase\];/)[0];
const ui=new Function("target","$","assert", "let helpPhase='fpBoot',helpLine='',profile='spu',frontReady=false,running=false,nativeLoginHelp=true;\n"+observe+code+
  "return ({p,chunk,state,live})=>{profile=p;running=live;if(chunk){frontReady=true;observeHelpOutput(chunk);}\n"+setMode+"\nrenderConsolePhase();return target.hidden?'':target.textContent;};");
const html=readFileSync(new URL("../src/app/static/index.html",import.meta.url),"utf8");
assert.match(html, /id="terminal"[\s\S]+id="console-phase" role="status" hidden/);
for (const p of ["spu","unix"]){
  const n={hidden:true,textContent:""}; const show=ui(n,id=>{assert.equal(id,"console-phase");return n;},assert);
  const mock={postMessage(){},terminate(){}};
  const console=new LocalConsole({worker:()=>mock});
  console.start(p);
  assert.equal(show({p,live:false,state:{},chunk:""}),"");
  let offset=0;
  async function check(chunk,phase,message){
    if(chunk)mock.onmessage({data:{type:"serial",bytes:Uint8Array.from(chunk,c=>c.charCodeAt(0))}});
    const o=await console.output(offset,false);offset=o.offset;
    assert.equal(o.state.bootPhase,phase,chunk);
    assert.ok(phases[phase]);
    assert.match(show({p,live:true,state:o.state,chunk:atob(o.output)}),message);
  }
  await check("","fp_boot",/^Power-on tests/);
  await check("1234","fp_boot",/^Power-on tests/);
  await check("\r\n(fp)> ","fp_ready",p==="spu"?/type boot.*type help/:/continues automatically/);
  await check("boot\r\nSPU UNIX boot sp1\r\n","spu_bootstrap",/^SPU boot in progress/);
  await check(": ","spu_bootstrap",p==="spu"?/dk\(1,0\)unix/:/^SPU boot in progress/);
  await check("dk(1,0)unix\r\n","spu_boot",/^SPU boot in progress/);
  await check("(spu)> ",p==="spu"?"spu_ready":"unix_boot",p==="spu"?/\/mnt\/os\/boot/:/^Convex UNIX boot/);
  await check("/mnt/os/boot\r\nBooting Convex UNIX.  Type ^C to abort\r\n","unix_boot",/^Convex UNIX boot/);
  await check("CONVEX UNIX, RELEASE V7.1\r\nlog","unix_boot",/^Convex UNIX boot/);
  await check("in: ","unix_ready",/^Convex UNIX (?:login|shell)/);
  console.stop();
  assert.equal(show({p,live:false,state:{},chunk:""}),"");
}
console.log("PASS: both keyswitch profiles, six requested statuses, bootstrap, split login prompt, offline/reset.");
