// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Optional browser usage and feedback client.
// Structure: startUsage(), observeUsage() and endUsage() manage session
// milestones and duration; post() sends bounded report data. enableFeedback()
// attaches the explicitly submitted feedback controls.
const post=(path,payload)=>fetch(path,{method:"POST",credentials:"omit",cache:"no-store",
  redirect:"error",headers:{"Content-Type":"application/json"},keepalive:true,body:JSON.stringify(payload)});
const el=id=>document.getElementById(id);
let session=null, sequence=0;
function snapshot(s){
  const at=performance.now();
  if(s.since!==null){s.ms+=at-s.since;s.since=at;}
  const payload={session:s.id,mode:s.mode,seconds:Math.min(28800,Math.floor(s.ms/1000)),milestones:[...s.flags]};
  void post("/feedback/usage",payload).catch(()=>{});
}
function visibility(){
  if(!session)return;
  snapshot(session);
  session.since=document.hidden?null:performance.now();
}
export function endUsage(){
  if(!session)return;
  snapshot(session);
  session=null;
}
export function startUsage(wanted,skipBoot=false){
  endUsage();
  if(!el("count-usage").checked)return;
  const id=Array.from(crypto.getRandomValues(new Uint8Array(16)),b=>b.toString(16).padStart(2,"0")).join("");
  session={id,mode:wanted==="spu"?"local":"secure",ms:0,since:document.hidden?null:performance.now(),
    flags:new Set(skipBoot?["skip"]:[]),line:"",unix:false,revision:++sequence};
  snapshot(session);
}
export function observeUsage(output,phase){
  if(!session)return;
  const s=session;
  const lines=(s.line+output).split(/[\r\n]+/);
  s.line=(lines.pop()||"").slice(-180);
  const old=s.flags.size;
  if(phase==="unixReady"){s.flags.add("unix");s.unix=true;}
  for(const line of [...lines,s.line]){
    if(/^\(fp\)>/.test(line))s.flags.add("fp");
    if(/^\(spu\)>/.test(line))s.flags.add("spu");
    if(!s.unix&&/^ *Test ['"][a-z][a-z0-9_-]{1,23}\.t['"](?:\s|$)/i.test(line))
      s.flags.add("diagnostic");
  }
  if(old!==s.flags.size)snapshot(s);
}
export function enableFeedback(){
  const choice=el("count-usage");
  choice.addEventListener("change",()=>{if(!choice.checked)endUsage();});
  document.addEventListener("visibilitychange",visibility);
  window.addEventListener("pagehide",()=>{if(session)snapshot(session);});
  setInterval(()=>{if(session&&!document.hidden)snapshot(session);},30_000);
  const button=el("share-transcript"), dialog=el("feedback-review"), text=el("feedback-text");
  const send=el("send-transcript"), status=el("feedback-status");
  button.addEventListener("click",()=>{
    const full=el("transcript-buffer").textContent;
    text.value=full.slice(-45_000);
    status.textContent=full.length>45_000?"The preview contains only the most recent console text.":"";
    dialog.showModal();
  });
  el("cancel-transcript").addEventListener("click",()=>dialog.close());
  dialog.addEventListener("close",()=>{text.value="";status.textContent="";});
  send.addEventListener("click",async()=>{
    if(send.disabled||!text.value.trim())return;
    if(new TextEncoder().encode(text.value).length>48_000){status.textContent="Shorten the transcript to 48 KB or less.";return;}
    send.disabled=true;
    status.textContent="Sending…";
    try{
      const response=await post("/feedback/transcript",{transcript:text.value});
      if(response.status!==201)throw Error();
      dialog.close();
      el("status").textContent="Transcript sent. Thank you.";
    }catch{status.textContent="The transcript wasn’t sent. You can try again or cancel.";}
    finally{send.disabled=false;}
  });
}
