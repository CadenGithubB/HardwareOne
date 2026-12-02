/**
 * Microphone Sensor Web UI Components
 * 
 * HTML and JavaScript for microphone sensor card on Sensors page.
 */

#ifndef SYSTEM_MICROPHONE_WEB_H
#define SYSTEM_MICROPHONE_WEB_H

#include "System_BuildConfig.h"

#if ENABLE_WEB_SENSORS && ENABLE_MICROPHONE

#include <esp_http_server.h>
#if ENABLE_DICTATION
#include "System_Transcription_Web.h"
#endif

// Stream microphone sensor card HTML
inline void streamMicrophoneSensorCard(httpd_req_t* req) {
  httpd_resp_send_chunk(req, R"rawliteral(
<div class="sensor-card" id="mic-card">
  <div class="sensor-header">
    <span class="sensor-title">Microphone</span>
    <span class="status-indicator status-disabled" id="mic-status-indicator"></span>
    <span class="status-indicator status-disabled" id="mic-recording-indicator" title="Recording status" style="margin-left:4px"></span>
  </div>
  <div class="sensor-body">
    <div class="sensor-info">
      <div class="info-row"><span>Sample Rate:</span><span id="mic-samplerate">--</span></div>
      <div class="info-row"><span>Bit Depth:</span><span id="mic-bitdepth">--</span></div>
      <div class="info-row"><span>Channels:</span><span id="mic-channels">--</span></div>
    </div>
    <div class="vu-meter-container">
      <div class="vu-meter">
        <div class="vu-meter-fill" id="mic-level-bar" style="width: 0%;"></div>
      </div>
      <span class="vu-meter-label" id="mic-level-text">0%</span>
    </div>
    <div class="sensor-controls">
      <button class="btn btn-primary" id="btn-mic-start">Open</button>
      <button class="btn btn-secondary" id="btn-mic-stop">Close</button>
      <button class="btn btn-info" id="btn-mic-record">Record</button>
      <button class="btn btn-secondary" id="btn-mic-stop-record">Stop Rec</button>
    </div>
    <div style='margin-top:10px'>
      <button class='btn' id='btn-mic-settings-toggle' style='width:100%;background:var(--panel-bg);border:1px solid #dee2e6'>Microphone Settings</button>
    </div>
    <div id='mic-settings' style='display:none;margin-top:10px;padding:10px;background:var(--panel-bg);border:1px solid #dee2e6;border-radius:4px'>
      <div class="adjustments-grid">
        <div class="adjustment-row">
          <label for="mic-gain-slider">Gain: <span id="mic-gain-value">50</span>%</label>
          <input type="range" id="mic-gain-slider" min="0" max="100" value="50" step="5">
        </div>
        <div class="adjustment-row">
          <label for="mic-samplerate-select">Sample Rate:</label>
          <select id="mic-samplerate-select" class="form-select input-fit">
            <option value="8000">8 kHz</option>
            <option value="16000" selected>16 kHz</option>
            <option value="22050">22.05 kHz</option>
            <option value="44100">44.1 kHz</option>
            <option value="48000">48 kHz</option>
          </select>
        </div>
        <div class="adjustment-row">
          <label for="mic-bitdepth-select">Bit Depth:</label>
          <select id="mic-bitdepth-select" class="form-select input-fit">
            <option value="16" selected>16-bit</option>
            <option value="32">32-bit</option>
          </select>
        </div>
      </div>
    </div>
    <div style='margin-top:10px'>
      <button class='btn' id='btn-mic-recordings-toggle' style='width:100%;background:var(--panel-bg);border:1px solid #dee2e6'>Recordings <span id="mic-rec-count">(0)</span></button>
    </div>
    <div class="recordings-section" id="mic-recordings" style='display:none;margin-top:10px;padding:10px;background:var(--panel-bg);border:1px solid #dee2e6;border-radius:4px'>
      <div class="recordings-list" id="mic-recordings-list"></div>
    </div>
)rawliteral", HTTPD_RESP_USE_STRLEN);
#if ENABLE_DICTATION
  streamTranscriptionPanel(req);
#endif
  httpd_resp_send_chunk(req, "</div></div>", HTTPD_RESP_USE_STRLEN);
}

// Stream button bindings for microphone
inline void streamMicrophoneSensorBindButtons(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "bind('btn-mic-start','openmic');bind('btn-mic-stop','closemic');bind('btn-mic-record','micrecord start');bind('btn-mic-stop-record','micrecord stop');", HTTPD_RESP_USE_STRLEN);
}

// Stream microphone-specific JavaScript
inline void streamMicrophoneSensorJs(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "<script>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "try{console.log('[SENSORS] Loading microphone sensor module JS...');}catch(_){ }", HTTPD_RESP_USE_STRLEN);

  // Microphone sensor reader - register in window._sensorReaders
  httpd_resp_send_chunk(req,
    "window._sensorReaders = window._sensorReaders || {};\n"
    "window._sensorReaders.microphone = function() {\n"
    "  var url = '/api/sensors?sensor=microphone&ts=' + Date.now();\n"
    "  return hw.fetchJSON(url)\n"
    "    .then(function(data) {\n"
    "      if (!data) return data;\n"
    "      var statusInd = hw.$('mic-status-indicator');\n"
    "      var recInd = hw.$('mic-recording-indicator');\n"
    "      var srEl = hw.$('mic-samplerate');\n"
    "      var bdEl = hw.$('mic-bitdepth');\n"
    "      var chEl = hw.$('mic-channels');\n"
    "      var levelBar = hw.$('mic-level-bar');\n"
    "      var levelText = hw.$('mic-level-text');\n"
    "      if (statusInd) {\n"
    "        if (data.enabled) {\n"
    "          statusInd.className = 'status-indicator status-enabled';\n"
    "          statusInd.title = 'Active';\n"
    "        } else {\n"
    "          statusInd.className = 'status-indicator status-disabled';\n"
    "          statusInd.title = 'Stopped';\n"
    "        }\n"
    "      }\n"
    "      if (recInd) {\n"
    "        if (data.recording) {\n"
    "          recInd.className = 'status-indicator status-recording';\n"
    "          recInd.title = 'Recording';\n"
    "        } else {\n"
    "          recInd.className = 'status-indicator status-disabled';\n"
    "          recInd.title = 'Not recording';\n"
    "        }\n"
    "      }\n"
    "      hw.setText(srEl, data.sampleRate ? data.sampleRate + ' Hz' : '--');\n"
    "      hw.setText(bdEl, data.bitDepth ? data.bitDepth + '-bit' : '--');\n"
    "      hw.setText(chEl, data.channels ? (data.channels == 1 ? 'Mono' : 'Stereo') : '--');\n"
    "      if (levelBar && data.level !== undefined) {\n"
    "        levelBar.style.width = data.level + '%';\n"
    "        if (data.level > 80) {\n"
    "          levelBar.style.backgroundColor = '#e74c3c';\n"
    "        } else if (data.level > 50) {\n"
    "          levelBar.style.backgroundColor = '#f39c12';\n"
    "        } else {\n"
    "          levelBar.style.backgroundColor = '#2ecc71';\n"
    "        }\n"
    "      }\n"
    "      if (levelText && data.level !== undefined) {\n"
    "        levelText.textContent = data.level + '%';\n"
    "      }\n"
    "      var gainSlider = hw.$('mic-gain-slider');\n"
    "      if (gainSlider && data.gain !== undefined && Date.now() - (window.__micGainTouchedMs || 0) > 2000) {\n"
    "        gainSlider.value = data.gain;\n"
    "        hw.setText('mic-gain-value', data.gain);\n"
    "      }\n"
    "      return data;\n"
    "    })\n"
    "    .catch(function(e) {\n"
    "      console.error('[Sensors] Microphone read error', e);\n"
    "      throw e;\n"
    "    });\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  httpd_resp_send_chunk(req, "window._sensorDataIds = window._sensorDataIds || {};\nwindow._sensorDataIds['microphone'] = 'mic-status';\n", HTTPD_RESP_USE_STRLEN);
  
  // Add recordings loading function
  httpd_resp_send_chunk(req,
    "window.__lastRecCount = -1;\n"
    "window.loadMicRecordings = function() {\n"
    "  hw.fetchJSON('/api/recordings')\n"
    "    .then(function(data){\n"
    "      var list = hw.$('mic-recordings-list');\n"
    "      var countEl = hw.$('mic-rec-count');\n"
    "      if(!list) return;\n"
    "      var count = data.count || 0;\n"
    "      hw.setText(countEl, '(' + count + ')');\n"
    "      if(window.__lastRecCount === count) return;\n"
    "      window.__lastRecCount = count;\n"
    "      list.innerHTML = '';\n"
    "      if(!data.files || data.files.length===0) {\n"
    "        list.innerHTML = '<div class=\"no-recordings\">No recordings</div>';\n"
    "        return;\n"
    "      }\n"
    // Recording names come from the SD card or LittleFS, so each row is built
    // from nodes: the name is only ever text, the audio URL encodes it, and
    // the delete button holds the original name in a closure.
    "      data.files.forEach(function(f){\n"
    "        var name = String(f.name);\n"
    "        var item = document.createElement('div');\n"
    "        item.className = 'recording-item';\n"
    "        var info = document.createElement('div');\n"
    "        info.className = 'rec-info';\n"
    "        var nameEl = document.createElement('span');\n"
    "        nameEl.className = 'rec-name';\n"
    "        nameEl.textContent = name;\n"
    "        var sizeEl = document.createElement('span');\n"
    "        sizeEl.className = 'rec-size';\n"
    "        sizeEl.textContent = Math.round(f.size/1024) + 'KB';\n"
    "        info.appendChild(nameEl); info.appendChild(sizeEl);\n"
    "        var audio = document.createElement('audio');\n"
    "        audio.className = 'rec-audio';\n"
    "        audio.setAttribute('controls', '');\n"
    "        audio.setAttribute('preload', 'none');\n"
    "        var src = document.createElement('source');\n"
    "        src.setAttribute('src', '/api/recordings/file?name=' + encodeURIComponent(name));\n"
    "        src.setAttribute('type', 'audio/wav');\n"
    "        audio.appendChild(src);\n"
    "        var del = document.createElement('button');\n"
    "        del.className = 'btn btn-sm btn-danger rec-delete';\n"
    "        del.textContent = 'X';\n"
    "        del.addEventListener('click', function(){ window.deleteMicRecording(name); });\n"
    // micdelete is a super-admin command (1.0 role tiers): grayed out with the
    // reason below super admin. The firmware still decides.
    "        var R=window.__hwRoleRank||{superadmin:3};\n"
    "        if(typeof window.__hwRank==='number'&&window.__hwRank<R.superadmin){del.disabled=true;del.title='Super admin only';}\n"
    "        item.appendChild(info); item.appendChild(audio); item.appendChild(del);\n"
    "        list.appendChild(item);\n"
    "      });\n"
    "    })\n"
    // A refusal (a guest: recordings are files) is said in the list, not
    // left as an empty panel.
    "    .catch(function(e){\n"
    "      console.error('Failed to load recordings',e);\n"
    "      if(!e || e.status!==403) return;\n"
    "      var list = hw.$('mic-recordings-list');\n"
    "      hw.setText(hw.$('mic-rec-count'), '(-)');\n"
    "      if(list) list.textContent = 'Recordings not available: ' + e.message;\n"
    "      window.__lastRecCount = -1;\n"
    "    });\n"
    "};"
    // micdelete takes the name as one positional quoted token, which
    // CommandArgs::parse ends at the first " and does not unescape: send the
    // name as it is between quotes (a backslash, even a trailing one, is
    // literal there), and refuse a name holding " on the page rather than let
    // it split into extra tokens. A refusal comes back as HTTP 400/403 with
    // the reason in the body, which hw.postFormText carries in the rejection.
    "\nwindow.deleteMicRecording = async function(name) {\n"
    "  name = String(name);\n"
    "  if(name.indexOf('\"') >= 0){ alert('This name cannot be deleted here; use the Files page.'); return; }\n"
    "  if(!(await hwConfirm('Delete ' + name + '?'))) return;\n"
    "  return hw.postFormText('/api/cli',{cmd:'micdelete \"'+name+'\"'})\n"
    "    .then(function(){window.__lastRecCount=-1;window.loadMicRecordings();})\n"
    "    .catch(function(e){alert(e && e.message ? e.message : String(e));});\n"
    "};\n"
    // /api/recordings walks BOTH /sd/recordings and /recordings on the httpd
    // worker, and ESP-IDF's httpd is single-task — every other request (notably
    // the camera preview poll) is blocked for the duration. Measured 1.2 s at 46
    // recordings, and it grows linearly with the file count. So poll only while
    // the panel is actually open. The one startup load keeps the count badge on
    // the collapsed toggle populated; opening the panel refreshes immediately
    // (see btn-mic-recordings-toggle below).
    "window.__micRecPanelOpen = function(){\n"
    "  var d = hw.$('mic-recordings');\n"
    "  return !!d && d.style.display !== 'none';\n"
    "};\n"
    "setTimeout(window.loadMicRecordings, 1000);\n"
    "setInterval(function(){\n"
    "  if (window.__micRecPanelOpen()) window.loadMicRecordings();\n"
    "}, 5000);\n", HTTPD_RESP_USE_STRLEN);
  
  // Add microphone settings event handlers
  httpd_resp_send_chunk(req,
    "function applyMicAdjustment(cmd) {\n"
    "  console.log('[Microphone] Applying adjustment:', cmd);\n"
    "  return hw.postFormText('/api/cli', {cmd: cmd})\n"
    "  .then(function(result) {\n"
    "    console.log('[Microphone] Adjustment result:', result);\n"
    "    return result;\n"
    "  })\n"
    "  .catch(function(e) {\n"
    "    console.error('[Microphone] Adjustment failed:', e);\n"
    "  });\n"
    "}\n"
    "(function initMicSettings() {\n"
    "  var micSettingsToggle = hw.$('btn-mic-settings-toggle');\n"
    "  var micSettingsDiv = hw.$('mic-settings');\n"
    "  if (micSettingsToggle && micSettingsDiv) {\n"
    "    micSettingsToggle.onclick = function() {\n"
    "      micSettingsDiv.style.display = (micSettingsDiv.style.display === 'none') ? 'block' : 'none';\n"
    "    };\n"
    "  }\n"
    "  var micRecordingsToggle = hw.$('btn-mic-recordings-toggle');\n"
    "  var micRecordingsDiv = hw.$('mic-recordings');\n"
    "  if (micRecordingsToggle && micRecordingsDiv) {\n"
    "    micRecordingsToggle.onclick = function() {\n"
    "      var opening = (micRecordingsDiv.style.display === 'none');\n"
    "      micRecordingsDiv.style.display = opening ? 'block' : 'none';\n"
    "      if (opening && window.loadMicRecordings) window.loadMicRecordings();\n"
    "    };\n"
    "  }\n"
    "  var gainSlider = hw.$('mic-gain-slider');\n"
    "  var gainValue = hw.$('mic-gain-value');\n"
    "  var sampleRateSelect = hw.$('mic-samplerate-select');\n"
    "  var bitDepthSelect = hw.$('mic-bitdepth-select');\n"
    "  if (gainSlider) {\n"
    "    gainSlider.addEventListener('input', function() {\n"
    "      window.__micGainTouchedMs = Date.now();\n"
    "      hw.setText(gainValue, this.value);\n"
    "    });\n"
    "    gainSlider.addEventListener('change', function() {\n"
    "      window.__micGainTouchedMs = Date.now();\n"
    "      applyMicAdjustment('micgain ' + this.value);\n"
    "    });\n"
    "  }\n"
    "  hw.on(sampleRateSelect, 'change', function() {\n"
    "      applyMicAdjustment('micsamplerate ' + this.value);\n"
    "    });\n"
    "  hw.on(bitDepthSelect, 'change', function() {\n"
    "      applyMicAdjustment('micbitdepth ' + this.value);\n"
    "    });\n"
    "  window._sensorReaders.microphone().catch(function(){});\n"
    "})();\n", HTTPD_RESP_USE_STRLEN);
  
  httpd_resp_send_chunk(req, "try{console.log('[SENSORS] Microphone sensor module ready');}catch(_){ }", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "</script>", HTTPD_RESP_USE_STRLEN);
#if ENABLE_DICTATION
  streamTranscriptionJs(req);
#endif
}

// Dashboard definition for microphone sensor
inline void streamMicrophoneDashboardDef(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "window.__dashSensorDefs.push({device:'Mic',key:'mic',name:'Microphone',desc:'Onboard or G2 glasses mic'});", HTTPD_RESP_USE_STRLEN);
}

// Stream microphone CSS
inline void streamMicrophoneSensorCss(httpd_req_t* req) {
  httpd_resp_send_chunk(req, R"rawliteral(
<style>
.vu-meter-container {
  display: flex;
  align-items: center;
  gap: 10px;
  margin: 10px 0;
}
.vu-meter {
  flex: 1;
  height: 20px;
  background: #333;
  border-radius: 10px;
  overflow: hidden;
}
.vu-meter-fill {
  height: 100%;
  background: #2ecc71;
  transition: width 0.1s ease, background-color 0.2s ease;
}
.vu-meter-label {
  min-width: 40px;
  text-align: right;
  font-weight: bold;
}
.recordings-list {
  max-height: 300px;
  overflow-y: auto;
}
.recording-item {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 8px;
  background: rgba(0,0,0,0.2);
  border-radius: 4px;
  margin-bottom: 6px;
  border: 1px solid rgba(255,255,255,0.1);
}
.rec-info {
  display: flex;
  flex-direction: column;
  gap: 2px;
  min-width: 0;
  flex-shrink: 1;
}
.rec-name {
  font-size: 13px;
  font-weight: 500;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.rec-size {
  font-size: 11px;
  color: #888;
}
.rec-audio {
  height: 32px;
  flex-shrink: 0;
}
.rec-delete {
  padding: 4px 8px;
  font-size: 12px;
  flex-shrink: 0;
  min-width: 32px;
}
.no-recordings {
  color: #666;
  font-style: italic;
  padding: 10px;
}
</style>
)rawliteral", HTTPD_RESP_USE_STRLEN);
}

#endif // ENABLE_MICROPHONE

#endif // SYSTEM_MICROPHONE_WEB_H
