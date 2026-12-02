/**
 * HAL_Audio.cpp — single owner of microphone PCM capture.
 * See HAL_Audio.h for the abstraction overview.
 *
 * Gated on ENABLE_MICROPHONE (PDM silicon OR a G2 that can supply audio), so the
 * source-agnostic layer survives on PDM-less boards (FeatherS3) where the G2
 * glasses mic is the only source. The PDM I2S backend is inner-gated on
 * ENABLE_MICROPHONE_SENSOR; the G2 branches call the G2_Glasses ring/stream API
 * (which resolves to no-op stubs when ENABLE_G2_GLASSES is off).
 */

#include "HAL_Audio.h"

#if ENABLE_MICROPHONE

#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "System_Debug.h"
#include "G2_Glasses.h"       // g2LeftConnected / g2MicStreamEnable / g2MicSetAfeFeedActive / g2MicReadPcmSamples (stubs if G2 off)

#if ENABLE_MICROPHONE_SENSOR
#include "System_Mutex.h"
#if MIC_BACKEND_ES7210
#include "HAL_Audio_Waveshare.h"
#else
#include <driver/i2s_pdm.h>
#include <driver/gpio.h>
#include "esp_attr.h"
#include "System_AllocPref.h"
// The board owns its wiring. Enabling a mic on an unconfigured board must not
// silently drive the XIAO pins (which can have different roles on other chips).
#if !defined(MIC_CLK_PIN) || !defined(MIC_DATA_PIN)
#error "ENABLE_MICROPHONE_SENSOR requires board MIC_CLK_PIN and MIC_DATA_PIN"
#endif
#ifndef MIC_POWER_PIN
#define MIC_POWER_PIN -1
#endif
#endif // PDM backend
#endif // ENABLE_MICROPHONE_SENSOR

// ── State ────────────────────────────────────────────────────────────────────
// sAudioSource + owner/phase are guarded by sAudioStateMutex, a mutex distinct
// from the I2S hardware lock so G2-only builds (no I2S) and the source selector
// are coherent and never serialize on an I2S-scoped lock. audioReadPcm reads
// sAudioSource locklessly: it only changes when no owner holds capture, so it is
// stable for the life of a capture session. STOPPING remains owned/busy until
// backend teardown finishes, so a replacement start cannot race old cleanup.
enum class AudioCapturePhase : uint8_t { IDLE, STARTING, ACTIVE, STOPPING };

static volatile AudioSource       sAudioSource  = AUDIO_SRC_NONE; // no compile-time default
static volatile AudioCapturePhase sCapturePhase = AudioCapturePhase::IDLE;
static const char*                sCaptureOwner = nullptr;        // null only in IDLE
static uint32_t                   sCaptureRate  = AUDIO_HAL_SAMPLE_RATE;
static uint32_t                   sCaptureGeneration = 0;
static uint32_t                   sCaptureOverrunBaseline = 0;
static uint32_t                   sNativeG2Generation = 0;
static AudioSource                sNativePreviousSource = AUDIO_SRC_NONE;
static StaticSemaphore_t          sAudioStateMutexStorage;
static SemaphoreHandle_t          sAudioStateMutex = nullptr;
static portMUX_TYPE               sAudioStateInitMux = portMUX_INITIALIZER_UNLOCKED;

static bool ensureAudioStateMutex() {
  // First use can come from the BLE host task or a command task. Serialize the
  // one-time construction and use static storage so allocation failure cannot
  // turn into xSemaphoreTake(nullptr) or let two callers protect different
  // copies of the state.
  portENTER_CRITICAL(&sAudioStateInitMux);
  if (!sAudioStateMutex) {
    sAudioStateMutex = xSemaphoreCreateMutexStatic(&sAudioStateMutexStorage);
  }
  const bool ready = sAudioStateMutex != nullptr;
  portEXIT_CRITICAL(&sAudioStateInitMux);
  if (!ready) WARN_SYSTEMF("[HAL_AUDIO] state mutex initialization failed");
  return ready;
}

// PDM slot tuning (audioSetPdmTuning); defaults = the IDF slot defaults; kept outside the
// backend #if so the setters exist on every board (no effect without the PDM backend).
static uint8_t  sPdmAmplify = 1;
static uint16_t sPdmHpfHz   = 36;   // 36 stands for IDF's 35.5 Hz default

// ── PDM backend; ES7210 supplies the same onboard source on its boards. ─────
#if ENABLE_MICROPHONE_SENSOR && !MIC_BACKEND_ES7210
static i2s_chan_handle_t sPdmRx = nullptr;
// ISR context never takes a mutex or allocates. Teardown disables/deletes the
// old channel before another owner can reset this internal-memory counter.
static DRAM_ATTR uint32_t sPdmOverruns = 0;
static bool IRAM_ATTR pdmOverrun(i2s_chan_handle_t, i2s_event_data_t*, void* context) {
  __atomic_fetch_add(static_cast<uint32_t*>(context), 1u, __ATOMIC_RELAXED);
  return false;
}

// Caller must hold I2sMicLockGuard.
static bool pdmStartLocked(uint32_t rate) {
#if MIC_POWER_PIN >= 0
  // Some boards put the mic on a shared peripheral rail (P4X-EYE: camera/LCD
  // and microphone). Set its output latch first, then enable output, so opening
  // the mic cannot briefly pull down a rail already used by another backend.
  // Never deassert/reset this pin during stop or error cleanup.
  esp_err_t powerErr = gpio_set_level((gpio_num_t)MIC_POWER_PIN, 1);
  if (powerErr == ESP_OK) {
    powerErr = gpio_set_direction((gpio_num_t)MIC_POWER_PIN, GPIO_MODE_OUTPUT);
  }
  if (powerErr != ESP_OK) {
    WARN_SYSTEMF("[HAL_AUDIO] microphone power enable failed: 0x%x (%s)",
                 powerErr, esp_err_to_name(powerErr));
    return false;
  }
#endif
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num  = 4;
  chan_cfg.dma_frame_num = 1024;

  esp_err_t err = i2s_new_channel(&chan_cfg, nullptr, &sPdmRx);
  if (err != ESP_OK) {
    WARN_SYSTEMF("[HAL_AUDIO] i2s_new_channel failed: 0x%x (%s)", err, esp_err_to_name(err));
    sPdmRx = nullptr;
    return false;
  }

  i2s_pdm_rx_slot_config_t slot_cfg =
#ifdef I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG
      I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
#else
      I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
#endif
#if !defined(I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG) && defined(I2S_PDM_DATA_FMT_PCM)
  slot_cfg.data_fmt = I2S_PDM_DATA_FMT_PCM;
#endif
#if defined(SOC_I2S_SUPPORTS_PDM_RX_HP_FILTER) && SOC_I2S_SUPPORTS_PDM_RX_HP_FILTER
  // Bench tuning (audioSetPdmTuning): hardware multiplier and high-pass.
  slot_cfg.amplify_num = sPdmAmplify;
  slot_cfg.hp_en = sPdmHpfHz > 0;
  if (sPdmHpfHz > 0) slot_cfg.hp_cut_off_freq_hz = (sPdmHpfHz == 36) ? 35.5f : (float)sPdmHpfHz;
#endif

  i2s_pdm_rx_config_t pdm_cfg = {
    .clk_cfg  = I2S_PDM_RX_CLK_DEFAULT_CONFIG(rate),
    .slot_cfg = slot_cfg,
    .gpio_cfg = {
      .clk = (gpio_num_t)MIC_CLK_PIN,
      .din = (gpio_num_t)MIC_DATA_PIN,
      .invert_flags = { .clk_inv = false },
    },
  };

#if defined(MIC_PDM_LOW_POWER_MAX_HZ) && defined(MIC_PDM_STANDARD_MIN_HZ)
  // DSR8 clocks the mic at 64x PCM rate. Some microphones have a forbidden
  // clock gap between their low-power and standard modes (16 kHz gives
  // 1.024 MHz there). DSR16 doubles the PDM clock while preserving the PCM
  // sample rate; board limits keep this adjustment specific to its hardware.
  const uint64_t pdmClock = (uint64_t)rate * 64u;
  if (pdmClock > MIC_PDM_LOW_POWER_MAX_HZ && pdmClock < MIC_PDM_STANDARD_MIN_HZ) {
    pdm_cfg.clk_cfg.dn_sample_mode = I2S_PDM_DSR_16S;
  }
#endif

  err = i2s_channel_init_pdm_rx_mode(sPdmRx, &pdm_cfg);
  if (err != ESP_OK) {
    WARN_SYSTEMF("[HAL_AUDIO] i2s_channel_init_pdm_rx_mode failed at %u Hz: 0x%x (%s)",
                 (unsigned)rate, err, esp_err_to_name(err));
    i2s_del_channel(sPdmRx);
    sPdmRx = nullptr;
    return false;
  }

  i2s_event_callbacks_t callbacks = {};
  callbacks.on_recv_q_ovf = pdmOverrun;
  __atomic_store_n(&sPdmOverruns, 0u, __ATOMIC_RELAXED);
  err = i2s_channel_register_event_callback(sPdmRx, &callbacks, &sPdmOverruns);
  if (err != ESP_OK) {
    WARN_SYSTEMF("[HAL_AUDIO] PDM overrun monitor failed: 0x%x", err);
    i2s_del_channel(sPdmRx);
    sPdmRx = nullptr;
    return false;
  }

  err = i2s_channel_enable(sPdmRx);
  if (err != ESP_OK) {
    WARN_SYSTEMF("[HAL_AUDIO] i2s_channel_enable failed: 0x%x (%s)", err, esp_err_to_name(err));
    i2s_del_channel(sPdmRx);
    sPdmRx = nullptr;
    return false;
  }

  // Whole-block reads leave no partial DMA tail for a continuous drainer.
  // Use a bounded temporary buffer so HAL callers need no additional stack.
  // Three blocks preserve the old warmup minimum (2560 samples). This does not
  // make the driver's overflow counter a proof of gap-free transport.
  constexpr size_t warmupBytes = 1024 * sizeof(int16_t);
  auto* flushBuf = static_cast<int16_t*>(
      ps_alloc(warmupBytes, AllocPref::RequireInternal, "audio.pdm.warmup"));
  unsigned blocks = 0;
  if (flushBuf) {
    for (int attempt = 0; attempt < 10 && blocks < 3; ++attempt) {
      size_t bytes = 0;
      // IDF channel API takes milliseconds; retry a zero-byte timeout only.
      err = i2s_channel_read(sPdmRx, flushBuf, warmupBytes, &bytes, 100);
      if (err != ESP_OK && err != ESP_ERR_TIMEOUT) break;
      if (bytes == warmupBytes) ++blocks;
      else if (bytes || err != ESP_ERR_TIMEOUT) break;
    }
    volatile int16_t* wipe = flushBuf;
    for (size_t i = 0; i < 1024; ++i) wipe[i] = 0;
    ps_free(flushBuf);
  }
  if (blocks != 3) {
    WARN_SYSTEMF("[HAL_AUDIO] PDM warmup incomplete");
    i2s_channel_disable(sPdmRx);
    i2s_del_channel(sPdmRx);
    sPdmRx = nullptr;
    return false;
  }
  INFO_SYSTEMF("[HAL_AUDIO] PDM mic started: %u Hz, CLK=%d DATA=%d, amplify=x%u, hpf=%u Hz", (unsigned)rate,
               (int)MIC_CLK_PIN, (int)MIC_DATA_PIN, (unsigned)sPdmAmplify, (unsigned)sPdmHpfHz);
  return true;
}

// Caller must hold I2sMicLockGuard.
static void pdmStopLocked() {
  if (sPdmRx) {
    i2s_channel_disable(sPdmRx);
    i2s_del_channel(sPdmRx);
    sPdmRx = nullptr;
  }
}
#endif // ENABLE_MICROPHONE_SENSOR

void audioSetPdmTuning(uint8_t amplify, uint16_t hpfHz) {
  if (amplify < 1) amplify = 1;
  if (amplify > 15) amplify = 15;
  if (hpfHz > 0 && hpfHz < 23) hpfHz = 23;
  if (hpfHz > 185) hpfHz = 185;
  sPdmAmplify = amplify;
  sPdmHpfHz = hpfHz;
}

void audioGetPdmTuning(uint8_t* amplify, uint16_t* hpfHz) {
  if (amplify) *amplify = sPdmAmplify;
  if (hpfHz) *hpfHz = sPdmHpfHz;
}

// No HAL mutex is held while the G2 backend takes its PCM mutex.
static uint32_t sourceOverruns(AudioSource source) {
#if ENABLE_MICROPHONE_SENSOR
  if (source == AUDIO_SRC_LOCAL_PDM)
#if MIC_BACKEND_ES7210
    return waveshareMicOverruns();
#else
    return __atomic_load_n(&sPdmOverruns, __ATOMIC_RELAXED);
#endif
#endif
  return source == AUDIO_SRC_G2_LEFT ? g2MicAfeIntegrityErrors() : 0;
}

bool audioCaptureOverruns(const char* owner, uint32_t* out) {
  if (!owner || !owner[0] || !out || !ensureAudioStateMutex()) return false;
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  const bool active = sCapturePhase == AudioCapturePhase::ACTIVE &&
      sCaptureOwner && strcmp(owner, sCaptureOwner) == 0;
  const AudioSource source = sAudioSource;
  const uint32_t generation = sCaptureGeneration, baseline = sCaptureOverrunBaseline;
  xSemaphoreGive(sAudioStateMutex);
  if (!active || (source != AUDIO_SRC_LOCAL_PDM && source != AUDIO_SRC_G2_LEFT)) return false;
  const uint32_t count = sourceOverruns(source);
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  const bool unchanged = sCapturePhase == AudioCapturePhase::ACTIVE &&
      generation == sCaptureGeneration && sCaptureOwner && strcmp(owner, sCaptureOwner) == 0;
  if (unchanged) *out = count - baseline;
  xSemaphoreGive(sAudioStateMutex);
  return unchanged;
}

// ── Availability (runtime; no compile-time default source) ────────────────────
bool audioSourceAvailable(AudioSource src) {
  switch (src) {
    case AUDIO_SRC_LOCAL_PDM:
#if ENABLE_MICROPHONE_SENSOR
      return true;   // Board-selected onboard hardware; startup validates the driver.
#else
      return false;
#endif
    case AUDIO_SRC_G2_LEFT:
      return g2LeftConnected();   // LEFT temple connected AND audio-notify subscribed
    default:
      return false;               // AUDIO_SRC_NONE and anything else
  }
}

bool audioAnySourceAvailable() {
  return audioSourceAvailable(AUDIO_SRC_LOCAL_PDM) ||
         audioSourceAvailable(AUDIO_SRC_G2_LEFT);
}

size_t audioListAvailableSources(AudioSource* out, size_t cap) {
  if (!out || cap == 0) return 0;
  size_t n = 0;
  if (audioSourceAvailable(AUDIO_SRC_LOCAL_PDM) && n < cap) out[n++] = AUDIO_SRC_LOCAL_PDM;
  if (audioSourceAvailable(AUDIO_SRC_G2_LEFT)   && n < cap) out[n++] = AUDIO_SRC_G2_LEFT;
  return n;
}

// ── Public API ───────────────────────────────────────────────────────────────
AudioSource audioGetSource() { return sAudioSource; }

bool audioSetSource(AudioSource src) {
  if (!ensureAudioStateMutex()) return false;
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (sCapturePhase != AudioCapturePhase::IDLE) {
    WARN_SYSTEMF("[HAL_AUDIO] refusing source switch while '%s' is capturing", sCaptureOwner);
    xSemaphoreGive(sAudioStateMutex);
    return false;
  }
  // Allow NONE (explicit deselect); any real source must be currently available.
  if (src != AUDIO_SRC_NONE && !audioSourceAvailable(src)) {
    WARN_SYSTEMF("[HAL_AUDIO] refusing unavailable source %d", (int)src);
    xSemaphoreGive(sAudioStateMutex);
    return false;
  }
  sAudioSource = src;
  xSemaphoreGive(sAudioStateMutex);
  return true;
}

bool audioCaptureActive() {
  const AudioCapturePhase phase = sCapturePhase;
  return phase == AudioCapturePhase::STARTING ||
         phase == AudioCapturePhase::ACTIVE;
}
bool audioCaptureBusy() { return sCapturePhase != AudioCapturePhase::IDLE; }
bool audioCaptureOwnedBy(const char* owner) {
  if (!ensureAudioStateMutex()) return false;
  const char* requestedOwner = owner ? owner : "audio";
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  const bool owned = sCapturePhase != AudioCapturePhase::IDLE &&
                     sCaptureOwner &&
                     strcmp(requestedOwner, sCaptureOwner) == 0;
  xSemaphoreGive(sAudioStateMutex);
  return owned;
}
// Unlocked like the phase reads; the pointer is loaded once so a release on
// another task cannot turn the checked value into null.
const char* audioCaptureOwner(){
  const char* owner = __atomic_load_n(&sCaptureOwner, __ATOMIC_RELAXED);
  return owner ? owner : "";
}

static bool audioCaptureStartImpl(const char* owner, uint32_t sampleRate,
                                  uint32_t nativeGeneration) {
  if (!ensureAudioStateMutex()) return false;
  const char* requestedOwner = owner ? owner : "audio";

  // ── Claim ownership + resolve the source under the state lock (fast) ─────────
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (sCapturePhase != AudioCapturePhase::IDLE) {
    // Only an already ACTIVE same-owner call is idempotent. Returning success
    // for STARTING would expose a backend that has not actually armed yet.
    const bool sameOwner = strcmp(requestedOwner, sCaptureOwner) == 0;
    const bool alreadyActive = sameOwner && sNativeG2Generation == nativeGeneration &&
                               sCapturePhase == AudioCapturePhase::ACTIVE;
    if (!alreadyActive) {
      WARN_SYSTEMF("[HAL_AUDIO] capture busy (held by '%s'), '%s' denied",
                   sCaptureOwner, requestedOwner);
    }
    xSemaphoreGive(sAudioStateMutex);
    return alreadyActive;
  }

  // Resolve: honor the selected source if still available, else fall back to any
  // available source (PDM-first). No implicit assumption that a source exists.
  AudioSource src = nativeGeneration ? AUDIO_SRC_G2_LEFT : sAudioSource;
  if (nativeGeneration && !audioSourceAvailable(src)) {
    xSemaphoreGive(sAudioStateMutex);
    return false;
  }
  if (!nativeGeneration && (src == AUDIO_SRC_NONE || !audioSourceAvailable(src))) {
    if      (audioSourceAvailable(AUDIO_SRC_LOCAL_PDM)) src = AUDIO_SRC_LOCAL_PDM;
    else if (audioSourceAvailable(AUDIO_SRC_G2_LEFT))   src = AUDIO_SRC_G2_LEFT;
    else {
      xSemaphoreGive(sAudioStateMutex);
      WARN_SYSTEMF("[HAL_AUDIO] '%s' start failed — no mic source available",
                   requestedOwner);
      return false;
    }
  }
  if (sampleRate == 0) sampleRate = AUDIO_HAL_SAMPLE_RATE;
  if (nativeGeneration) sNativePreviousSource = sAudioSource;
  sAudioSource  = src;               // latch resolved source for audioReadPcm dispatch
  sCaptureRate  = sampleRate;
  sNativeG2Generation = nativeGeneration;
  sCaptureOwner = requestedOwner;            // provisional claim; rolled back on failure
  sCapturePhase = AudioCapturePhase::STARTING;
  ++sCaptureGeneration;
  xSemaphoreGive(sAudioStateMutex);

  // ── Start the backend OUTSIDE the state lock (BLE send / PDM warm-up block) ──
  bool ok = false;
  if (src == AUDIO_SRC_LOCAL_PDM) {
#if ENABLE_MICROPHONE_SENSOR
    I2sMicLockGuard guard("audio.start");
#if MIC_BACKEND_ES7210
    ok = waveshareMicStart(sampleRate);
#else
    ok = pdmStartLocked(sampleRate);
#endif
#endif
  } else if (src == AUDIO_SRC_G2_LEFT) {
    // Native control owns mic start/stop. Legacy capture needs both a decoder
    // and AudioCtrCmd; never send the latter into native Conversate.
    if (nativeGeneration) {
      ok = g2MicSetAfeFeedActive(true, nativeGeneration);
    } else {
      ok = g2MicStreamEnable(true) && g2MicSetAfeFeedActive(true);
      if (!ok) g2MicStreamEnable(false);   // undo a half-armed stream
    }
  }

  const uint32_t overrunBaseline = ok ? sourceOverruns(src) : 0;

  // Revalidate the provisional claim. A source-loss callback may have moved it
  // to STOPPING while BLE/PDM startup blocked. STARTING cannot be reused, so a
  // cancelled starter can safely tear down its own backend before publishing
  // IDLE; no newer owner can be admitted in between.
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  const bool sameOwner = sCaptureOwner &&
                         strcmp(requestedOwner, sCaptureOwner) == 0;
  if (ok && sameOwner && sCapturePhase == AudioCapturePhase::STARTING) {
    sCaptureOverrunBaseline = overrunBaseline;
    sCapturePhase = AudioCapturePhase::ACTIVE;
    xSemaphoreGive(sAudioStateMutex);
    // NOTE: no FAST-interval hold here. The HAL claim includes the idle-open
    // mic (autostart at boot), which must NOT pin the glasses' radio or paint
    // a page — the RECORDER acquires FAST + the capture container around each
    // actual recording (System_Microphone startRecordingInternal/finalize).
    return true;
  }
  const bool cleanupStartedBackend = ok;
  if (sCapturePhase == AudioCapturePhase::STARTING) {
    sCapturePhase = AudioCapturePhase::STOPPING;
  }
  xSemaphoreGive(sAudioStateMutex);

  if (cleanupStartedBackend) {
    if (src == AUDIO_SRC_LOCAL_PDM) {
#if ENABLE_MICROPHONE_SENSOR
      I2sMicLockGuard guard("audio.start.cancel");
#if MIC_BACKEND_ES7210
      waveshareMicStop();
#else
      pdmStopLocked();
#endif
#endif
    } else if (src == AUDIO_SRC_G2_LEFT) {
      if (!nativeGeneration) g2MicStreamEnable(false);
      g2MicSetAfeFeedActive(false);
    }
  }

  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  // STOPPING excludes replacement claims until cleanup above is complete.
  if (sCapturePhase == AudioCapturePhase::STOPPING) {
    if (nativeGeneration) sAudioSource = sNativePreviousSource;
    sCaptureOwner = nullptr;
    sCapturePhase = AudioCapturePhase::IDLE;
  }
  xSemaphoreGive(sAudioStateMutex);
  return false;
}

bool audioCaptureStart(const char* owner, uint32_t sampleRate) {
  return audioCaptureStartImpl(owner, sampleRate, 0);
}

bool audioCaptureStartG2Native(const char* owner, uint32_t leftGeneration) {
  return owner && owner[0] && leftGeneration &&
      audioCaptureStartImpl(owner, AUDIO_HAL_SAMPLE_RATE, leftGeneration);
}

void audioCapturePauseG2Native(const char* owner, bool paused) {
  if (!owner || !ensureAudioStateMutex()) return;
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (sCapturePhase == AudioCapturePhase::ACTIVE && sNativeG2Generation &&
      sCaptureOwner && strcmp(owner, sCaptureOwner) == 0) {
    // This backend operation only takes the short PCM mutex and never calls
    // HAL/BLE. Holding the ownership lock prevents delayed cleanup from
    // freezing a successor capture after this one has been released.
    g2MicPauseAfeFeed(paused);
  }
  xSemaphoreGive(sAudioStateMutex);
}

void audioCaptureStop(const char* owner) {
  if (!ensureAudioStateMutex()) return;

  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (sCapturePhase == AudioCapturePhase::IDLE || !sCaptureOwner) {
    xSemaphoreGive(sAudioStateMutex);
    return;
  }
  if (owner && strcmp(owner, sCaptureOwner) != 0) {
    WARN_SYSTEMF("[HAL_AUDIO] stop by '%s' ignored — capture held by '%s'",
                 owner, sCaptureOwner);
    xSemaphoreGive(sAudioStateMutex);
    return;
  }
  if (sCapturePhase == AudioCapturePhase::STARTING) {
    // The starter owns backend startup and will observe this cancellation,
    // unwind any half-started backend, then publish IDLE. This path must remain
    // non-blocking for BLE disconnect callbacks.
    sCapturePhase = AudioCapturePhase::STOPPING;
    xSemaphoreGive(sAudioStateMutex);
    return;
  }
  if (sCapturePhase == AudioCapturePhase::STOPPING) {
    xSemaphoreGive(sAudioStateMutex);
    return;
  }
  const AudioSource src = sAudioSource;
  const bool nativeG2 = sNativeG2Generation != 0;
  sCapturePhase = AudioCapturePhase::STOPPING;
  xSemaphoreGive(sAudioStateMutex);

  // Tear down the backend outside the lock.
  if (src == AUDIO_SRC_LOCAL_PDM) {
#if ENABLE_MICROPHONE_SENSOR
    I2sMicLockGuard guard("audio.stop");
#if MIC_BACKEND_ES7210
    waveshareMicStop();
#else
    pdmStopLocked();
#endif
#endif
  } else if (src == AUDIO_SRC_G2_LEFT) {
    if (!nativeG2) {
      g2MicLinkFastRelease();              // safety net (latched no-op if the
                                         // recorder already released)
      g2MicStreamEnable(false);            // AudioCtrCmd{en=0} — stop the glasses stream
    }
    g2MicSetAfeFeedActive(false);        // disarm the ring/decoder
  }

  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (nativeG2) sAudioSource = sNativePreviousSource;
  sCaptureOwner = nullptr;
  sCapturePhase = AudioCapturePhase::IDLE;
  xSemaphoreGive(sAudioStateMutex);
}

size_t audioReadPcm(int16_t* out, size_t maxSamples, uint32_t timeoutMs) {
  if (!out || maxSamples == 0) return 0;
  if (sCapturePhase != AudioCapturePhase::ACTIVE) return 0;

  if (sAudioSource == AUDIO_SRC_G2_LEFT) {
    return g2MicReadPcmSamples(out, maxSamples, timeoutMs);
  }

#if ENABLE_MICROPHONE_SENSOR
  if (sAudioSource != AUDIO_SRC_LOCAL_PDM) return 0;
#if MIC_BACKEND_ES7210
  I2sMicLockGuard guard("audio.read");
  return waveshareMicRead(out,maxSamples,timeoutMs);
#else
  if (!sPdmRx) return 0;
  size_t bytesRead = 0;
  esp_err_t err;
  {
    I2sMicLockGuard guard("audio.read");
    if (!sPdmRx) return 0;
    err = i2s_channel_read(sPdmRx, out, maxSamples * sizeof(int16_t),
                           &bytesRead, timeoutMs);
  }
  // IDF preserves bytes already copied when a later DMA-buffer wait times out.
  // In particular, low sample rates can return useful PCM before the caller's
  // read is full. Discarding it would punch gaps in recordings and DSP input.
  if (err != ESP_OK && err != ESP_ERR_TIMEOUT) return 0;
  return bytesRead / sizeof(int16_t);
#endif
#else
  return 0;   // no PDM backend on this board; G2 handled above
#endif
}

size_t audioTrimBufferedPcm(const char* owner, size_t keepNewestSamples) {
  if (!owner || !owner[0] || !ensureAudioStateMutex()) return 0;

  AudioSource source = AUDIO_SRC_NONE;
  xSemaphoreTake(sAudioStateMutex, portMAX_DELAY);
  if (sCapturePhase == AudioCapturePhase::ACTIVE && sCaptureOwner &&
      strcmp(owner, sCaptureOwner) == 0) {
    source = sAudioSource;
  }
  xSemaphoreGive(sAudioStateMutex);

  // Never nest the HAL state mutex with a backend mutex. A concurrent stop can
  // make this a harmless no-op; it cannot transfer ownership while the
  // recorder FSM is still entering CAPTURING.
  if (source == AUDIO_SRC_G2_LEFT) {
    return g2MicTrimAfeRingToNewest(keepNewestSamples);
  }
  return 0;
}

#endif // ENABLE_MICROPHONE
