/**
 * Edge Impulse ML Web Module - Sensors page integration
 * 
 * TensorFlow Lite Micro inference with runtime model loading from LittleFS
 */

#ifndef SYSTEM_EDGEIMPULSE_WEB_H
#define SYSTEM_EDGEIMPULSE_WEB_H

#include <Arduino.h>
#include "WebServer_Utils.h"
#include "System_BuildConfig.h"

#if ENABLE_EDGE_IMPULSE

// Stream button bindings for Edge Impulse
inline void streamEdgeImpulseSensorBindButtons(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "bind('btn-ei-unload','eimodelunload');bind('btn-ei-detect','eidetect');bind('btn-ei-continuous-start','eicontinuous 1');bind('btn-ei-continuous-stop','eicontinuous 0');", HTTPD_RESP_USE_STRLEN);
}

// Stream Edge Impulse-specific JavaScript
inline void streamEdgeImpulseSensorJs(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "<script>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "try{console.log('[SENSORS] Loading Edge Impulse ML module JS...');}catch(_){ }", HTTPD_RESP_USE_STRLEN);

  // Confidence slider
  httpd_resp_send_chunk(req,
    "(function(){\n"
    "var slider = hw.$('ei-confidence');\n"
    "var valSpan = hw.$('ei-confidence-val');\n"
    "if(slider && valSpan) {\n"
    "  slider.oninput = function() { valSpan.textContent = parseFloat(this.value).toFixed(2); };\n"
    "  slider.onchange = function() {\n"
    "    hw.postFormText('/api/cli', {cmd:'eiconfidence '+this.value});\n"
    "  };\n"
    "}\n"
    "})();\n", HTTPD_RESP_USE_STRLEN);

  // Interval slider
  httpd_resp_send_chunk(req,
    "(function(){\n"
    "var slider = hw.$('ei-interval');\n"
    "var valSpan = hw.$('ei-interval-val');\n"
    "if(slider && valSpan) {\n"
    "  slider.oninput = function() { valSpan.textContent = this.value; };\n"
    "  slider.onchange = function() {\n"
    "    hw.postFormText('/api/cli', {cmd:'set edgeimpulse intervalMs '+this.value});\n"
    "  };\n"
    "}\n"
    "})();\n", HTTPD_RESP_USE_STRLEN);

  // Model list loading
  httpd_resp_send_chunk(req,
    "window._eiLoadModels = function() {\n"
    "  var select = hw.$('ei-model-select');\n"
    "  if(!select) return;\n"
    "  hw.postFormText('/api/cli', {cmd:'eimodellist'})\n"
    "    .then(function(txt) {\n"
    "      select.innerHTML = '<option value=\"\">-- Select Model --</option>';\n"
    "      var lines = txt.split('\\n');\n"
    "      lines.forEach(function(line) {\n"
    "        var match = line.match(/^\\s+(.+?\\.tflite) \\(\\d+ bytes\\)/);\n"
    "        if(match) {\n"
    "          var opt = document.createElement('option');\n"
    "          opt.value = match[1];\n"
    "          opt.textContent = match[1] + (line.indexOf('[LOADED]') !== -1 ? ' (loaded)' : '');\n"
    "          select.appendChild(opt);\n"
    "        }\n"
    "      });\n"
    "    });\n"
    "};\n"
    "hw.$('btn-ei-refresh-models').onclick = window._eiLoadModels;\n"
    "window._eiLoadModels();\n", HTTPD_RESP_USE_STRLEN);

  // Model load button
  httpd_resp_send_chunk(req,
    "hw.$('btn-ei-load-model').onclick = function() {\n"
    "  var select = hw.$('ei-model-select');\n"
    "  if(!select || !select.value) { alert('Select a model first'); return; }\n"
    "  hw.postFormText('/api/cli', {cmd:'eimodelload \"'+select.value+'\"'})\n"
    "    .then(function(txt) {\n"
    "      console.log('[EI] Load result:', txt);\n"
    "      window._eiLoadModels();\n"
    "      window._eiUpdateStatus();\n"
    "    })\n"
    "    .catch(function(e) {\n"  // a refused load is a 400; e.message is the reply without its Error: lead
    "      alert(e && e.message ? e.message : 'Model not loaded');\n"
    "      window._eiUpdateStatus();\n"
    "    });\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Model upload handler
  httpd_resp_send_chunk(req,
    "hw.$('btn-ei-upload-model').onclick = function() {\n"
    "  var fileInput = hw.$('ei-model-file');\n"
    "  var statusEl = hw.$('ei-upload-status');\n"
    "  if(!fileInput || !fileInput.files || fileInput.files.length === 0) {\n"
    "    hw.setText(statusEl, 'Please select a .tflite file first');\n"
    "    return;\n"
    "  }\n"
    "  var file = fileInput.files[0];\n"
    "  if(!file.name.endsWith('.tflite')) {\n"
    "    hw.setText(statusEl, 'File must be a .tflite model');\n"
    "    return;\n"
    "  }\n"
    "  var btn = hw.$('btn-ei-upload-model');\n"
    "  btn.disabled = true;\n"
    "  hw.setText(statusEl, 'Uploading ' + file.name + '...');\n"
    "  (function() {\n"
    "    fetch('/api/files/upload?path=' + encodeURIComponent('/EI Models/'+file.name), {method:'POST', credentials:'include', cache:'no-store', headers:{'Content-Type':'application/octet-stream'}, body:file})\n"
    "      .then(hw._auth401)\n"
    "      .then(function(r){ return r.json(); })\n"
    "      .then(function(data) {\n"
    "        btn.disabled = false;\n"
    "        if(data.success) {\n"
    "          hw.setHTML(statusEl, '<span style=\"color:#28a745\">Uploaded! Now select and load it.</span>');\n"
    "          window._eiLoadModels();\n"
    "        } else {\n"
    "          hw.setHTML(statusEl, '<span style=\"color:#dc3545\">Error: ' + (data.error||'Unknown') + '</span>');\n"
    "        }\n"
    "      })\n"
    "      .catch(function(err) {\n"
    "        btn.disabled = false;\n"
    "        hw.setHTML(statusEl, '<span style=\"color:#dc3545\">Upload failed: ' + err + '</span>');\n"
    "      });\n"
    "  })();\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Organize models button
  httpd_resp_send_chunk(req,
    "hw.$('btn-ei-organize-models').onclick = function() {\n"
    "  var statusEl = hw.$('ei-organize-status');\n"
    "  var btn = hw.$('btn-ei-organize-models');\n"
    "  btn.disabled = true;\n"
    "  hw.setText(statusEl, 'Organizing...');\n"
    "  hw.postJSON('/api/ei/organize', {})\n"
    "    .then(function(data) {\n"
    "      btn.disabled = false;\n"
    "      if(data.success) {\n"
    "        hw.setHTML(statusEl, '<span style=\"color:#28a745\">Moved '+data.moved+' files</span>');\n"
    "        window._eiLoadModels();\n"
    "      } else {\n"
    "        hw.setHTML(statusEl, '<span style=\"color:#dc3545\">Error: '+(data.error||'Unknown')+'</span>');\n"
    "      }\n"
    "    })\n"
    "    .catch(function(err) {\n"
    "      btn.disabled = false;\n"
    "      hw.setHTML(statusEl, '<span style=\"color:#dc3545\">Failed: '+err+'</span>');\n"
    "    });\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Status update function
  httpd_resp_send_chunk(req,
    "window._eiUpdateStatus = function() {\n"
    "  hw.postFormText('/api/cli', {cmd:'eistatus'})\n"
    "    .then(function(txt) {\n"
    "      var loadedMatch = txt.match(/Model loaded:\\s*(yes|no)/i);\n"
    "      var isLoaded = loadedMatch && loadedMatch[1].toLowerCase() === 'yes';\n"
    "      var btnUnload = hw.$('btn-ei-unload');\n"
    "      if(btnUnload) btnUnload.style.display = isLoaded ? 'inline-block' : 'none';\n"
    "      var contMatch = txt.match(/Continuous:\\s*(running|stopped)/i);\n"
    "      var isRunning = contMatch && contMatch[1].toLowerCase() === 'running';\n"
    "      var btnStart = hw.$('btn-ei-continuous-start');\n"
    "      var btnStop = hw.$('btn-ei-continuous-stop');\n"
    "      if(btnStart) btnStart.style.display = isRunning ? 'none' : 'inline-block';\n"
    "      if(btnStop) btnStop.style.display = isRunning ? 'inline-block' : 'none';\n"
    "    });\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Bounding box overlay setup
  httpd_resp_send_chunk(req,
    "window._eiOverlayCanvas = null;\n"
    "window._eiModelInputWidth = 160;\n"
    "window._eiModelInputHeight = 160;\n"
    "window._eiLastDetections = [];\n"
    "window._eiBoxPersistFrames = 5;\n"
    "window._eiBoxFrameCount = 0;\n"
    "window._eiSetupOverlay = function() {\n"
    "  if(window._eiOverlayCanvas) return;\n"
    "  var camImg = hw.$('camera-image');\n"
    "  if(!camImg) return;\n"
    "  var wrapper = camImg.parentElement;\n"
    "  if(!wrapper) return;\n"
    "  wrapper.style.position = 'relative';\n"
    "  var canvas = document.createElement('canvas');\n"
    "  canvas.id = 'ei-overlay-canvas';\n"
    "  canvas.style.cssText = 'position:absolute;top:0;left:0;width:100%;height:100%;pointer-events:none;z-index:10';\n"
    "  wrapper.appendChild(canvas);\n"
    "  window._eiOverlayCanvas = canvas;\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Draw bounding boxes on overlay - expand FOMO grid cells to be more visible
  httpd_resp_send_chunk(req,
    "window._eiDrawBoxes = function(detections) {\n"
    "  window._eiSetupOverlay();\n"
    "  var canvas = window._eiOverlayCanvas;\n"
    "  if(!canvas) return;\n"
    "  var camImg = hw.$('camera-image');\n"
    "  if(!camImg) return;\n"
    "  var rect = camImg.getBoundingClientRect();\n"
    "  canvas.width = rect.width;\n"
    "  canvas.height = rect.height;\n"
    "  canvas.style.left = camImg.offsetLeft + 'px';\n"
    "  canvas.style.top = camImg.offsetTop + 'px';\n"
    "  canvas.style.width = rect.width + 'px';\n"
    "  canvas.style.height = rect.height + 'px';\n"
    "  var ctx = canvas.getContext('2d');\n"
    "  ctx.clearRect(0, 0, canvas.width, canvas.height);\n"
    "  if(!detections || detections.length === 0) return;\n"
    "  var scaleX = canvas.width / window._eiModelInputWidth;\n"
    "  var scaleY = canvas.height / window._eiModelInputHeight;\n"
    "  var expandFactor = 4;\n"
    "  detections.forEach(function(d, i) {\n"
    "    var cx = (d.x + d.width/2) * scaleX;\n"
    "    var cy = (d.y + d.height/2) * scaleY;\n"
    "    var w = d.width * scaleX * expandFactor;\n"
    "    var h = d.height * scaleY * expandFactor;\n"
    "    var x = cx - w/2;\n"
    "    var y = cy - h/2;\n"
    "    var colors = ['#00ff00','#ff6600','#00ffff','#ff00ff','#ffff00'];\n"
    "    var color = colors[i % colors.length];\n"
    "    ctx.strokeStyle = color;\n"
    "    ctx.lineWidth = 3;\n"
    "    ctx.strokeRect(x, y, w, h);\n"
    "    ctx.fillStyle = color;\n"
    "    ctx.font = 'bold 14px sans-serif';\n"
    "    var label = d.label + ' ' + (d.confidence * 100).toFixed(0) + '%';\n"
    "    var labelWidth = ctx.measureText(label).width + 8;\n"
    "    ctx.fillRect(x, y - 20, labelWidth, 20);\n"
    "    ctx.fillStyle = '#000';\n"
    "    ctx.fillText(label, x + 4, y - 5);\n"
    "  });\n"
    "  window._eiLastDetections = detections;\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Detection display
  httpd_resp_send_chunk(req,
    "window._eiShowDetections = function(data) {\n"
    "  var el = hw.$('ei-detections');\n"
    "  if(!el) return;\n"
    "  if(data && !data.success && data.error === 'Edge Impulse busy') {\n"
    "    return;\n"  // another inference holds the model: keep the last boxes and list
    "  }\n"
    "  if(!data || !data.success) {\n"
    "    el.innerHTML = '<span style=\"color:#dc3545\">Error: ' + hw.esc(data && data.error ? data.error : 'Unknown') + '</span>';\n"
    "    window._eiDrawBoxes([]);\n"
    "    return;\n"
    "  }\n"
    "  var inW = data.modelInputWidth || data.modelInputSize;\n"
    "  var inH = data.modelInputHeight || data.modelInputSize;\n"
    "  if(inW > 0 && inH > 0) {\n"
    "    window._eiModelInputWidth = inW;\n"
    "    window._eiModelInputHeight = inH;\n"
    "  }\n"
    "  if(!data.detections || data.detections.length === 0) {\n"
    "    el.innerHTML = 'No detections (inference: ' + data.inferenceTimeMs + 'ms)';\n"
    "    window._eiDrawBoxes([]);\n"
    "    return;\n"
    "  }\n"
    "  window._eiDrawBoxes(data.detections);\n"
    "  var html = '<div style=\"margin-bottom:4px\">Detected ' + data.detections.length + ' objects (' + data.inferenceTimeMs + 'ms):</div>';\n"
    "  data.detections.forEach(function(d) {\n"
    "    html += '<div style=\"padding:4px 8px;background:rgba(40,167,69,0.2);border-radius:4px;margin:2px 0\">';\n"
    "    html += '<strong>' + hw.esc(d.label) + '</strong> ' + (d.confidence * 100).toFixed(1) + '% ';\n"
    "    html += '<span style=\"opacity:0.7\">at (' + d.x + ',' + d.y + ')</span>';\n"
    "    html += '</div>';\n"
    "  });\n"
    "  el.innerHTML = html;\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Polling for detections
  httpd_resp_send_chunk(req,
    "window._eiPollingInterval = null;\n"
    "window._eiStartPolling = function() {\n"
    "  if(window._eiPollingInterval) return;\n"
    "  window._eiPollingInterval = setInterval(function() {\n"
    "    hw.fetchJSON('/api/edgeimpulse/detect')\n"
    "      .then(function(data) {\n"
    "        window._eiShowDetections(data);\n"
    "      })\n"
    "      .catch(function(e){ console.error('[EI] Poll error:', e); });\n"
    "  }, 1000);\n"
    "};\n"
    "window._eiStopPolling = function() {\n"
    "  if(window._eiPollingInterval) {\n"
    "    clearInterval(window._eiPollingInterval);\n"
    "    window._eiPollingInterval = null;\n"
    "  }\n"
    "};\n", HTTPD_RESP_USE_STRLEN);

  // Single detect button override - use capturing to intercept before generic handler
  httpd_resp_send_chunk(req,
    "document.addEventListener('DOMContentLoaded', function() {\n"
    "  var btn = hw.$('btn-ei-detect');\n"
    "  if(btn) {\n"
    "    btn.addEventListener('click', function(e) {\n"
    "      e.stopImmediatePropagation();\n"
    "      e.preventDefault();\n"
    "      console.log('[EI] Detect button clicked - fetching results');\n"
    "      hw.fetchJSON('/api/edgeimpulse/detect')\n"
    "        .then(function(data) {\n"
    "          console.log('[EI] Detection result:', data);\n"
    "          window._eiShowDetections(data);\n"
    "        })\n"
    "        .catch(function(e){ console.error('[EI] Detect error:', e); });\n"
    "    }, true);\n"
    "  }\n"
    "});\n", HTTPD_RESP_USE_STRLEN);

  // Start/stop polling when continuous buttons clicked
  httpd_resp_send_chunk(req,
    "(function(){\n"
    "var btnStart = hw.$('btn-ei-continuous-start');\n"
    "var btnStop = hw.$('btn-ei-continuous-stop');\n"
    "if(btnStart) {\n"
    "  var origClick = btnStart.onclick;\n"
    "  btnStart.onclick = function(e) {\n"
    "    if(origClick) origClick.call(this, e);\n"
    "    setTimeout(function(){ window._eiStartPolling(); }, 500);\n"
    "  };\n"
    "}\n"
    "if(btnStop) {\n"
    "  var origClick2 = btnStop.onclick;\n"
    "  btnStop.onclick = function(e) {\n"
    "    if(origClick2) origClick2.call(this, e);\n"
    "    window._eiStopPolling();\n"
    "  };\n"
    "}\n"
    "})();\n", HTTPD_RESP_USE_STRLEN);

  // Initialize on page load
  httpd_resp_send_chunk(req,
    "document.addEventListener('DOMContentLoaded', function() {\n"
    "  window._eiUpdateStatus();\n"
    "});\n", HTTPD_RESP_USE_STRLEN);

  httpd_resp_send_chunk(req, "try{console.log('[SENSORS] Edge Impulse ML module JS loaded');}catch(_){ }", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "</script>", HTTPD_RESP_USE_STRLEN);
}

#endif // ENABLE_EDGE_IMPULSE
#endif // SYSTEM_EDGEIMPULSE_WEB_H
