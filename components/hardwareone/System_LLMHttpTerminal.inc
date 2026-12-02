// Private implementation included by System_LLMHttp.cpp. Configuration and
// credential publication remain with that owner; Terminal results are separate
// from normal chat. All network work runs on this worker, never the G2 worker.
//
// One worker serves a Terminal session: the first accepted start creates it
// with its run, later starts stage the next request in that run and wake it.
// Between requests it waits; it leaves when httpTerminalReleaseWorker() asks
// (view closed, speech starting), when the configuration is withdrawn or
// changed, or after SERVICE_TASK_IDLE_RETIRE_MS with no request. The run is
// wiped after every request, before the next start can stage into it.
#if ENABLE_G2_GLASSES && ENABLE_LOCAL_STT
namespace {
constexpr uint32_t kTerminalTotalMs = 15000;
struct TerminalRun {
  Config config;
  uint32_t token = 0, revision = 0;
  size_t bodyLen = 0;
  bool contentType = false;
  char body[HTTP_TERMINAL_JSON_CAP + 1]{};
  char response[HTTP_TERMINAL_JSON_CAP + 1]{};
};
// The kept worker's run: published with sTerminalTask, under Lock.
TerminalRun* sTerminalRun = nullptr;

// Back to the state ps_calloc gave it: credential, body and response zeroised.
void terminalWipe(TerminalRun* run) {
  run->~TerminalRun();
  mbedtls_platform_zeroize(run, sizeof(*run));
  new (run) TerminalRun;
}

void terminalDiscard(TerminalRun* run) {
  if (!run) return;
  run->~TerminalRun();
  mbedtls_platform_zeroize(run, sizeof(*run));
  ps_free(run);
}

esp_err_t terminalHttpEvent(esp_http_client_event_t* event) {
  if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
      !strcasecmp(event->header_key, "Content-Type")) {
    auto* run = static_cast<TerminalRun*>(event->user_data);
    const char* value = event->header_value;
    run->contentType = !strncasecmp(value, "application/json", 16) &&
        (!value[16] || value[16] == ';' || value[16] == ' ');
  }
  return ESP_OK;
}

bool terminalCancelled() {
  return sTerminalCancel.load(std::memory_order_acquire) ||
      !sConfigAdmitted.load(std::memory_order_acquire);
}

// One request, staged in run by httpTerminalStart. Returns the run's revision.
uint32_t terminalServe(TerminalRun* run) {
  // Only lowered: a quieter saved `esplog HTTP_CLIENT` level stays.
  if (esp_log_level_get("HTTP_CLIENT") > ESP_LOG_WARN) esp_log_level_set("HTTP_CLIENT", ESP_LOG_WARN);
  const char* error = esp_log_level_get("HTTP_CLIENT") >= ESP_LOG_DEBUG ?
      "HTTP debug logging exposes credentials; lower log verbosity" : nullptr;
  int status = 0;
  size_t received = 0;
  esp_http_client_handle_t client = nullptr;
  LlmHttpIo* io = nullptr;
  const uint32_t started = millis();
  if (!error && !terminalCancelled()) {
    esp_http_client_config_t cfg{};
    cfg.url = run->config.url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = kIoTimeoutMs;
    cfg.disable_auto_redirect = true;
    cfg.max_authorization_retries = -1;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 1536;
    cfg.event_handler = terminalHttpEvent;
    cfg.user_data = run;
    cfg.keep_alive_enable = false;
    io = llmHttpIoCreate(run->config.ca, !strncasecmp(run->config.url, "https://", 8),
                         sTerminalCancel, started, kTerminalTotalMs, run->revision, LlmHttpRequestKind::Terminal);
    if (io) { Lock lock(true); if (lock) sTerminalIo = io; }
    if (llmHttpIoConfigure(io, cfg)) client = esp_http_client_init(&cfg);
    if (!client) error = "Could not initialize Terminal connection";
  }
  if (!error && client) {
    char authorization[kTokenMax + 8];
    snprintf(authorization, sizeof(authorization), "Bearer %s", run->config.token);
    if (esp_http_client_set_header(client, "Authorization", authorization) != ESP_OK ||
        esp_http_client_set_header(client, "Content-Type", "application/json") != ESP_OK ||
        esp_http_client_set_header(client, "Accept", "application/json") != ESP_OK)
      error = "Could not set Terminal request headers";
    mbedtls_platform_zeroize(authorization, sizeof(authorization));
  }
  if (!error && client && !terminalCancelled()) {
    const esp_err_t opened = esp_http_client_open(client, static_cast<int>(run->bodyLen));
    if (opened != ESP_OK) {
      ESP_LOGW("LLM_TERMINAL", "connection open failed: esp=%d elapsed_ms=%lu",
               int(opened), (unsigned long)(millis()-started));
      error = "Terminal connection failed; no retry";
    }
    if (!error) {
      Lock lock(true);
      if (lock) {
        llmHttpIoConnected(io, client);
        if (terminalCancelled()) interruptTerminalLocked();
      }
    }
    size_t sent = 0;
    while (!error && sent < run->bodyLen && !terminalCancelled()) {
      if (uint32_t(millis() - started) >= kTerminalTotalMs) {
        error = "Terminal request deadline; outcome unknown"; break;
      }
      const int n = esp_http_client_write(client, run->body + sent, int(run->bodyLen - sent));
      if (n <= 0) error = "Terminal write failed; outcome unknown";
      else sent += size_t(n);
    }
    if (!error && !terminalCancelled()) {
      int64_t length;
      do {
        length = esp_http_client_fetch_headers(client);
        if (length == -ESP_ERR_HTTP_EAGAIN) vTaskDelay(pdMS_TO_TICKS(10));
      } while (length == -ESP_ERR_HTTP_EAGAIN && !terminalCancelled() &&
               uint32_t(millis() - started) < kTerminalTotalMs);
      status = esp_http_client_get_status_code(client);
      if (length < 0) error = "Terminal headers failed; outcome unknown";
      else if (status == 503) error = "relay busy with an earlier request (outcome unknown)";
      else if (length > int64_t(HTTP_TERMINAL_JSON_CAP)) error = "Terminal response too large";
      else if (!run->contentType) error = "Terminal host did not return JSON";
      else if (status < 200 || status >= 300) error = "Terminal host refused request";
    }
    while (!error && !terminalCancelled()) {
      if (uint32_t(millis() - started) >= kTerminalTotalMs) {
        error = "Terminal response deadline; outcome unknown"; break;
      }
      char chunk[128];
      const int n = esp_http_client_read(client, chunk, sizeof(chunk));
      if (n == -ESP_ERR_HTTP_EAGAIN) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
      if (n < 0) { error = "Terminal disconnected; outcome unknown"; break; }
      if (!n) {
        if (!esp_http_client_is_complete_data_received(client))
          error = "Terminal response incomplete; outcome unknown";
        break;
      }
      if (size_t(n) > HTTP_TERMINAL_JSON_CAP - received) {
        error = "Terminal response too large"; break;
      }
      memcpy(run->response + received, chunk, size_t(n));
      received += size_t(n);
    }
  }
  {
    Lock lock(true);
    if (lock) sTerminalIo = nullptr;
  }
  const bool phonePath=llmHttpIoUsedPhone(io);
  llmHttpIoFinish(io, !error && !terminalCancelled());
  if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
  llmHttpIoDestroy(io);
  llmHttpRequestRelease(LlmHttpRequestKind::Terminal);
  uint32_t revision = 0;
  {
    Lock lock(true);
    const bool current = lock && sTerminalToken == run->token;
    if (current) {
      if (terminalCancelled() || sRevision != run->revision)
        error = "Terminal stopped locally; host outcome may be unknown";
      sTerminalResult = {};
      sTerminalResult.done = true;
      sTerminalResult.phonePath = phonePath;
      sTerminalResult.completedMs = millis();
      sTerminalResult.httpStatus = status;
      sTerminalResult.configRevision = run->revision;
      memset(sTerminalResponse, 0, sizeof(sTerminalResponse));
      if (error) strlcpy(sTerminalResult.error, error, sizeof(sTerminalResult.error));
      else {
        memcpy(sTerminalResponse, run->response, received);
        sTerminalResult.length = received;
      }
    }
    revision = run->revision;
    terminalWipe(run);
    if (current) sTerminalWorker = false;
  }
  return revision;
}

// Waits for the next staged request (true) or leaves the session (false, with
// the task and run unpublished in the same hold of the lock). The wake is only
// a hint: what is staged, released or changed is read under the lock, first
// right after a request and then after each wake.
bool terminalPark(TerminalRun* run, uint32_t revision) {
  uint32_t parkedMs = millis();
  bool idle = false;
  for (;;) {
    {
      Lock lock(true);
      if (!lock) { parkedMs = millis(); idle = false; }
      else if (sTerminalWorker && run->token) return true;
      else if (idle || sTerminalRetire || !sConfigAdmitted.load(std::memory_order_acquire) ||
               !sConfig.enabled || !sConfig.valid || sRevision != revision) {
        sTerminalTask = nullptr;
        sTerminalRun = nullptr;
        sTerminalRetire = false;
        sTerminalKept.store(false, std::memory_order_release);
        return false;
      }
    }
    const uint32_t waitedMs = uint32_t(millis() - parkedMs);
    idle = waitedMs >= SERVICE_TASK_IDLE_RETIRE_MS ||
        !ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SERVICE_TASK_IDLE_RETIRE_MS - waitedMs));
  }
}

void terminalWorker(void* context) {
  auto* run = static_cast<TerminalRun*>(context);
  while (terminalPark(run, terminalServe(run))) {}
  terminalDiscard(run);
  vTaskDelete(nullptr);
}
} // namespace

uint32_t httpTerminalConfigRevision() {
  Lock lock;
  return lock && sConfigAdmitted.load(std::memory_order_acquire) &&
      sConfig.enabled && sConfig.valid ? sRevision : 0;
}

bool httpTerminalPathAvailable() {
  // Absence of either path is definitive even while the config lock is busy.
  if(!llmHttpPathAvailable(true))return false;
  Lock lock;
  return !lock || (sConfig.enabled && sConfig.valid &&
      llmHttpPathAvailable(!strncasecmp(sConfig.url,"https://",8)));
}
HttpTerminalStartResult httpTerminalStart(const char* json, size_t length, HttpTerminalToken* token) {
  if (token) *token = 0;
  if (!token || !json || !length || length > HTTP_TERMINAL_JSON_CAP ||
      memchr(json, 0, length)) return HttpTerminalStartResult::Unavailable;
  if (!httpTerminalPathAvailable()) return HttpTerminalStartResult::Unavailable;
  // A kept worker brings its run. Without one, the run is made here, outside
  // the lock, as for every request before; the loop repeats only when the kept
  // worker left between that check and the lock.
  TerminalRun* fresh = nullptr;
  for (;;) {
    if (!fresh && !sTerminalKept.load(std::memory_order_acquire)) {
      auto* memory = ps_calloc(1, sizeof(TerminalRun), AllocPref::PreferPsram, "llm.terminal.run");
      if (!memory) return HttpTerminalStartResult::Busy;
      fresh = new (memory) TerminalRun;
    }
    Lock lock;
    if(!lock){terminalDiscard(fresh);return HttpTerminalStartResult::Busy;}
    if(!sTerminalTask && !fresh) continue;
    if(!sConfigAdmitted.load(std::memory_order_acquire) || !sConfig.enabled || !sConfig.valid ||
        !llmHttpPathAvailable(!strncasecmp(sConfig.url,"https://",8))) {
      terminalDiscard(fresh);return HttpTerminalStartResult::Unavailable;
    }
    if(sTerminalWorker){terminalDiscard(fresh);return HttpTerminalStartResult::Busy;}
    // Idle from here: the kept run is not in use and was wiped after its last request.
    TerminalRun* const run = sTerminalTask ? sTerminalRun : fresh;
    if (run != fresh) { terminalDiscard(fresh); fresh = nullptr; }
    run->config = sConfig;
    const char suffix[] = "/chat/completions";
    const size_t urlLen = strlen(run->config.url), suffixLen = sizeof(suffix) - 1;
    if (urlLen < suffixLen || strcmp(run->config.url + urlLen - suffixLen, suffix)) {
      if (fresh) terminalDiscard(run); else terminalWipe(run);
      return HttpTerminalStartResult::Unavailable;
    }
    strlcpy(run->config.url + urlLen - suffixLen, "/terminal",
            sizeof(run->config.url) - (urlLen - suffixLen));
    const auto admission=llmHttpRequestAdmit(LlmHttpRequestKind::Terminal,!strncasecmp(sConfig.url,"https://",8));
    if(admission!=LlmHttpAdmission::Accepted) {
      if (fresh) terminalDiscard(run); else terminalWipe(run);
      return admission==LlmHttpAdmission::Busy?HttpTerminalStartResult::Busy:HttpTerminalStartResult::Unavailable;
    }
    run->revision = sRevision;
    if (++sTerminalNextToken == 0) ++sTerminalNextToken;
    run->token = sTerminalToken = sTerminalNextToken;
    run->bodyLen = length;
    memcpy(run->body, json, length);
    sTerminalResult = {};
    sTerminalResult.configRevision = sRevision;
    memset(sTerminalResponse, 0, sizeof(sTerminalResponse));
    sTerminalCancel.store(false, std::memory_order_release);
    sTerminalWorker = true;
    sTerminalRetire = false;
    if (sTerminalTask) {
      xTaskNotifyGive(sTerminalTask);
      *token = run->token;
      return HttpTerminalStartResult::Accepted;
    }
    TaskHandle_t task = nullptr;
    if (xTaskCreate(terminalWorker, "g2_terminal_http", 8192, run, 1, &task) != pdPASS) {
      llmHttpRequestRelease(LlmHttpRequestKind::Terminal);
      sTerminalWorker = false;
      sTerminalResult.done = true;
      strlcpy(sTerminalResult.error, "Could not start Terminal worker", sizeof(sTerminalResult.error));
      terminalDiscard(run); return HttpTerminalStartResult::Busy;
    }
    sTerminalTask = task;
    sTerminalRun = run;
    sTerminalKept.store(true, std::memory_order_release);
    *token = run->token;
    return HttpTerminalStartResult::Accepted;
  }
}

bool httpTerminalRead(HttpTerminalToken token, char* out, size_t cap, HttpTerminalResult* result) {
  if (out && cap) out[0] = 0;
  if (result) *result = {};
  if (!token || !out || !cap || !result) return false;
  Lock lock;
  if (!lock || sTerminalToken != token) return false;
  *result = sTerminalResult;
  if (!result->done) return true;
  if (!sConfigAdmitted.load(std::memory_order_acquire) || result->configRevision != sRevision) {
    result->length = 0;
    strlcpy(result->error, "Terminal configuration changed", sizeof(result->error));
    return true;
  }
  if (cap <= result->length) return false;
  memcpy(out, sTerminalResponse, result->length + 1);
  return true;
}

void httpTerminalCancel(HttpTerminalToken token) {
  Lock lock;
  if (!lock || !token || token != sTerminalToken) return;
  interruptTerminalLocked();
  memset(sTerminalResponse, 0, sizeof(sTerminalResponse));
  sTerminalResult.length = 0;
  strlcpy(sTerminalResult.error, "Stopped locally; host actions may continue", sizeof(sTerminalResult.error));
}

void httpTerminalReleaseWorker() {
  Lock lock;
  if (!lock) return;  // the idle time still ends it
  sTerminalRetire = true;
  if (sTerminalTask) xTaskNotifyGive(sTerminalTask);
}

bool httpTerminalReleaseWorkerAndWait(uint32_t waitMs) {
  bool parked = false;
  {
    Lock lock;
    if (!lock) return !sTerminalKept.load(std::memory_order_acquire);
    sTerminalRetire = true;
    if (sTerminalTask) xTaskNotifyGive(sTerminalTask);
    parked = sTerminalTask && !sTerminalWorker;
  }
  if (!parked) return !sTerminalKept.load(std::memory_order_acquire);
  // The worker unpublishes itself under the lock, wipes its run and deletes
  // itself; the idle task then frees its stack, so give it two more ticks.
  const uint32_t started = millis();
  while (sTerminalKept.load(std::memory_order_acquire) && uint32_t(millis() - started) < waitMs)
    vTaskDelay(1);
  if (sTerminalKept.load(std::memory_order_acquire)) return false;
  vTaskDelay(2);
  return true;
}
#endif
