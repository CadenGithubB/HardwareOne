#ifndef WEBPAGE_CLI_H
#define WEBPAGE_CLI_H

#include "WebServer_Utils.h"
#include "System_Settings.h"  // gSettings.webCliHistorySize

// Streamed inner content for the CLI page
inline void streamCliInner(httpd_req_t* req, const String& username) {
  // CSS
  httpd_resp_send_chunk(req, R"CSS(
<style>
  html, body { height: 100vh; overflow: hidden; }
  .cli-container {
    background: rgba(0, 0, 0, 0.3);
    border-radius: 15px;
    padding: 12px;
    backdrop-filter: blur(10px);
    border: 1px solid rgba(255, 255, 255, 0.1);
    box-shadow: 0 20px 40px rgba(0, 0, 0, 0.2);
    font-family: 'Courier New', monospace;
    width: 95%;
    max-width: 1400px;
    margin: 0 auto;
    height: 62vh;
    max-height: 75vh;
    min-height: 45vh;
    overflow: hidden;
    display: flex;
    flex-direction: column;
  }
  .cli-header {
    text-align: center;
    font-size: 1.1em;
    margin-bottom: 6px;
    color: #4CAF50;
    font-weight: bold;
  }
  .cli-output {
    background: var(--terminal-bg);
    border: 1px solid var(--border);
    border-radius: 5px;
    padding: 8px;
    flex: 1 1 auto;
    min-height: 60px;
    overflow-y: auto;
    margin-bottom: 6px;
    font-size: 14px;
    line-height: 1.4;
    white-space: pre-wrap;
    color: var(--terminal-fg);
    scroll-behavior: smooth;
  }
  .cli-input-container {
    display: flex;
    align-items: center;
    gap: 8px;
    flex: 0 0 auto;
    min-height: 30px;
    margin-top: 2px;
  }
  .cli-prompt {
    color: #4CAF50;
    font-weight: bold;
  }
  .cli-input {
    flex: 1 1 260px;
    min-width: 140px;
    width: auto;
    background: rgba(255,255,255,0.08);
    border: 1px solid rgba(255,255,255,0.25);
    color: #fff;
    font-family: 'Courier New', monospace;
    font-size: 14px;
    outline: none;
    padding: 6px 8px;
    height: 34px;
    margin-bottom: 0;
    display: block;
    position: relative;
    z-index: 2;
    pointer-events: auto;
    box-sizing: border-box;
  }
  .help-text { display:none; }
  @media (min-width: 1200px) { .content { max-width: 1600px; } }
  @media (min-width: 1600px) { .content { max-width: 90vw; } }
  @media (max-height: 820px) { .cli-container { height: 60vh; max-height: 68vh; padding: 8px; } .cli-header { font-size: 1.0em; margin-bottom: 4px; } .cli-output { padding: 6px; margin-bottom: 4px; min-height: 50px; } .cli-input-container { min-height: 28px; } }
  @media (max-height: 700px) { .cli-container { height: 55vh; max-height: 60vh; padding: 6px; } .cli-header { font-size: 0.95em; margin-bottom: 4px; } .cli-output { padding: 4px; margin-bottom: 4px; min-height: 40px; } .cli-input-container { gap: 6px; min-height: 26px; } }
</style>
)CSS", HTTPD_RESP_USE_STRLEN);

  // Shared file-browser / BondFs helpers (defines window.BondFs for the
  // bonded-device CLI toggle below).
  {
    httpd_resp_send_chunk(req, getFileBrowserScript(), HTTPD_RESP_USE_STRLEN);
  }

  // HTML structure
  String usernameEscaped = username;
  usernameEscaped.replace("<", "&lt;");
  usernameEscaped.replace(">", "&gt;");
  
  httpd_resp_send_chunk(req, R"HTML(
<div class='cli-container'>
  <div class='cli-header'>HardwareOne Command Line Interface</div>
  <div id='cli-target-toggle' style='display:none;justify-content:center;align-items:center;gap:8px;margin-bottom:6px'>
    <span style='font-size:0.8rem;color:var(--muted)'>Target:</span>
    <button id='cli-btn-local' class='btn' onclick='cliSetTarget(false)'>This Device</button>
    <button id='cli-btn-bonded' class='btn' onclick='cliSetTarget(true)'>Bonded Device</button>
  </div>
  <script>try{console.log('[CLI] Section Header ready');}catch(_){}</script>
  <div id='cli-output' class='cli-output'></div>
  <script>try{console.log('[CLI] Section Output ready');}catch(_){}</script>
  <div class='cli-input-container'>
    <span class='cli-prompt'>$</span>
    <input type='text' id='cli-input' class='cli-input' placeholder='Enter command...' autocomplete='one-time-code' data-1p-ignore data-lpignore='true' data-form-type='other'>
    <button id='cli-exec' class='btn'>Execute</button>
  </div>
  <script>try{console.log('[CLI] Section Input ready');}catch(_){}</script>
  <div class='help-text'>Press Enter to execute commands | Type 'help' for command list | Authenticated as: )HTML", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, usernameEscaped.c_str(), HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, R"HTML(</div>
  <script>try{console.log('[CLI] Section HelpText ready');}catch(_){}</script>
</div>
)HTML", HTTPD_RESP_USE_STRLEN);

  // JS: Core init
  httpd_resp_send_chunk(req, R"JS(
<script>
try{console.log('[CLI] Core init start');}catch(_){}
var cliInput = hw.$('cli-input');
var cliOutput = hw.$('cli-output');
var cliExecBtn = hw.$('cli-exec');
window.addEventListener('error', function(e){ try { if(cliOutput){ cliOutput.textContent += ('[JS Error] ' + e.message + '\n'); } } catch(_){} });
var commandHistory = []; var historyIndex = -1; var currentCommand=''; var outputHistory=''; var inHelp=false; var outputBackup=''; var scrolledOnce=false;
var cliBondMode = false;
// Scrub terminal/history/debug copies only; transport still needs the raw input.
// Mask the remainder of nested input too, including quoted or multiline values.
function __cliDisplayCommand(command){
  return (command||'').replace(/\b(llmhttptoken|llmhttpurl)\b([\s\S]*)/i, function(_,key,tail){ return key+(tail.trim()?' ***':tail); });
}
// Typed arguments can be secrets (login, useradd, wifiadd, passphrases), and
// only the device knows which. Until it answers, the page shows and keeps no
// more than the verb; the kept copy is the device's redacted line.
function __cliVerb(command){ var m=/^\s*(\S+)/.exec(command||''); return m?m[1]:''; }
function __cliPendingDisplay(command){ var verb=__cliVerb(command); return verb+(/\S\s+\S/.test((command||'').trim())?' \u2026':''); }
function __cliReplyDisplay(r,command){
  var shown=null;
  try{ var v=r&&r.headers?r.headers.get('X-Cmd-Display'):null; if(v){ shown=decodeURIComponent(v); } }catch(_){ shown=null; }
  return shown ? __cliDisplayCommand(shown) : __cliVerb(command);
}
function __cliRemember(display){
  if (!display || commandHistory[commandHistory.length - 1] === display) return;
  commandHistory.push(display); if (commandHistory.length > (window.__cliHistoryMax || 50)) commandHistory.shift();
  try{ localStorage.setItem('cliHistory', JSON.stringify(commandHistory)); }catch(_){}
}
hw.on(cliExecBtn, 'click', function(){ if(window.executeCommand) executeCommand(); });
hw.on(cliInput, 'keydown', function(e){ if(e.key==='Enter' && window.executeCommand){ executeCommand(); } });
try{console.log('[CLI] Core init ready');}catch(_){}
</script>
)JS", HTTPD_RESP_USE_STRLEN);

  // JS: history cap from gSettings.webCliHistorySize (number of commands kept)
  {
    int wch = gSettings.webCliHistorySize;
    if (wch < 1) wch = 1; else if (wch > 100) wch = 100;
    char wchBuf[80];
    int wchLen = snprintf(wchBuf, sizeof(wchBuf), "<script>try{window.__cliHistoryMax=%d;}catch(_){ }</script>", wch);
    if (wchLen > 0) httpd_resp_send_chunk(req, wchBuf, wchLen);
  }

  // JS: Session/init
  httpd_resp_send_chunk(req, R"JS(
<script>
try{console.log('[CLI] Session/init start');}catch(_){}
// Before the device sent X-Cmd-Display this page stored typed commands as
// typed (wifiadd passwords, login, tokens). The sign-in page clears the store
// at every logout, but a device whose web login is bypassed never shows it:
// drop a store without the current format mark once, before reading it.
try{ if(localStorage.getItem('cliStoreV')!=='2'){ ['cliHistory','cliOutputHistory','cliOutputHistoryBackup','cliInHelp'].forEach(function(k){ try{ localStorage.removeItem(k); }catch(_){} }); localStorage.setItem('cliStoreV','2'); } }catch(_){}
try{ commandHistory = JSON.parse(localStorage.getItem('cliHistory') || '[]'); }catch(_){ commandHistory = []; }
historyIndex = -1; currentCommand = '';
try{ inHelp = JSON.parse(localStorage.getItem('cliInHelp') || 'false'); }catch(_){ inHelp=false; }
try{ outputBackup = localStorage.getItem('cliOutputHistoryBackup') || ''; }catch(_){ outputBackup=''; }
var cliResponseGeneration=0; var cliLogRequestGeneration=0; var cliCommandPending=false; var cliLogRequestPending=false; var cliLogsRefused=false;
// Change counter (X-HW1-Log-Seq) of the mirror text on screen. Polls send it as
// ?since= and an unchanged mirror answers 204 with no body. '' whenever the
// screen holds anything else (a command reply, help, bonded output).
var cliLogSeq='';
function __stripAnsi(s){ try{ return (s||'').replace(/\x1B\[[0-9;]*[A-Za-z]/g, ''); }catch(_){ return s; } }
function __applyClear(s){ try{ var ESC=String.fromCharCode(27); var clearSeq=ESC+'[2J'+ESC+'[H'; var idx=(s||'').lastIndexOf(clearSeq); if(idx!==-1){ return s.substring(idx+clearSeq.length); } return s; }catch(_){ return s; } }
function __helpStateFromResponse(r){ try{ var v=r&&r.headers?r.headers.get('X-HW1-CLI-Help'):null; return v==='active'?true:(v==='inactive'?false:null); }catch(_){ return null; } }
function __storeHelpState(active){
  inHelp=!!active;
  try{ localStorage.setItem('cliInHelp', inHelp?'true':'false'); if(!inHelp){ localStorage.removeItem('cliOutputHistoryBackup'); } }catch(_){}
}
try{ if(cliOutput){ cliOutput.textContent=localStorage.getItem('cliOutputHistory')||''; } }catch(_){}
function __applyCliLogReply(reply,responseGeneration,logGeneration){
  if(cliBondMode || !reply || responseGeneration!==cliResponseGeneration || logGeneration!==cliLogRequestGeneration || cliCommandPending){ return; }
  var wasInHelp=inHelp;
  if(reply.unchanged && reply.helpState!==true){ if(reply.helpState===false){ __storeHelpState(false); } return; }
  var cleanText=__stripAnsi(__applyClear(reply.text||''));
  if(reply.helpState===true){
    if(!wasInHelp){
      if(!outputBackup){ outputBackup=cleanText||(cliOutput?cliOutput.textContent:''); }
      try{ localStorage.setItem('cliOutputHistoryBackup',outputBackup); }catch(_){}
      var savedHelp=''; try{ savedHelp=localStorage.getItem('cliOutputHistory')||''; }catch(_){}
      __storeHelpState(true);
      // Help output is captured for its owning tab and deliberately omitted
      // from the shared log mirror. Reuse the last saved terminal surface when
      // another tab (or a reload with stale local state) already owns help.
      if(cliOutput && savedHelp){ cliOutput.textContent=savedHelp; }
    } else {
      __storeHelpState(true);
    }
    cliLogSeq='';
    return; // metadata may update; active help output must never be overwritten
  }
  if(reply.helpState===false){ __storeHelpState(false); outputBackup=''; }
  if(inHelp){ cliLogSeq=''; return; } // no metadata is safer than destroying an active page
  cliLogSeq=reply.seq||'';
  if(cliOutput){ cliOutput.textContent=cleanText||''; try{ localStorage.setItem('cliOutputHistory',cliOutput.textContent); }catch(_){} try{ if(!scrolledOnce){ cliOutput.scrollTop=cliOutput.scrollHeight; scrolledOnce=true; } }catch(_){} }
}
function __requestCliLogs(){
  if(cliBondMode || cliCommandPending || cliLogRequestPending || cliLogsRefused){ return; }
  var responseGeneration=cliResponseGeneration;
  var logGeneration=++cliLogRequestGeneration;
  cliLogRequestPending=true;
  // The shared mirror is admin-only: 401 (signed out) stops the poller, and
  // 403 admin_required (not an admin) stops it for the page's life; the
  // terminal then keeps the replies /api/cli gave. A 403 body never reaches
  // the terminal.
  var logUrl='/api/cli/logs'+((cliLogSeq && !inHelp)?('?since='+encodeURIComponent(cliLogSeq)):'');
  try{ fetch(logUrl, { credentials:'same-origin', cache:'no-store' })
  .then(function(r){ if(r.status===401){ cliStopLogPoller(); return null; } if(r.status===403){ return r.text().then(function(body){ if(String(body||'').indexOf('"admin_required"')>=0){ cliLogsRefused=true; cliStopLogPoller(); } return null; }); } var helpState=__helpStateFromResponse(r); if(r.status===204){ return {unchanged:true,helpState:helpState}; } var seq=''; try{ seq=(r.headers&&r.headers.get('X-HW1-Log-Seq'))||''; }catch(_){ seq=''; } return r.text().then(function(text){ return {text:text,helpState:helpState,seq:seq}; }); })
  .then(function(reply){ cliLogRequestPending=false; __applyCliLogReply(reply,responseGeneration,logGeneration); })
  .catch(function(e){ cliLogRequestPending=false; cliLogSeq=''; try{ console.debug('[CLI] logs fetch error: '+e.message); }catch(_){} }); }catch(_){ cliLogRequestPending=false; }
}
// Always ask once. Periodic calls below retry a transient failure and continue
// reading metadata while help is active without applying the mirrored body.
__requestCliLogs();
function cliStopLogPoller(){ try{ if(window.__cliPoller){ clearInterval(window.__cliPoller); window.__cliPoller=null; } }catch(_){} }
function cliStartLogPoller(){
  // Exactly one local-logs poller, and NEVER while targeting the bonded peer.
  // The device HTTP server has only 5 sockets with LRU purge on; an always-on
  // /api/cli/logs poll competes with BondFs.exec's fetches for the last socket
  // and gets an in-flight bonded request force-closed (browser: "Load failed").
  cliStopLogPoller();
  if (cliBondMode || cliLogsRefused) return;
  try {
    window.__cliPoller = setInterval(function(){
      if (cliBondMode) { cliStopLogPoller(); return; }  // stopped the moment we switch to bonded
      __requestCliLogs();
    }, 500);
  } catch(e) { try{ console.debug('[CLI] polling init error: ' + e.message); }catch(_){} }
}
cliStartLogPoller();
try{ window.addEventListener('beforeunload', function(){ try{ if(window.__cliPoller){ clearInterval(window.__cliPoller); window.__cliPoller=null; } }catch(_){ } }, {capture:true}); }catch(_){ }
if(cliInput){ cliInput.addEventListener('keydown', function(e){
  if (e.key === 'ArrowUp') { e.preventDefault(); if (historyIndex === -1) { currentCommand = cliInput.value; } if (historyIndex < commandHistory.length - 1) { historyIndex++; cliInput.value = commandHistory[commandHistory.length - 1 - historyIndex]; } }
  else if (e.key === 'ArrowDown') { e.preventDefault(); if (historyIndex > 0) { historyIndex--; cliInput.value = commandHistory[commandHistory.length - 1 - historyIndex]; } else if (historyIndex === 0) { historyIndex = -1; cliInput.value = currentCommand; } }
}); }
try{console.log('[CLI] Session/init ready');}catch(_){}
</script>
)JS", HTTPD_RESP_USE_STRLEN);

  // JS: Execute handler
  httpd_resp_send_chunk(req, R"JS(
<script>
try{console.log('[CLI] Execute handler ready');}catch(_){}
function executeCommand(){
  try { console.debug('[CLI] execute start'); } catch(_){}
  var command = (cliInput && cliInput.value ? cliInput.value : '').trim();
  if (!command) return;
  if (cliBondMode) { runBondedCommand(command); return; }
  var pendingDisplay = __cliPendingDisplay(command);
  var responseGeneration=++cliResponseGeneration;
  ++cliLogRequestGeneration; // invalidate bootstrap/poll replies already in flight
  cliLogSeq=''; // the reply changes the screen: the next poll fetches the whole mirror
  cliCommandPending=true;
  var outputBeforeCommand = cliOutput ? cliOutput.textContent : '';
  historyIndex = -1; currentCommand = '';
  // Verb only while pending; the reply's X-Cmd-Display replaces this line.
  if (cliOutput) { cliOutput.textContent += ('$ ' + pendingDisplay + '\n'); }
  try { console.debug('[CLI] fetch start: ' + pendingDisplay); } catch(_){}
  // 401: this tab's own session ended (logout, revoke, or the user's own
  // password change, which ends every web session). Keep only the verb and
  // go to the sign-in page, which shows why. hw.postForm already rejects a
  // 401 with auth_required; a raw 401 reply is handled the same way.
  function signedOut(){
    cliCommandPending=false; cliStopLogPoller();
    __cliRemember(__cliVerb(command));
    if (cliOutput) { cliOutput.textContent = outputBeforeCommand + '$ ' + __cliVerb(command) + '\n'; try{ localStorage.setItem('cliOutputHistory', cliOutput.textContent); }catch(_){} }
    try { window.location.href = '/login'; } catch(_){}
  }
  // This is the human terminal. Other /api/cli users default to machine mode
  // so their polls/buttons cannot answer a pending confirmation. The reply,
  // a refusal included, prints in the terminal, so no refusal toast.
  hw.postForm('/api/cli', { cmd: command, capture: '1', interactive: '1' }, { hwQuietRefusal: true })
  .then(function(r){ if(r.status===401){ return {signedOut:true}; } var helpState=__helpStateFromResponse(r); var display=__cliReplyDisplay(r,command); return r.text().then(function(text){ return {result:text,helpState:helpState,display:display,status:r.status,ok:r.ok}; }); })
  .then(function(reply){
    if(responseGeneration!==cliResponseGeneration){ return; }
    if(reply.signedOut){ signedOut(); return; }
    cliCommandPending=false;
    __cliRemember(reply.display);
    if (cliOutput) { cliOutput.textContent = outputBeforeCommand + '$ ' + reply.display + '\n'; }
    var result=reply.result||'';
    try { console.debug('[CLI] fetch ok, len=' + result.length); } catch(_){}
    var wasInHelp=inHelp;
    if(reply.helpState===true && !wasInHelp){
      outputBackup=outputBeforeCommand;
      try{ localStorage.setItem('cliOutputHistoryBackup',outputBackup); }catch(_){}
    }
    if(reply.helpState!==null){ __storeHelpState(reply.helpState); }
    var clearSeq=String.fromCharCode(27)+'[2J'+String.fromCharCode(27)+'[H';
    var cleanResult=__stripAnsi(__applyClear(result));
    if(wasInHelp && reply.helpState===false){
      if(cliOutput){ cliOutput.textContent=outputBackup||''; if(cleanResult){ cliOutput.textContent+=cleanResult+(cleanResult.slice(-1)==='\n'?'':'\n'); } }
      outputBackup='';
    } else if(result.indexOf(clearSeq)!==-1){
      if(cliOutput){ cliOutput.textContent=cleanResult; }
    } else if(cliOutput){
      cliOutput.textContent+=cleanResult+(cleanResult&&cleanResult.slice(-1)!=='\n'?'\n':'');
    }
    try{ localStorage.setItem('cliOutputHistory',cliOutput?cliOutput.textContent:''); }catch(_){}
    if(cliInput){ cliInput.value=''; cliInput.focus(); }
  })
  .catch(function(e){ if(responseGeneration!==cliResponseGeneration){ return; } if(e && e.message==='auth_required'){ signedOut(); return; } cliCommandPending=false; __cliRemember(__cliVerb(command)); if (cliOutput) { cliOutput.textContent = outputBeforeCommand + '$ ' + __cliVerb(command) + '\n'; } try { console.debug('[CLI] fetch error: ' + e.message); } catch(_){} var errorMsg='Error: ' + e.message + '\n'; if (cliOutput) { cliOutput.textContent += errorMsg; try{ localStorage.setItem('cliOutputHistory', cliOutput.textContent); }catch(_){} } if (cliInput) { cliInput.value=''; cliInput.focus(); } });
}
try { console.debug('[CLI] EOF'); } catch(_){}
function clearHistory() {
  localStorage.removeItem('cliHistory');
  localStorage.removeItem('cliOutputHistory');
  commandHistory = [];
  cliOutput.textContent = '';
  cliLogSeq = '';
  historyIndex = -1;
}

// ===========================================================================
// Bonded-device CLI toggle (master only). Routes typed commands to the peer's
// CLI over the bond session token via the shared window.BondFs.exec helper.
// The toggle is revealed ONLY when this device is bonded AND is the master.
// ===========================================================================
function cliInitBondToggle(){
  if (!window.BondFs) return;
  window.BondFs.checkAvailable(function(ok){
    if (!ok) return;
    var t = hw.$('cli-target-toggle');
    if (t) t.style.display = 'flex';
    cliSetTarget(false);
  });
}

function cliSetTarget(bonded){
  var wasBondMode = cliBondMode;
  cliBondMode = !!bonded;
  cliLogSeq = '';
  if(cliBondMode){ ++cliLogRequestGeneration; }
  // Free up a socket for the bonded fetches; resume local log polling when back
  // on "This Device". See cliStartLogPoller() for why this matters.
  try { if (cliBondMode) { cliStopLogPoller(); } else { cliStartLogPoller(); } } catch(_){}
  var bl = hw.$('cli-btn-local');
  var bb = hw.$('cli-btn-bonded');
  if (bl) bl.style.opacity = cliBondMode ? '0.55' : '1';
  if (bb) bb.style.opacity = cliBondMode ? '1' : '0.55';
  if (cliOutput) {
    if (cliBondMode) {
      cliOutput.textContent = '[Bonded device CLI] Commands run on the bonded peer.\n';
    } else if (wasBondMode) {
      // Leaving the peer's CLI: drop its output. Not on the first call (the
      // toggle appearing), which would wipe the local history; an account
      // that may not read the mirror would never get it back.
      cliOutput.textContent = '';
      try { localStorage.setItem('cliOutputHistory', ''); } catch(_){}
    }
  }
  if (cliInput) cliInput.focus();
}

function runBondedCommand(command){
  if (!window.BondFs) { if(cliOutput){ cliOutput.textContent += 'Error: bonded helper unavailable\n'; } return; }
  // The bonded peer's reply carries no redacted line, so only the verb is kept.
  var displayCommand = __cliPendingDisplay(command);
  __cliRemember(displayCommand);
  historyIndex = -1; currentCommand = '';
  if (cliOutput) { cliOutput.textContent += ('[bonded]$ ' + displayCommand + '\n'); cliOutput.scrollTop = cliOutput.scrollHeight; }
  if (cliInput) { cliInput.value=''; cliInput.disabled = true; }
  window.BondFs.exec(command, {
    onResult: function(lines, err){
      if (cliOutput) {
        if (err) {
          cliOutput.textContent += ('[error: ' + err + ']\n');
        } else if (lines && lines.length) {
          cliOutput.textContent += (lines.join('\n') + '\n');
        }
        cliOutput.textContent += '\n';
        cliOutput.scrollTop = cliOutput.scrollHeight;
      }
      if (cliInput){ cliInput.disabled = false; cliInput.focus(); }
    }
  });
}

try{ cliInitBondToggle(); }catch(e){ try{ console.debug('[CLI] bond toggle init error: ' + e.message); }catch(_){} }
</script>
)JS", HTTPD_RESP_USE_STRLEN);
}

#endif
