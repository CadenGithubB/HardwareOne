// =============================================================================
// G2 glasses — "LED" sub-page implementation
// =============================================================================
// See header for the contract. Mirrors the ESP-NOW App page's sub-mode shape
// (file-static level enum + per-level showMenu + one tap dispatcher) and the
// Automations page's cmd_exec redraw plumbing. Color rows use the shared
// G2Paginator chrome ("<< Prev page" / "Next page >>") since 76 names far
// exceed one lens screen.

#include "G2_Page_LED.h"

#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES && ENABLE_NEOPIXEL

#include <Arduino.h>
#include "G2_Glasses.h"        // g2ShowListPage / g2Set/GetHijackPage
#include "G2_Page_Common.h"    // G2Paginator chrome
#include "G2_Page_Sensors.h"   // g2ShowSensorsMenu — Back target
#include "G2_HijackCmd.h"      // G2CmdCookie / g2SubmitHijackCommand / redraw plumbing
#include "G2_ReplyNotice.h"    // g2ReplyRefused
#include "System_NeoPixel.h"   // colorTable / ledEffectNames / ledBrightnessNextPreset
#include "System_Settings.h"   // gSettings.ledBrightness (label)
#include "System_Debug.h"

// -----------------------------------------------------------------------------
// Sub-level state
// -----------------------------------------------------------------------------
enum LedSub : uint8_t { LED_SUB_ROOT = 0, LED_SUB_COLORS = 1, LED_SUB_EFFECTS = 2 };
static LedSub sSub = LED_SUB_ROOT;

// The lights this device has and the one the rows act on (the same list as
// the OLED LED page). With one light the commands name none.
EXT_RAM_BSS_ATTR static LedUiLight sLights[kLedUiMaxLights];
static uint8_t sLightCount = 0;
static uint8_t sLight = 0;

static void refreshLights() {
  sLightCount = ledUiLights(sLights, kLedUiMaxLights);
  if (sLight >= sLightCount) sLight = 0;
}

// Root rows above Color: the Light row, when there is a choice.
static uint32_t rootOffset() { return sLightCount > 1 ? 1 : 0; }

// "<word> " for the selected light, or "" with one light.
static const char* targetPrefix() {
  static char prefix[16];
  if (sLightCount > 1) {
    snprintf(prefix, sizeof(prefix), "%.11s ", sLights[sLight].word);
  } else {
    prefix[0] = '\0';
  }
  return prefix;
}

static int selectedBrightness() {
  return sLightCount ? ledUiBrightness(sLights[sLight]) : gSettings.ledBrightness;
}
static size_t sColorPage = 0;   // paginator page for the color list

// Every transition bumps the menu generation so in-flight cmd_exec redraw
// callbacks with an older gen get dropped (same rationale as ESP-NOW's setSub).
// The renderers call it only once the lens accepted the sub-level's rows.
static inline void setSub(LedSub s) {
  if (sSub == s) return;
  sSub = s;
  g2BumpMenuGen();
}

static G2CmdCookie buildCookie() {
  G2CmdCookie cookie{};
  cookie.targetPage   = g2GetHijackPage();
  cookie.targetNetSub = (uint8_t)sSub;
  return cookie;
}

// -----------------------------------------------------------------------------
// Renderers
// -----------------------------------------------------------------------------
// ROOT is also the page's entry level, so its publish claims the LED hijack
// page (a no-op when already there).
static void showRootMenu() {
  // Live brightness label — static buffer because g2ShowListPage expects the
  // row pointers to stay valid until it returns (same idiom everywhere).
  EXT_RAM_BSS_ATTR static char brightRow[28];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char backRow[48];    // "<- Hardware", or why a tap was refused
  EXT_RAM_BSS_ATTR static char lightRow[28];   // "Light: Encoder 2"
  refreshLights();
  snprintf(brightRow, sizeof(brightRow), "Brightness: %d%%", selectedBrightness());
  g2LensNoticeBackRow(G2_HIJACK_PAGE_LED, "<- Hardware", backRow, sizeof(backRow));
  const char* items[6];
  size_t n = 0;
  items[n++] = backRow;          // 0
  if (sLightCount > 1) {         // 1 — tap picks the next light
    snprintf(lightRow, sizeof(lightRow), "Light: %.11s", sLights[sLight].label);
    items[n++] = lightRow;
  }
  items[n++] = "Color >";
  items[n++] = "Effect >";
  items[n++] = brightRow;        // tap cycles the shared preset ladder
  items[n++] = "Off";            // ledclear (also cancels a running effect)
  g2ShowListPageAndPublish(items, n, [] {
    setSub(LED_SUB_ROOT);
    g2SetHijackPage(G2_HIJACK_PAGE_LED);
  });
}

// Colors: "<- Back" + up to kColorsPerPage names + paginator chrome. 76 names
// (off + colorTable) at 10/page = 8 pages.
static constexpr size_t kColorsPerPage = 10;
static constexpr size_t kColorRowMax   = 1 + kColorsPerPage + 2;  // back + items + prev/next
static G2Paginator sColorPg;   // window of the color rows on the lens

static void showColorsMenu() {
  EXT_RAM_BSS_ATTR static char rows[kColorRowMax][32];
  EXT_RAM_BSS_ATTR static const char* ptrs[kColorRowMax];  // PSRAM: deep-copied by g2ShowListPage
  const size_t total = 1 + (size_t)numColors;   // "off" + palette

  G2Paginator pg = g2PaginatorPrepare(total, kColorsPerPage, sColorPage);
  size_t row = 0;
  g2LensNoticeBackRow(G2_HIJACK_PAGE_LED, "<- Back", rows[row], sizeof(rows[row]));
  ptrs[row] = rows[row];
  row++;
  for (size_t i = pg.startIdx; i < pg.endIdx; i++) {
    if (i == 0) {
      snprintf(rows[row], sizeof(rows[row]), "off");
    } else {
      ColorEntry entry;
      memcpy_P(&entry, &colorTable[i - 1], sizeof(ColorEntry));
      snprintf(rows[row], sizeof(rows[row]), "%s", entry.name);
    }
    ptrs[row] = rows[row];
    row++;
  }
  row = g2PaginatorWriteChrome(pg, sColorPage, row, kColorRowMax,
                               &rows[0][0], sizeof(rows[0]), ptrs);
  g2ShowListPageAndPublish(ptrs, row, [&pg] {
    setSub(LED_SUB_COLORS);
    sColorPg = pg;
  });
}

static void showEffectsMenu() {
  EXT_RAM_BSS_ATTR static char backRow[48];    // "<- Back", or why a tap was refused
  g2LensNoticeBackRow(G2_HIJACK_PAGE_LED, "<- Back", backRow, sizeof(backRow));
  const char* items[2 + 8];   // back + shared names + off (headroom)
  size_t n = 0;
  items[n++] = backRow;
  for (int i = 0; i < ledEffectNameCount && n < sizeof(items) / sizeof(items[0]) - 1; i++) {
    items[n++] = ledEffectNames[i];
  }
  items[n++] = "off";
  g2ShowListPageAndPublish(items, n, [] { setSub(LED_SUB_EFFECTS); });
}

// -----------------------------------------------------------------------------
// Tap dispatch
// -----------------------------------------------------------------------------
static void ledBrightnessDone(bool /*ok*/, const char* /*result*/,
                              const G2CmdCookie& c, void* /*ud*/) {
  // Re-render ROOT so the brightness label reflects the committed value; a
  // refusal keeps the old value and names its reason in the back row.
  (void)g2EnqueueRedraw(c, showRootMenu, "LED brightness");
}

// Redraws the level the user is on (the applier already dropped the job if a
// level change bumped the menu generation since the submit).
static void redrawLedLevel() {
  if (g2GetHijackPage() != G2_HIJACK_PAGE_LED) return;
  switch (sSub) {
    case LED_SUB_COLORS:  showColorsMenu();  return;
    case LED_SUB_EFFECTS: showEffectsMenu(); return;
    default:              showRootMenu();    return;
  }
}

// Color / effect / Off: the LED itself is the feedback, so a success leaves
// the list (and its scroll) alone. A refusal redraws the level so its back
// row says why nothing changed.
static void ledActionDone(bool ok, const char* result,
                          const G2CmdCookie& c, void* /*ud*/) {
  if (!g2ReplyRefused(ok, result)) return;
  (void)g2EnqueueRedraw(c, redrawLedLevel, "LED refused");
}

static void rootHandleTap(uint32_t idx) {
  if (idx == 0) { g2ShowSensorsMenu(); return; }  // <- Sensors
  refreshLights();
  const uint32_t offset = rootOffset();
  if (offset && idx == 1) {
    sLight = (uint8_t)((sLight + 1) % sLightCount);
    showRootMenu();
    return;
  }
  switch (idx - offset) {
    case 1: sColorPage = 0; showColorsMenu(); return;
    case 2: showEffectsMenu(); return;
    case 3: {
      // Cycle the shared preset ladder; redraw on completion so the label
      // shows the value the command actually committed.
      char cmd[48];
      snprintf(cmd, sizeof(cmd), "ledbrightness %s%d", targetPrefix(),
               ledBrightnessNextPreset(selectedBrightness()));
      if (!g2SubmitHijackCommand(cmd, buildCookie(), ledBrightnessDone, nullptr)) {
        DEBUG_G2F("[G2-LED] brightness submit failed (queue full)");
      }
      return;
    }
    case 4: {
      char cmd[32];
      if (sLightCount > 1) {
        snprintf(cmd, sizeof(cmd), "ledclear %.11s", sLights[sLight].word);
      } else {
        strlcpy(cmd, "ledclear", sizeof(cmd));
      }
      (void)g2SubmitHijackCommand(cmd, buildCookie(), ledActionDone, nullptr);
      return;
    }
    default: return;
  }
}

static void colorsHandleTap(uint32_t idx) {
  if (idx == 0) { showRootMenu(); return; }       // <- Back
  // Paginator chrome rows?
  if (sColorPg.prevRow >= 0 && idx == (uint32_t)sColorPg.prevRow) {
    if (sColorPage > 0) sColorPage--;
    showColorsMenu();
    return;
  }
  if (sColorPg.nextRow >= 0 && idx == (uint32_t)sColorPg.nextRow) {
    sColorPage++;
    showColorsMenu();
    return;
  }
  // Item row: map back to the color index. Row 1 on the page = startIdx.
  const size_t item = sColorPg.startIdx + (idx - 1);
  if (item >= sColorPg.endIdx) return;
  char cmd[56];
  if (item == 0) {
    snprintf(cmd, sizeof(cmd), "ledcolor %soff", targetPrefix());
  } else {
    ColorEntry entry;
    memcpy_P(&entry, &colorTable[item - 1], sizeof(ColorEntry));
    snprintf(cmd, sizeof(cmd), "ledcolor %s%s", targetPrefix(), entry.name);
  }
  // The result is visible on the physical LED itself, and staying on the
  // list lets the user flip through swatches; only a refusal redraws.
  (void)g2SubmitHijackCommand(cmd, buildCookie(), ledActionDone, nullptr);
}

static void effectsHandleTap(uint32_t idx) {
  if (idx == 0) { showRootMenu(); return; }       // <- Back
  const int sel = (int)idx - 1;
  if (sel > ledEffectNameCount) return;           // names + trailing off row
  const char* name = (sel < ledEffectNameCount) ? ledEffectNames[sel] : "off";
  char cmd[48];
  snprintf(cmd, sizeof(cmd), "ledeffect %s%s", targetPrefix(), name);
  // Non-blocking engine: returns immediately; picking another effect replaces
  // the running one, "off" cancels. Stay on the list (a refusal redraws).
  (void)g2SubmitHijackCommand(cmd, buildCookie(), ledActionDone, nullptr);
}

void g2LedHandleTap(uint32_t idx) {
  switch (sSub) {
    case LED_SUB_COLORS:  colorsHandleTap(idx);  return;
    case LED_SUB_EFFECTS: effectsHandleTap(idx); return;
    default:              rootHandleTap(idx);    return;
  }
}

// -----------------------------------------------------------------------------
// Entry + registry stub
// -----------------------------------------------------------------------------
void g2ShowLedMenu() {
  sColorPage = 0;
  showRootMenu();   // claims the LED page only if the lens shows it
}

void g2BuildLedInfo(char* out, size_t cap) {
  if (!out || cap == 0) return;
  refreshLights();
  if (sLightCount > 1) {
    snprintf(out, cap, "LED control (light / color / effect / brightness)\n%s brightness: %d%%",
             sLights[sLight].label, selectedBrightness());
  } else {
    snprintf(out, cap, "LED control (color / effect / brightness)\nBrightness: %d%%",
             gSettings.ledBrightness);
  }
}

#endif  // ENABLE_BLUETOOTH && ENABLE_G2_GLASSES && ENABLE_NEOPIXEL
