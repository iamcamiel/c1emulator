// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Interactive cabinet and console interface.
// Structure: renderSessionView(), renderConsolePhase() and renderTips()
// display the cabinet and prompt-dependent help. chooseBoot() and sendKeys()
// send user actions through LocalConsole, while ingestConsole() forwards
// worker output to xterm.
import {Terminal} from "./xterm-v6.mjs";
import {LocalConsole} from "./local-console.mjs";
import {enableFeedback, startUsage, endUsage, observeUsage} from "./feedback.mjs";
"use strict";
const $=id=>document.getElementById(id);
// A common projective plane keeps the original photo and switch targets aligned.
const keyPlane=document.querySelector(".keyswitch-plane");
function straightenKeyPlane(width){
  if(width<=0)return;
  const s=width/641;
  keyPlane.style.transform="matrix3d("+[
    .971352518,.040995063,0,-.0000277320414/s,
    -.0376094114,.971925354,0,-.0000328641412/s,
    0,0,1,0,
    10.50055894*s,-10.78905398*s,0,1
  ].join(",")+")";
  // Keep the photo-aligned hit regions on their projected plane, but paint
  // their focus/hover rectangles in the untransformed frame.
  const frame=keyPlane.parentElement, bounds=frame.getBoundingClientRect();
  for(const name of ["local","secure"]){
    const hit=$("boot-"+name).getBoundingClientRect();
    for(const [edge,value] of Object.entries({
      left:hit.left-bounds.left-frame.clientLeft,
      top:hit.top-bounds.top-frame.clientTop,
      width:hit.width,height:hit.height
    }))frame.style.setProperty("--switch-"+name+"-"+edge,value+"px");
  }
}
straightenKeyPlane(keyPlane.clientWidth);
new ResizeObserver(entries=>straightenKeyPlane(entries[0].contentRect.width)).observe(keyPlane);
// End keyswitch perspective correction.
const boards=["VPU","VPU","VCU","FASU","IPU","ATU","PCU","MCU",...Array(8).fill("MAU"),null,null,null,null,"IOP","SPU"];
const boardLedFields={0:"vpu1",1:"vpu2",2:"vcu",3:"fasu",4:"ipu",5:"atu",6:"pcu",7:"mcu",20:"iop"};
// Each LEDON bit belongs to a logical MAU, not to the XP's physical slot index.
[4,5,3,6,1,0,7,2].forEach((mau,i)=>{boardLedFields[8+i]="mau"+mau;});
// The four known TRR lamp signals go in the C1 badge bar, above their slots.
const serviceBanks=Object.create(null);
const badgeLampBand=document.createElement("div");badgeLampBand.className="service-trr-band";
badgeLampBand.setAttribute("aria-hidden","true");
const badgeLampGrid=document.createElement("div");badgeLampGrid.className="service-trr-grid";
badgeLampBand.append(badgeLampGrid);document.querySelector(".face").append(badgeLampBand);
for(const board of ["IOP","SPU"]){
  const bank=document.createElement("div");bank.className="service-trr-bank "+board.toLowerCase();
  bank.dataset.board=board;serviceBanks[board]=bank;
  // Logical top-to-bottom bit order; fitted PCB indicator wire order is unverified.
  for(const bit of [3,2,1,0]){
    const lamp=document.createElement("i");lamp.className="led red diagnostic";
    lamp.dataset.trrBit=String(bit);lamp.title="TRR bit "+bit+" (logical order)";
    bank.append(lamp);
  }
  badgeLampGrid.append(bank);
}
for (let i=0;i<boards.length;i++){
  const el=document.createElement("div");el.className="slot";
  const board=boards[i], label="Slot "+(i+1)+": "+(board||"empty");
  el.title=label+(board&&!boardLedFields[i]&&i!==21?" (LEDs not modeled yet)":"");
  el.setAttribute("aria-label",el.title);
  if(board){
    const greenAnchor=document.createElement("span");greenAnchor.className="slot-green";
    const green=document.createElement("i");green.className="led green";greenAnchor.append(green);
    greenAnchor.setAttribute("aria-hidden","true");
    if(board==="SPU"){
      const bank=document.createElement("span");bank.className="diagnostic-lamps";
      for(let unknown=0;unknown<2;unknown++){
        const lamp=document.createElement("i");lamp.className="led red diagnostic";
        lamp.dataset.unmodeled="true";lamp.title="Signal not yet mapped";bank.append(lamp);
      }
      greenAnchor.append(bank);
    }
    el.append(greenAnchor);
    // Keep green/legends aligned with the other cards even without a lower red on SPU.
    const bottom=document.createElement(board==="SPU"?"span":"i");
    bottom.className=board==="SPU"?"led-spacer":"led red lower";
    bottom.setAttribute("aria-hidden","true");el.append(bottom);
    const legend=document.createElement("span");legend.className="slot-legend";
    const number=document.createElement("span");number.className="slot-number";
    number.textContent=String(i+1).padStart(2,"0");
    const name=document.createElement("span");name.className="slot-name";name.textContent=board;
    legend.append(number,name);el.append(legend);
  }
  $("board").append(el);
}
let stream=[], row=0, col=0, escape="", offset=0, running=false, profile="spu", mode="OFFLINE", sending=Promise.resolve();
const frontSequence="123456789ABC";
let frontReady=false,frontBuffer="",frontStarted=false,frontPowerOn=false,frontEpoch=0,lastMachineState={};
let helpPhase="fpBoot", helpLine="";
let showingTranscript=false, endedMessage="", transientConnectionError=false;
function observeHelpOutput(text){
  const lines=(helpLine+text).split(/[\r\n]+/);
  helpLine=(lines.pop()||"").slice(-240);
  function stage(line,complete){
    if(/^\(fp\)>[ \t]*$/.test(line)){helpPhase="fpReady";return;}
    if(/SPU UNIX boot sp1|SPU Unix \(Generated:/.test(line)){helpPhase="spuBoot";return;}
    if(helpPhase==="spuBoot" && /^:[ \t]+$/.test(line)){helpPhase="spuBootstrap";return;}

    if(complete && /^(?:\(spu\)>[ \t]*)?\/mnt\/os\/boot(?:[ \t].*)?$/.test(line)){
      helpPhase="unixBoot";return;
    }
    if(/^\(spu\)>[ \t]*$/.test(line)&&(helpPhase==="spuBoot"||helpPhase==="spuBootstrap")){
      helpPhase=profile==="unix"?"unixBoot":"spuReady";return;
    }
    if(/Convex UNIX Version|vmunix: text:|\/etc\/fsck -p \/dev\/rda|CONVEX UNIX, RELEASE/.test(line)
        && (helpPhase==="unixBoot"||helpPhase==="spuReady")){
      helpPhase="unixBoot";return;
    }
    if(helpPhase==="unixBoot"&&/^(?:[a-z0-9._-]+[ \t]+)?login:[ \t]*$/i.test(line))
      helpPhase="unixReady";
  }
  for(const line of lines)stage(line,true);
  stage(helpLine,false);
}
function clearTerminal(){
  helpPhase="fpBoot";helpLine="";
  showingTranscript=false;endedMessage="";transientConnectionError=false;
  nativeLoginFlow=nativeLoginHelp=false;
  frontEpoch++;frontReady=false;frontBuffer="";frontStarted=false;frontPowerOn=false;lastMachineState={};
  stream=[""];row=col=offset=0;escape="";$("transcript-buffer").textContent="";
  term?.reset();
}
function ingestConsole(text){if(text){frontReady=true;consume(text);}}

function line(y){while(stream.length<=y)stream.push("");return stream[y];}
function limit(){if(stream.length>1600){stream.splice(0,stream.length-1600);row=Math.min(row,1599);}}
function consume(s){
  observeHelpOutput(s);
  observeUsage(s,helpPhase);
  terminal().write(s);
  for(const c of s){
    if(escape){
      escape+=c;
      if(escape==="\x1b[")continue;
      if(escape[1]!=="[" || escape.length>32){escape="";continue;}
      if(!/[A-Za-z]/.test(c))continue;
      const [a=0,b=0]=escape.slice(2,-1).split(";").map(x=>Number(x)||0), n=Math.min(a||1,200);
      if(c==="J"&&a===2){stream=[""];row=col=0;}
      if(c==="K")stream[row]=line(row).slice(0,col);
      if(c==="H"||c==="f"){row=Math.min(1599,Math.max(0,(a||1)-1));col=Math.min(511,Math.max(0,(b||1)-1));line(row);}
      if(c==="A")row=Math.max(0,row-n);
      if(c==="B"){row=Math.min(1599,row+n);line(row);}
      if(c==="C")col=Math.min(511,col+n);
      if(c==="D")col=Math.max(0,col-n);
      escape="";continue;
    }
    if(c==="\x1b"){escape=c;continue;}
    if(c==="\r"){col=0;continue;}
    if(c==="\n"){row++;col=0;line(row);limit();continue;}
    if(c==="\b"||c==="\x7f"){col=Math.max(0,col-1);continue;}
    if(c==="\t"){col=Math.min(511,(col+8)&~7);continue;}
    if(c<" "||c>"~")continue;
    const value=line(row).padEnd(col," ");stream[row]=value.slice(0,col)+c+value.slice(col+1);col=Math.min(511,col+1);
  }
  $("transcript-buffer").textContent=stream.join("\n");
}
const browserConsole=new LocalConsole({
  onAccessExpired:()=>setAccess(false),
  onInputRejected:()=>info("Console input was not accepted. Try again when the prompt is ready."),
});
async function request(path,data){
  if(path==="/status")return browserConsole.status();
  if(path==="/start")return browserConsole.start(data.profile,data.skipBoot);
  if(path==="/stop")return browserConsole.stop();
  if(path==="/input")return browserConsole.input(data.keys);
  const query=new URL(path,location.origin).searchParams;
  if(path.startsWith("/output?"))return browserConsole.output(Number(query.get("offset"))||0,query.get("wait")==="1");
  throw Error("Unknown browser console action.");
}
async function checkBrowserAccess(){
  const res=await fetch("/browser-access",{cache:"no-store",credentials:"same-origin",redirect:"error"});
  if(!res.ok)throw Error("The disk service is only available on the LAN.");
  return (await res.json()).authorized===true;
}
function info(message){$("status").textContent=message;}
function setRunning(value){
  if(running!==value){
    const gen=++consoleGeneration;
    if(value)setTimeout(()=>consoleOutput(gen),0);
  }
  running=value;
  if(value)showingTranscript=false;
  renderSessionView();
}
function renderConsolePhase(){
  const target=$("console-phase");
  const phase=frontReady?helpPhase:"fpBoot";
  let message="";
  if(running){
    switch(phase){
      case "fpBoot": message="Power-on tests in progress, please wait…";break;
      case "fpReady":
        message=profile==="spu"
          ? "Front-panel prompt; type boot to proceed to SPU UNIX or type help for more options."
          : "Front-panel prompt; Secure Execution continues automatically.";
        break;
      case "spuBootstrap":
        message=profile==="spu"&&/^:[ 	]/.test(helpLine)
          ? "SPU disk bootstrap; type dk(1,0)unix and press Enter to load SPU UNIX."
          : "SPU boot in progress, please wait…";
        break;
      case "spuBoot": message="SPU boot in progress, please wait…";break;
      case "spuReady":
        message="SPU prompt; type /mnt/os/boot to proceed to Convex UNIX, or click “What can I try?”";
        break;
      case "unixBoot": message="Convex UNIX boot in progress, please wait…";break;
      case "unixReady":
        message=nativeLoginHelp
          ? "Convex UNIX login. Click “What can I try?” for the demo accounts."
          : "Convex UNIX shell. Click “What can I try?” for things to run.";
        break;
    }
  }
  target.hidden=!message;
  if(target.textContent!==message)target.textContent=message;
}
function renderSessionView(){
  renderConsolePhase();
  $("display").hidden=!(running||showingTranscript);
  $("start").hidden=running||showingTranscript;
  $("display").setAttribute("aria-label",showingTranscript?"Last console output (read-only)":"Terminal output");
  $("display").tabIndex=showingTranscript?0:-1;
  if(term){term.options.disableStdin=!running;sizeTerminal();}
  $("reset").disabled=!running&&!offset;
  $("share-transcript").hidden=!(running||offset);
  $("reset").textContent=running?"Reset":showingTranscript?"Back to keyswitch":offset?"View last output":"Reset";
  document.querySelector("main").classList.toggle("running",running||showingTranscript);
}
let nativeLoginFlow=false,nativeLoginHelp=false;
function updateNativeLoginHelp(){
  if(!running||helpPhase!=="unixReady"){
    nativeLoginFlow=nativeLoginHelp=false;
    return;
  }
  const lastLine=(stream[row]||"").slice(-120).trim();
  if(/^(?:[a-z0-9._-]+[ \t]+)?login:$/i.test(lastLine)){
    nativeLoginFlow=nativeLoginHelp=true;
    return;
  }
  if(/(?:[%$#>])$/.test(lastLine))nativeLoginFlow=false;
  nativeLoginHelp=nativeLoginFlow&&/^password:$/i.test(lastLine);
}
function setMode(state){
  lastMachineState=state;
  const labels={boot:"BOOTING",spu:"SPU",unix:"CONVEX UNIX"};
  const phases={fp_boot:"FRONT PANEL",fp_ready:"FRONT PANEL",spu_bootstrap:"SPU BOOTSTRAP",spu_boot:"SPU BOOTING",unix_boot:"UNIX BOOTING",spu_ready:"SPU",unix_ready:"CONVEX UNIX"};
  mode=!running?"OFFLINE":!frontReady?"FRONT PANEL":phases[state.bootPhase]||labels[state.mode]||"BOOTING";
  const helpPhases={fp_boot:"fpBoot",fp_ready:"fpReady",spu_bootstrap:"spuBootstrap",spu_boot:"spuBoot",unix_boot:"unixBoot",spu_ready:"spuReady",unix_ready:"unixReady"};
  if(running&&helpPhases[state.bootPhase])helpPhase=helpPhases[state.bootPhase];
  $("mode").textContent=mode;
  const bits={power:running,run:running&&state.run===true,attention:running&&state.attention===true};
  for(const lamp of document.querySelectorAll(".cabinet-lamps li"))lamp.classList.toggle("on",!!bits[lamp.dataset.lamp]);
  // Replay the owner's observed power-on lamp state alongside the firmware
  // intro; SPU/IOP diagnostic signals instead follow their native registers.
  const powerOnReplay=running&&!frontReady&&(frontPowerOn||frontStarted);
  const scanLeds=running&&frontReady?state.boardLeds:null;
  const validNibble=v=>running&&Number.isInteger(v)&&v>=0&&v<=15?v:null;
  const spuTRR=validNibble(state.spuDiagnosticLatch),iopTRR=validNibble(state.iopDiagnosticLatch);
  const spuUnix=frontReady&&(state.mode==="spu"||state.mode==="unix");
  for(let i=0;i<boards.length;i++) if(boards[i]){
    const element=$("board").children[i],name=boards[i],board=boardLedFields[i],lamps=board?scanLeds?.[board]:null;
    const green=element.querySelector(".led.green"),red=element.querySelector(".led.lower");
    const trr=name==="SPU"?spuTRR:name==="IOP"?iopTRR:null;
    for(const lamp of serviceBanks[name]?.children??[]){
      const bit=lamp.dataset.trrBit;
      lamp.classList.toggle("on",bit!==undefined&&trr!==null&&Boolean(trr&(1<<Number(bit))));
    }
    const idle=name==="SPU"&&spuUnix&&spuTRR!==null?Boolean(spuTRR&4):null;
    green.classList.toggle("on",name==="SPU"?idle===true:powerOnReplay||lamps?.green===true);
    if(red)red.classList.toggle("on",name!=="IOP"&&(powerOnReplay||lamps?.red===true));
    const nibble=trr===null?"unavailable":"0x"+trr.toString(16).toUpperCase();
    const label="Slot "+(i+1)+": "+name;
    const detail=name==="SPU"?"TRR "+nibble+", four mapped red lamps in logical bit order, two unmapped"
          +(spuUnix?", red TRR3 is heartbeat; green SPU idle "+(idle===null?"unavailable":idle?"on":"off"):"")
      :name==="IOP"?"TRR "+nibble+", four mapped red lamps in logical bit order; green RUN "
          +(lamps?.green===true?"on":lamps?.green===false?"off":"unavailable")+", lower red not modeled"
      :powerOnReplay?"green and red on (power-on replay)"
      :name==="MAU"?(lamps?"green LEDON "+(lamps.green?"on":"off"):"green LEDON not available yet")+", red AUXVCC not modeled"
      :board?(lamps?"scan output, green "+(lamps.green?"on":"off")+", red "+(lamps.red?"on":"off")
          :"scan output not available yet")
      :"LEDs not modeled yet";
    element.title=label+(detail?" ("+detail+")":"");
    element.setAttribute("aria-label",element.title);
  }
  updateNativeLoginHelp();
  renderConsolePhase();
  if(!$("tips").hidden) renderTips();
}
function renderTips(){
  const phase=!running?"offline":!frontReady?"fpBoot":helpPhase;
  const wantLoginHelp=authorized&&phase==="unixReady"&&nativeLoginHelp;
  const target=$("tips"), key=phase+"/"+profile+"/"+(wantLoginHelp?"login":"normal");
  if(target.dataset.tipKey===key)return;
  target.dataset.tipKey=key;
  const paragraph=text=>{const p=document.createElement("p");p.textContent=text;target.append(p);return p;};
  target.replaceChildren();
  if(phase==="fpBoot"){
    paragraph("The original SPU firmware is running its ROM self-tests. SPU UNIX has not started yet.");
    paragraph(profile==="spu"?"Wait for the front-panel prompt, (fp)>.":"Secure Execution will continue automatically after the self-tests.");
  }else if(phase==="fpReady"){
    paragraph("At (fp)>, type help for the original front-panel commands, or boot to start the SPU disk bootstrap.");
  }else if(phase==="spuBootstrap"){
    paragraph(profile==="spu"?"At the disk bootstrap’s : prompt, type dk(1,0)unix and press Enter to load SPU UNIX.":"The disk bootstrap has started. Secure Execution enters dk(1,0)unix automatically.");
  }else if(phase==="spuBoot"||phase==="unixBoot"){
    paragraph(phase==="spuBoot"?"SPU UNIX is starting. Please be patient; this can take a few minutes.":"Convex UNIX is starting and checking its disks. Please be patient.");
    paragraph("Keep this tab open during boot. The original machine’s mechanical drives took longer.");
    paragraph("The NAS supplies read-only disk blocks; changes stay in this browser session.");
  }else if(phase==="unixReady"){
    const code=text=>{const c=document.createElement("code");c.textContent=text;return c;};

    if(wantLoginHelp){
      if(guestHelp){
        paragraph("Guest login for this disposable C1 session. Enter the username in lowercase:");
        paragraph("").append(code("user")," / ",code(guestHelp.user)," · ",code("root")," / ",code(guestHelp.root));
      }else paragraph("Guest login details are unavailable.");
    }else{
      paragraph("").append("For full-screen programs such as vi, run ",code("TERM=vt100 vi filename"),". In csh, use ",code("setenv TERM vt100")," before launching the program.");
      const example=(name,commands)=>{
        const title=document.createElement("strong");title.textContent=name;
        paragraph("").append(title);
        const block=document.createElement("pre");block.append(code(commands));target.append(block);
      };
      paragraph("").append("Compile and run a Hello World program from your home directory (",code("cd"),"). Enter each line at the shell prompt.");
      example("C","cc -o hello-c /usr/demo/hello.c\n./hello-c");
      example("Fortran","/usr/convex/fc -o hello-f /usr/demo/hello.f\n./hello-f");
      paragraph("").append(code("-o")," names the executable; ",code("./")," runs it from the current directory.");
      paragraph("").append("Read the source with ",code("cat /usr/demo/hello.c")," or ",code("cat /usr/demo/hello.f"),".");
      paragraph("").append("Try XFOIL, a text-based airfoil solver. From the ",code("user")," account’s home directory:");
      example("XFOIL","make\n./xfoil");
      paragraph("").append("For a ready-made NACA 0012 case, run ",code("./xfoil < xfoil-demo.in")," instead, then ",code("cat polar.txt"),". Read ",code("more XFOIL-README")," for the interactive steps.");
      paragraph("Reset discards your changes.");
    }
  }else if(phase==="spuReady"){
    const label=(title)=>{const p=paragraph("");const strong=document.createElement("strong");strong.textContent=title;p.append(strong);return p;};
    const code=(text)=>{const c=document.createElement("code");c.textContent=text;return c;};
    label("Boot Convex UNIX: ").append("type ",code("/mnt/os/boot")," at the service-processor prompt.");
    label("Run diagnostics: ").append("type ",code("dshell"),", then ",code("test spu4000")," at the ",code(":")," prompt. Press Enter to accept the default test parameters.");
    paragraph("").append("Also try ",code("ls /mnt")," to list the service disk, or ",code("date")," to show its clock.");
    const docs=paragraph("");
    const link=(text,url)=>{const a=document.createElement("a");a.textContent=text;a.href=url;a.target="_blank";a.rel="noopener noreferrer";return a;};
    docs.append(
      link("SPU UNIX Utilities Manual (PDF)","https://www.vaxbarn.com/pub/pdf/convex/spu/Convex%20SPU%20UNIX%20Utilities%20Manual%20-%20e2%20-%201990-03.pdf"),
      " · ",
      link("How to run C1 diagnostics","https://www.vaxbarn.com/collection/super/convex-c1xp/getting-a-convex-c1-to-pass-all-diagnostics")
    );
  }else{
    paragraph("Choose LOCAL MAINTENANCE for the original (fp)> prompt, or SECURE EXECUTION to boot Convex UNIX.");
  }
}
let bootOptions={}, starting=false, authorized=false, guestHelp=null, accessEpoch=0;
function setAccess(value){
  authorized=value;guestHelp=null;
  const epoch=++accessEpoch;
  bootOptions={spu:value,unix:value};
  bootButtons();
  if(value)fetch("/guest-help",{cache:"no-store",credentials:"same-origin",redirect:"error"})
    .then(res=>res.ok?res.json():null).then(info=>{
      if(epoch!==accessEpoch||!authorized||typeof info?.root!=="string"||typeof info?.user!=="string")return;
      guestHelp=info;
      $("tips").dataset.tipKey="";
      if(!$("tips").hidden)renderTips();
    }).catch(()=>{});
}
async function checkAccess(){
  try{setAccess(await checkBrowserAccess());}
  catch(e){setAccess(false);info(e.message);}
}
function bootButtons(){
  $("boot-local").disabled=starting||!bootOptions.spu;
  $("boot-secure").disabled=starting||!bootOptions.unix;
  $("boot-state").textContent=bootOptions.spu || bootOptions.unix
    ? "Local Maintenance opens the service processor. Secure Execution boots Convex UNIX in this browser."
    : "The reviewed disks are not available. Open this page on the LAN.";
}
let skipCurrentBoot=false,replayPending=false;
async function start(wanted,skipBoot=false){
  if(starting||!bootOptions[wanted])return;
  starting=true;bootButtons();
  try{await request("/start",{profile:wanted,skipBoot});profile=wanted;skipCurrentBoot=skipBoot;replayPending=skipBoot;clearTerminal();startUsage(wanted,skipBoot);frontPowerOn=true;setRunning(true);setMode({});info(skipBoot?"Restoring boot snapshot…":"");focusTerminal();}
  catch(e){info(e.message);}finally{starting=false;bootButtons();}
}
async function polling(){
  const gen=consoleGeneration;
  try{
    const s=await request("/status");
    $("capacity").textContent=s.active?"BROWSER · LOCAL":"BROWSER";
    bootButtons();
    if(s.attached&&!running&&!starting&&gen===consoleGeneration){
      clearTerminal();setRunning(true);setMode({});info("");
    }
  }catch(e){if(!running&&!endedMessage)info(e.message);}
  finally{setTimeout(polling,2000);}
}
let consoleGeneration=0;
function endConsole(gen,reason){
  if(gen!==consoleGeneration)return;
  const explanations={
    disconnected:"Session ended after the browser lost contact.",
    idle:"Session ended after five minutes without keyboard input.",
    session_limit:"Session ended at the 30-minute limit.",
    boot_timeout:"Session ended because booting took too long.",
    guest_exited:"The browser emulator stopped.",
    access_expired:"The LAN disk service is no longer available.",
  };
  endedMessage=(explanations[reason]||"Session ended.")+" Turn the key to start again.";
  frontEpoch++;frontStarted=false;frontPowerOn=false;
  if(frontBuffer){consume(frontBuffer);frontBuffer="";}
  endUsage();
  showingTranscript=false;transientConnectionError=false;
  setRunning(false);setMode({});info(endedMessage);
}
async function consoleOutput(gen){
  if(gen!==consoleGeneration||!running)return;
  let delay=1000;
  try{
    const o=await request("/output?wait=1&offset="+offset);
    if(gen!==consoleGeneration||!running)return;
    profile=o.profile;
    if(o.output){if(o.truncated&&offset===0)clearTerminal();ingestConsole(atob(o.output));}
    offset=o.offset;
    setMode(o.state);
    if(replayPending&&o.state?.snapshot==="restored"&&!document.hidden){
      browserConsole.activate();replayPending=false;info("");
    }else if(replayPending&&o.state?.snapshot==="replaying"){
      info("Replaying startup at 20×…");
    }else if(replayPending&&o.state?.snapshot==="fallback"){
      replayPending=false;info("Snapshot unavailable. Starting a full boot instead.");
    }
    if(!o.running){endConsole(gen,o.endReason);return;}
    if(transientConnectionError){transientConnectionError=false;info("");}
    delay=o.busy?250:0;
  }catch(e){
    if(gen!==consoleGeneration||!running)return;
    if(e.status===404){endConsole(gen,e.endReason);return;}
    transientConnectionError=true;info("Connection interrupted. Reconnecting…");
  }
  setTimeout(()=>consoleOutput(gen),delay);
}
function sendKeys(value){
  if(!running||!frontReady||replayPending)return;
  const gen=consoleGeneration;
  sending=sending.then(async()=>{
    for(let i=0;i<value.length;i+=512){
      if(gen!==consoleGeneration||!running)return;
      const keys=value.slice(i,i+512);await request("/input",{keys});
    }
  }).catch(e=>{if(gen===consoleGeneration&&running)info(e.message);});
}
const bootChoice=$("boot-choice");
let chosenProfile=null;
function chooseBoot(wanted){
  if(starting||running||!bootOptions[wanted]||bootChoice.open)return;
  chosenProfile=wanted;
  bootChoice.returnValue="cancel";
  $("boot-choice-detail").textContent=wanted==="unix"
    ?"A full boot to Convex UNIX can take 15 minutes or more. Skip boot to replay the startup output at 20× and start at the login prompt."
    :"A full boot to Convex UNIX can take 15 minutes or more. You chose Local Maintenance, which stops at the front-panel prompt. Skip boot to replay startup at 20× and resume at that prompt.";
  bootChoice.showModal();
}
bootChoice.addEventListener("close",()=>{
  const wanted=chosenProfile, choice=bootChoice.returnValue;
  chosenProfile=null;
  if(wanted&&(choice==="full"||choice==="skip"))void start(wanted,choice==="skip");
});
$("boot-local").onclick=()=>chooseBoot("spu");
$("boot-secure").onclick=()=>chooseBoot("unix");
$("reset").onclick=async()=>{
  if(!running){
    if(!offset)return;
    showingTranscript=!showingTranscript;
    renderSessionView();info(showingTranscript?"Last console output (read-only).":endedMessage);
    return;
  }
  if(!confirm("Discard this session and start with fresh disks?"))return;
  try{await request("/stop",{});endUsage();clearTerminal();setRunning(false);setMode({});await start(profile,skipCurrentBoot);}
  catch(e){info(e.message);}
};
$("guide").onclick=()=>{$("tips").hidden=!$("tips").hidden;$("guide").setAttribute("aria-expanded",String(!$("tips").hidden));renderTips();};
const terminalDisplay=$("display");
let term=null, fontSize=0;
function closeTips(){
  $("tips").hidden=true;
  $("guide").setAttribute("aria-expanded","false");
}
function sizeTerminal(){
  if(!term||terminalDisplay.hidden)return;
  const w=terminalDisplay.clientWidth-26,h=terminalDisplay.clientHeight-12;
  if(w<=0||h<=0)return;
  const size=Math.max(9,Math.min(17,Math.floor(w/(term.cols*.62)),Math.floor(h/(24*1.17))));
  if(size!==fontSize){fontSize=size;term.options.fontSize=size;}
}
function terminal(){
  if(term)return term;
  term=new Terminal({
    cols:80,rows:24,scrollback:1600,
    fontFamily:"Consolas, Menlo, ui-monospace, monospace",fontSize:14,lineHeight:1.07,
    cursorStyle:"block",cursorBlink:true,allowTransparency:true,screenReaderMode:true,
    theme:{background:"#07100b00",foreground:"#d4efda",cursor:"#d4efda",
      cursorAccent:"#17241b",selectionBackground:"#4d685a"},
  });
  term.open($("terminal"));
  term.textarea?.setAttribute("aria-label","Serial console keyboard");
  term.textarea?.addEventListener("focus",closeTips);
  sizeTerminal();
  new ResizeObserver(sizeTerminal).observe(terminalDisplay);
  // A serial guest may control its screen, not the browser clipboard or navigation.
  term.parser.registerOscHandler(52,()=>true);
  term.parser.registerOscHandler(8,()=>true);
  term.onData(data=>sendKeys(data.replace(/[^\x00-\x7f]/g,"")));
  term.attachCustomKeyEventHandler(event=>{
    if(event.type!=="keydown")return true;
    if(event.key==="Tab"&&!event.ctrlKey&&!event.altKey&&!event.metaKey)return false;
    if(event.key==="PageUp"||event.key==="PageDown"){
      event.preventDefault();term.scrollPages(event.key==="PageUp"?-1:1);return false;
    }
    if(event.ctrlKey&&!event.metaKey&&event.key.toLowerCase()==="c"&&term.hasSelection())return false;
    return true;
  });
  return term;
}
function focusTerminal(){if(running)terminal().focus();}
terminalDisplay.addEventListener("focus",()=>{if(!running)closeTips();});
terminalDisplay.addEventListener("click",()=>{
  if(running&&!term?.hasSelection()){closeTips();focusTerminal();}
});
enableFeedback();clearTerminal();renderSessionView();checkAccess();polling();
