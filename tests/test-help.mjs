// Copyright (c) 2026 Camiel Vanderhoeven
// SPDX-License-Identifier: GPL-3.0-or-later
// Module purpose: Context-sensitive browser help regression.
// Structure: A minimal Elem DOM double and extracted renderTips() renderer
// exercise actual context-sensitive help text and action controls.
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
const s=readFileSync("src/app/static/app.js","utf8");
const f=s.slice(s.indexOf("function renderTips(){"),s.indexOf("\nlet bootOptions"));
class Elem {
  constructor(){this.dataset={}; this.nodes=[];this.textContent="";}
  append(...x){this.nodes.push(...x);}
  replaceChildren(){this.nodes=[];}
  get text(){return this.textContent+this.nodes.map(n=>typeof n==="string"?n:n.text).join("");}
}
const target=new Elem(),doc={createElement:()=>new Elem()};
const invoke=new Function("document","$","nativeLoginHelp","guestHelp",`const running=true,frontReady=true,helpPhase="unixReady",authorized=true,profile="unix";${f}\nrenderTips();`);
invoke(doc,()=>target,true,{user:"user",root:"toor"});assert.match(target.text,/user \/ user.*root \/ toor/);assert.doesNotMatch(target.text,/Fortran/);
invoke(doc,()=>target,false,{user:"user",root:"toor"});assert.match(target.text,/Fortran/);assert.match(target.text,/TERM=vt100 vi filename/);assert.doesNotMatch(target.text,/root \/ toor/);
console.log("Login account tips and shell program tips both pass.");
