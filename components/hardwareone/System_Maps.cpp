#include "System_BuildConfig.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include "System_Filesystem.h"  // requireQuotedPath (uniform quoted-path rule)
#include "System_MapViewportCore.h"
#include "System_Maps.h"
#include "System_Clock.h"  // Clock::isValidEpoch — one epoch-validity vocabulary
#include "System_CommandRegistry.h"

#if ENABLE_MAPS

#include <FS.h>
#include <ArduinoJson.h>
#include <cstring>
#include <memory>

#include "System_Command.h"
#include "System_SensorLogging.h"
#include "System_Debug.h"
#include "System_VFS.h"
#include "System_CaptureCrypto.h"  // a track sealed at rest: rows revealed for a caller who may read it
#include "System_AuthIdentity.h"  // currentAuthContext

#include "System_I2C.h"
#include "System_MemUtil.h"
#include "System_Mutex.h"
#include "System_Settings.h"  // gSettings (previously only reached transitively via the
                               // ENABLE_OLED_DISPLAY-gated OLED_Display.h include below —
                               // broke on I2C-disabled builds since gSettings is used
                               // unconditionally throughout this file)
#include "System_Utils.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#if ENABLE_OLED_DISPLAY
#include <Adafruit_SSD1306.h>
#include "OLED_Display.h"
#include "System_FileManager.h"
#endif

#include "i2csensor_seesaw.h"

#if ENABLE_GPS_SENSOR
#include "i2csensor_pa1010d.h"
#include "System_I2C_Manager.h"
#endif

// =============================================================================
// MapCore Static Member (works without GPS)
// =============================================================================

EXT_RAM_BSS_ATTR LoadedMap MapCore::_currentMap = {};  // PSRAM: its constructor runs after PSRAM init, like _filename below
LocationContext LocationContextManager::_context = {"", 0, MAP_FEATURE_HIGHWAY, "", 0, MAP_FEATURE_PARK, 0, 0, 0, false};

float gMapRotation = 0.0f;  // Rotation angle in degrees

// Center position for map viewing without GPS
float gMapCenterLat = 0.0f;
float gMapCenterLon = 0.0f;
bool gMapCenterSet = false;  // Non-static for external access from file browser
bool gMapManuallyPanned = false;  // Track if user has manually moved the map

// Momentum-based scrolling for smoother panning
float gMapVelocityLat = 0.0f;
float gMapVelocityLon = 0.0f;
float gMapRotationVelocity = 0.0f;  // For smooth rotation

// Zoom level (1.0 = default, higher = zoomed in)
float gMapZoom = 1.0f;

// =============================================================================
// Discrete map panning (shared)
// =============================================================================
// Moves the map center by accumulated screen-space steps. The viewport helper
// shares projection constants with renderMap(), so one tap is a stable fraction
// of what is actually visible rather than a fraction of the loaded map bounds.
void mapPanViewportSteps(int32_t stepsX, int32_t stepsY,
                         int viewportWidth, int viewportHeight,
                         float renderZoom, float frac) {
  const LoadedMap& m = MapCore::getCurrentMap();
  if (!m.valid || (stepsX == 0 && stepsY == 0)) return;

  const hw1_map_viewport::PanRequest request = {
      stepsX,
      stepsY,
      viewportWidth,
      viewportHeight,
      renderZoom,
      gMapRotation,
      frac,
      m.header.minLat / 1000000.0f,
      m.header.maxLat / 1000000.0f,
      m.header.minLon / 1000000.0f,
      m.header.maxLon / 1000000.0f,
  };
  if (hw1_map_viewport::applyPan(gMapCenterLat, gMapCenterLon, request)) {
    gMapCenterSet = true;
    gMapManuallyPanned = true;
  }
}

// =============================================================================
// Map Feature Highlighting System
// =============================================================================

MapHighlight gMapHighlight = {HIGHLIGHT_NONE, "", 0, false, 300, 0, false};

void mapHighlightClear() {
  gMapHighlight.mode = HIGHLIGHT_NONE;
  gMapHighlight.name[0] = '\0';
  gMapHighlight.active = false;
}

void mapHighlightByName(const char* name, bool prefixMatch, uint32_t blinkMs) {
  gMapHighlight.mode = HIGHLIGHT_BY_NAME;
  strncpy(gMapHighlight.name, name, sizeof(gMapHighlight.name) - 1);
  gMapHighlight.name[sizeof(gMapHighlight.name) - 1] = '\0';
  gMapHighlight.prefixMatch = prefixMatch;
  gMapHighlight.blinkIntervalMs = blinkMs;
  gMapHighlight.startTime = millis();
  gMapHighlight.active = true;
}

void mapHighlightByType(uint8_t featureType, uint32_t blinkMs) {
  gMapHighlight.mode = HIGHLIGHT_BY_TYPE;
  gMapHighlight.featureType = featureType;
  gMapHighlight.blinkIntervalMs = blinkMs;
  gMapHighlight.startTime = millis();
  gMapHighlight.active = true;
}

void mapHighlightByNameAndType(const char* name, uint8_t featureType, uint32_t blinkMs) {
  gMapHighlight.mode = HIGHLIGHT_BY_NAME_AND_TYPE;
  strncpy(gMapHighlight.name, name, sizeof(gMapHighlight.name) - 1);
  gMapHighlight.name[sizeof(gMapHighlight.name) - 1] = '\0';
  gMapHighlight.featureType = featureType;
  gMapHighlight.prefixMatch = false;
  gMapHighlight.blinkIntervalMs = blinkMs;
  gMapHighlight.startTime = millis();
  gMapHighlight.active = true;
}

bool mapHighlightMatches(uint16_t nameIndex, uint8_t featureType) {
  if (!gMapHighlight.active || gMapHighlight.mode == HIGHLIGHT_NONE) return false;
  
  bool typeMatches = (gMapHighlight.featureType == featureType);
  bool nameMatches = false;
  
  if (gMapHighlight.mode == HIGHLIGHT_BY_TYPE) {
    return typeMatches;
  }
  
  // Check name match
  if (nameIndex != HWMAP_NO_NAME) {
    const char* featureName = MapCore::getName(nameIndex);
    if (featureName) {
      if (gMapHighlight.prefixMatch) {
        nameMatches = (strncmp(featureName, gMapHighlight.name, strlen(gMapHighlight.name)) == 0);
      } else {
        nameMatches = (strcmp(featureName, gMapHighlight.name) == 0);
      }
    }
  }
  
  if (gMapHighlight.mode == HIGHLIGHT_BY_NAME) {
    return nameMatches;
  }
  
  // HIGHLIGHT_BY_NAME_AND_TYPE
  return nameMatches && typeMatches;
}

bool mapHighlightIsVisible() {
  if (!gMapHighlight.active) return false;
  if (gMapHighlight.blinkIntervalMs == 0) return true;  // Solid highlight
  
  // Blink: alternate on/off based on time
  uint32_t elapsed = millis() - gMapHighlight.startTime;
  return ((elapsed / gMapHighlight.blinkIntervalMs) % 2) == 0;
}

// =============================================================================
// Layer Visibility System
// =============================================================================

static uint16_t sVisibleLayers = LAYER_ALL;  // All layers visible by default

// Per-subtype visibility bitmask: bit N = subtype N is visible.
// Indexed directly by MapFeatureType value. Max value is 0x40=64, so 65 bytes.
// All bits 1 = all subtypes visible (default).
static uint8_t sSubtypeVisibility[65];
static bool sSubtypeVisibilityInited = false;

static void ensureSubtypeVisibilityInited() {
  if (!sSubtypeVisibilityInited) {
    memset(sSubtypeVisibility, 0xFF, sizeof(sSubtypeVisibility));
    sSubtypeVisibilityInited = true;
  }
}

uint16_t mapLayersGetVisible() {
  return sVisibleLayers;
}

void mapLayersSetVisible(uint16_t layers) {
  sVisibleLayers = layers;
}

void mapLayerToggle(uint16_t layer) {
  sVisibleLayers ^= layer;
}

bool mapSubtypeIsVisible(uint8_t featureType, uint8_t subtype) {
  ensureSubtypeVisibilityInited();
  if (featureType > 64 || subtype > 7) return true;
  return (sSubtypeVisibility[featureType] >> subtype) & 1;
}

void mapSubtypeToggle(uint8_t featureType, uint8_t subtype) {
  ensureSubtypeVisibilityInited();
  if (featureType <= 64 && subtype <= 7) sSubtypeVisibility[featureType] ^= (1 << subtype);
}

uint8_t mapSubtypeGetMask(uint8_t featureType) {
  ensureSubtypeVisibilityInited();
  if (featureType > 64) return 0xFF;
  return sSubtypeVisibility[featureType];
}

void mapSubtypeSetMask(uint8_t featureType, uint8_t mask) {
  ensureSubtypeVisibilityInited();
  if (featureType <= 64) sSubtypeVisibility[featureType] = mask;
}

bool mapLayerIsVisible(uint8_t featureType) {
  switch (featureType) {
    case MAP_FEATURE_HIGHWAY:  return (sVisibleLayers & LAYER_HIGHWAYS) != 0;
    case MAP_FEATURE_ROAD_MAJOR: return (sVisibleLayers & LAYER_MAJOR) != 0;
    case MAP_FEATURE_ROAD_MINOR: return (sVisibleLayers & LAYER_MINOR) != 0;
    case MAP_FEATURE_PATH:     return (sVisibleLayers & LAYER_PATHS) != 0;
    case MAP_FEATURE_WATER:    return (sVisibleLayers & LAYER_WATER) != 0;
    case MAP_FEATURE_PARK:     return (sVisibleLayers & LAYER_PARKS) != 0;
    case MAP_FEATURE_LAND_MASK: return (sVisibleLayers & LAYER_LAND_MASK) != 0;
    case MAP_FEATURE_RAILWAY:  return (sVisibleLayers & LAYER_RAILWAYS) != 0;
    case MAP_FEATURE_BUS:      return (sVisibleLayers & LAYER_TRANSIT) != 0;
    case MAP_FEATURE_FERRY:    return (sVisibleLayers & LAYER_TRANSIT) != 0;
    case MAP_FEATURE_BUILDING: return (sVisibleLayers & LAYER_BUILDINGS) != 0;
    case MAP_FEATURE_STATION:  return (sVisibleLayers & LAYER_TRANSIT) != 0;
    default: return true;
  }
}

// Build a MapRenderParams snapshot from current global state
MapRenderParams mapRenderParamsFromGlobals() {
  ensureSubtypeVisibilityInited();
  MapRenderParams p;
  p.zoom = gMapZoom;
  p.rotation = gMapRotation;
  p.visibleLayers = sVisibleLayers;
  memcpy(p.subtypeVisibility, sSubtypeVisibility, sizeof(p.subtypeVisibility));
  return p;
}

// Static helpers: check visibility against a MapRenderParams (no global reads)
static bool paramLayerIsVisible(const MapRenderParams& p, uint8_t featureType) {
  switch (featureType) {
    case MAP_FEATURE_HIGHWAY:    return (p.visibleLayers & LAYER_HIGHWAYS) != 0;
    case MAP_FEATURE_ROAD_MAJOR: return (p.visibleLayers & LAYER_MAJOR) != 0;
    case MAP_FEATURE_ROAD_MINOR: return (p.visibleLayers & LAYER_MINOR) != 0;
    case MAP_FEATURE_PATH:       return (p.visibleLayers & LAYER_PATHS) != 0;
    case MAP_FEATURE_WATER:      return (p.visibleLayers & LAYER_WATER) != 0;
    case MAP_FEATURE_PARK:       return (p.visibleLayers & LAYER_PARKS) != 0;
    case MAP_FEATURE_LAND_MASK:  return (p.visibleLayers & LAYER_LAND_MASK) != 0;
    case MAP_FEATURE_RAILWAY:    return (p.visibleLayers & LAYER_RAILWAYS) != 0;
    case MAP_FEATURE_BUS:        return (p.visibleLayers & LAYER_TRANSIT) != 0;
    case MAP_FEATURE_FERRY:      return (p.visibleLayers & LAYER_TRANSIT) != 0;
    case MAP_FEATURE_BUILDING:   return (p.visibleLayers & LAYER_BUILDINGS) != 0;
    case MAP_FEATURE_STATION:    return (p.visibleLayers & LAYER_TRANSIT) != 0;
    default: return true;
  }
}

static bool paramSubtypeIsVisible(const MapRenderParams& p, uint8_t featureType, uint8_t subtype) {
  if (featureType > 64 || subtype > 7) return true;
  return (p.subtypeVisibility[featureType] >> subtype) & 1;
}

// =============================================================================
// MapRenderer Base Class - Default Feature Styles
// =============================================================================

// Shade bands (0-15): brightness encodes prominence AND z-order (max-write).
// The G2 lens shows roughly 8 visually distinct levels, so classes sit on a
// coarse ladder (13/11/9/7/5/3) with MAP_SHADE_MAX=15 reserved for overlays.
// Bands, not fine gradations: adjacent nibbles look alike on the lens.
// The OLED crushes shade>0 to white, so these values only affect the G2.
MapFeatureStyle MapRenderer::getFeatureStyle(MapFeatureType type) {
  // Default styles (can be overridden by subclasses)
  switch (type) {
    case MAP_FEATURE_HIGHWAY:
      return {LINE_SOLID, 3, 13, true};   // Brightest feature class, thicker
    case MAP_FEATURE_ROAD_MAJOR:
      return {LINE_SOLID, 2, 11, true};
    case MAP_FEATURE_ROAD_MINOR:
      return {LINE_DASHED, 1, 9, true};
    case MAP_FEATURE_PATH:
      return {LINE_DOTTED, 1, 5, true};
    case MAP_FEATURE_WATER:
      return {LINE_SOLID, 1, 7, true};
    case MAP_FEATURE_PARK:
      return {LINE_DOTTED, 1, 3, false};  // Skip on mono
    case MAP_FEATURE_LAND_MASK:
      return {LINE_DOTTED, 1, 3, true};   // Coastline, thin dotted, dimmest
    case MAP_FEATURE_RAILWAY:
      return {LINE_DASHED, 1, 7, true};
    case MAP_FEATURE_BUS:
      return {LINE_DASHED, 1, 5, true};
    case MAP_FEATURE_FERRY:
      return {LINE_DASHED, 2, 5, true};
    case MAP_FEATURE_BUILDING:
      return {LINE_NONE, 1, 3, false};    // Skip
    case MAP_FEATURE_STATION:
      return {LINE_SOLID, 1, 9, true};    // Point marker
    default:
      return {LINE_SOLID, 1, 9, true};
  }
}

// =============================================================================
// MapCore - Map File Loading (Display-Agnostic)
// =============================================================================

bool MapCore::loadMapFile(const char* path, const char** why) {
  // Hands the reason of a failed load to the caller that asked for it.
  auto refused = [&](const char* reason) {
    if (why) *why = reason;
    return false;
  };
  // Hold the map lock across the WHOLE load: the unloadMap + fresh pool/slots/
  // tileDir allocation below must be atomic w.r.t. any concurrent renderMap, or
  // a render could see valid=true with a half-built cache. Taken before the FS
  // lock (global order: map -> FS). unloadMap's own guard no-ops (reentrant).
  MapCacheGuard mapGuard("MapCore.loadMapFile");

  // Pause sensor polling during file I/O to prevent I2C contention
  pollPause();
  vTaskDelay(pdMS_TO_TICKS(50));  // Let any in-flight I2C complete

  FsLockGuard fsGuard("MapCore.loadMapFile");
  
  if (!VFS::existsGuarded(path, currentAuthContext())) {
    WARN_MAPSF("Map file not found: %s", path);
    pollResume();
    return refused("file not found");
  }

  File f = VFS::openGuarded(path, "r", currentAuthContext());
  if (!f) {
    ERROR_MAPSF("Failed to open map file: %s", path);
    pollResume();
    return refused("file cannot be opened");
  }
  
  size_t fileSize = f.size();
  if (fileSize < sizeof(HwMapHeader)) {
    ERROR_MAPSF("Map file too small: %zu bytes", fileSize);
    f.close();
    pollResume();
    return refused("file is too small to be a map");
  }
  
  // Read header first
  HwMapHeader header;
  if (f.read((uint8_t*)&header, sizeof(header)) != sizeof(header)) {
    ERROR_MAPSF("Failed to read map header");
    f.close();
    pollResume();
    return refused("file header could not be read");
  }
  
  // Validate magic
  if (memcmp(header.magic, "HWMP", 4) != 0) {
    ERROR_MAPSF("Invalid map magic: %.4s", header.magic);
    f.close();
    pollResume();
    return refused("not a map file");
  }
  
  // Validate version (v6 only)
  if (header.version != 6) {
    ERROR_MAPSF("Unsupported map version: %u (need v6)", header.version);
    f.close();
    pollResume();
    return refused("unsupported map version (need v6)");
  }

  // Bounds (stored as lat/lon * 10^7) must be real coordinates and span at least
  // one unit per tile, so tile width and height are never 0: the viewer and the
  // position update divide by them.
  {
    const int32_t minLat = header.minLat / 10, maxLat = header.maxLat / 10;
    const int32_t minLon = header.minLon / 10, maxLon = header.maxLon / 10;
    const int32_t grid = HWMAP_GET_TILE_GRID_SIZE(header.flags);
    const bool inRange = minLat >= -90000000 && maxLat <= 90000000 &&
                         minLon >= -180000000 && maxLon <= 180000000;
    if (!inRange || maxLat - minLat < grid || maxLon - minLon < grid) {
      ERROR_MAPSF("Invalid map bounds: lat %ld..%ld lon %ld..%ld (grid %ld)", (long)minLat,
                  (long)maxLat, (long)minLon, (long)maxLon, (long)grid);
      f.close();
      pollResume();
      return refused("the map's bounds are not valid");
    }
  }

  // The file is a map this firmware reads. Only now give up the loaded map,
  // so a wrong path or a foreign file leaves it in place.
  unloadMap();
  
  // Store basic info (cache allocated after tile directory is parsed)
  _currentMap.valid = true;
  memcpy(&_currentMap.header, &header, sizeof(header));
  
  // Normalize bounds: map tool writes lat/lon * 10^7 (deci-microdegrees)
  // but all device code expects lat/lon * 10^6 (microdegrees)
  _currentMap.header.minLat /= 10;
  _currentMap.header.minLon /= 10;
  _currentMap.header.maxLat /= 10;
  _currentMap.header.maxLon /= 10;
  
  _currentMap.fileSize = fileSize;
  _currentMap.cachePool = nullptr;
  _currentMap.cachePoolSize = 0;
  memset(_currentMap.tiers, 0, sizeof(_currentMap.tiers));
  _currentMap.numTiers = 0;
  _currentMap.numSlots = 0;
  _currentMap.accessSeq = 0;
  _currentMap.slots = nullptr;
  _currentMap.cacheHits = 0;
  _currentMap.cacheMisses = 0;
  _currentMap.tilesDropped = 0;
  _currentMap.names = nullptr;
  _currentMap.nameCount = 0;
  _currentMap.tileDir = nullptr;
  _currentMap.tileCount = 0;
  
  // Extract tiling parameters from flags
  _currentMap.tileGridSize = HWMAP_GET_TILE_GRID_SIZE(header.flags);
  _currentMap.haloPct = HWMAP_GET_HALO_PCT(header.flags);
  _currentMap.quantBits = HWMAP_GET_QUANT_BITS(header.flags);
  // Points are stored as uint16, so more than 16 bits cannot be meant.
  if (_currentMap.quantBits > 16) _currentMap.quantBits = 16;
  _currentMap.tileCount = _currentMap.tileGridSize * _currentMap.tileGridSize;
  
  // Precompute tile geometry for dequantization (use normalized bounds)
  int32_t mapWidth = _currentMap.header.maxLon - _currentMap.header.minLon;
  int32_t mapHeight = _currentMap.header.maxLat - _currentMap.header.minLat;
  _currentMap.tileW = mapWidth / _currentMap.tileGridSize;
  _currentMap.tileH = mapHeight / _currentMap.tileGridSize;
  _currentMap.haloW = (int32_t)(_currentMap.tileW * _currentMap.haloPct);
  _currentMap.haloH = (int32_t)(_currentMap.tileH * _currentMap.haloPct);
  
  // Store path for later reads
  strncpy(_currentMap.filepath, path, sizeof(_currentMap.filepath) - 1);
  _currentMap.filepath[sizeof(_currentMap.filepath) - 1] = '\0';
  
  // Extract filename from path
  const char* fname = strrchr(path, '/');
  if (fname) fname++; else fname = path;
  strncpy(_currentMap.filename, fname, sizeof(_currentMap.filename) - 1);
  _currentMap.filename[sizeof(_currentMap.filename) - 1] = '\0';
  
  INFO_MAPSF("Loading map v%u: %s (%zu bytes, %u features, %ux%u tiles)", 
               header.version, _currentMap.filename, fileSize, header.featureCount,
               _currentMap.tileGridSize, _currentMap.tileGridSize);
  
  // === PARSE NAME TABLE (small, keep in RAM) ===
  size_t nameTableEnd = sizeof(HwMapHeader);
  bool nameTableScanOk = true;
  if (header.nameCount > 0) {
    f.seek(sizeof(HwMapHeader));
    for (uint16_t i = 0; i < header.nameCount; i++) {
      int c = f.read();
      if (c < 0) {
        nameTableScanOk = false;
        break;
      }
      uint8_t strLen = (uint8_t)c;
      size_t nextPos = (size_t)f.position() + (size_t)strLen;
      if (!f.seek(nextPos)) {
        nameTableScanOk = false;
        break;
      }
    }
    if (nameTableScanOk) {
      nameTableEnd = (size_t)f.position();
    } else {
      ERROR_MAPSF("Failed to scan name table");
      f.close();
      pollResume();
      unloadMap();
      return refused("the name table could not be read");
    }
  }
  if (header.nameCount > 0) {
    // A longer table keeps its first MAX_MAP_NAMES names; a feature that
    // points past them is drawn unnamed.
    const uint16_t namesToLoad =
        (header.nameCount <= MAX_MAP_NAMES) ? header.nameCount : (uint16_t)MAX_MAP_NAMES;
    if (namesToLoad < header.nameCount) {
      WARN_MAPSF("Map has %u names, keeping the first %u",
                 (unsigned)header.nameCount, (unsigned)namesToLoad);
    }
    MapNameEntry* names = (MapNameEntry*)ps_alloc(sizeof(MapNameEntry) * namesToLoad,
                                                  AllocPref::RequirePsram, "maps.names");
    if (!names) {
      WARN_MAPSF("No memory for %u map names, loading without names", (unsigned)namesToLoad);
    } else {
      f.seek(sizeof(HwMapHeader));
      uint16_t parsed = 0;
      for (uint16_t i = 0; i < namesToLoad; i++) {
        int c = f.read();
        if (c < 0) break;
        uint8_t strLen = (uint8_t)c;
        size_t copyLen = (strLen < sizeof(names[parsed].name) - 1) ? strLen : sizeof(names[parsed].name) - 1;
        size_t got = (copyLen > 0) ? f.read((uint8_t*)names[parsed].name, copyLen) : 0;
        if (got != copyLen) break;
        names[parsed].name[copyLen] = '\0';
        if (strLen > copyLen) {
          size_t skipPos = (size_t)f.position() + (size_t)(strLen - copyLen);
          if (!f.seek(skipPos)) break;
        }
        parsed++;
      }
      _currentMap.names = names;
      _currentMap.nameCount = parsed;
      INFO_MAPSF("Parsed %u names", parsed);
    }
  }
  
  // === PARSE TILE DIRECTORY (small, keep in RAM) ===
  if (_currentMap.tileCount == 0) {
    ERROR_MAPSF("Tile count is 0 (gridSize=%u, flags=0x%04X)", _currentMap.tileGridSize, header.flags);
  } else if (_currentMap.tileCount > HWMAP_MAX_TILES) {
    ERROR_MAPSF("Tile count %u exceeds max %u (gridSize=%u)", _currentMap.tileCount, HWMAP_MAX_TILES, _currentMap.tileGridSize);
  }
  if (_currentMap.tileCount > 0 && _currentMap.tileCount <= HWMAP_MAX_TILES) {
    size_t tileDirSize = sizeof(HwMapTileDirEntry) * _currentMap.tileCount;
    HwMapTileDirEntry* tileDir = (HwMapTileDirEntry*)ps_alloc(tileDirSize,
                                                              AllocPref::RequirePsram,
                                                              "maps.tiledir");
    
    if (tileDir) {
      f.seek(nameTableEnd);
      size_t readBytes = f.read((uint8_t*)tileDir, tileDirSize);
      if (readBytes == tileDirSize) {
        _currentMap.tileDir = tileDir;
        INFO_MAPSF("Tile directory: %u tiles, first at offset %u", 
                      _currentMap.tileCount, tileDir[0].offset);
        // Detailed tile stats for debugging
        int nonEmpty = 0;
        for (uint16_t i = 0; i < _currentMap.tileCount; i++) {
          if (tileDir[i].payloadSize > 0) nonEmpty++;
        }
        DEBUG_MAPS_LOADINGF("[MAPS] tileDir: %u total, %d non-empty, tileW=%ld tileH=%ld haloW=%ld haloH=%ld",
                            _currentMap.tileCount, nonEmpty,
                            (long)_currentMap.tileW, (long)_currentMap.tileH,
                            (long)_currentMap.haloW, (long)_currentMap.haloH);
      } else {
        free(tileDir);
        ERROR_MAPSF("Failed to read tile directory");
      }
    }
  }
  // Nothing can be drawn without the directory, so the load fails as a whole.
  if (!_currentMap.tileDir) {
    ERROR_MAPSF("Tile directory not loaded (%u tiles)", (unsigned)_currentMap.tileCount);
    f.close();
    pollResume();
    unloadMap();
    return refused("the tile directory could not be loaded");
  }
  
  // Keep file open as persistent handle (closed in unloadMap)
  _currentMap.mapFile = f;
  
  // === ALLOCATE MULTI-TIER SLAB CACHE ===
  // Scan tile directory: find max payload and build size histogram for tier config
  uint32_t maxPayload = 0;
  uint32_t totalPayload = 0;
  uint16_t nonEmptyTiles = 0;
  // Histogram: count tiles per 4KB-aligned bucket (0=0-4KB, 1=4-8KB, ...)
  const int kHistBuckets = 8;
  uint16_t histogram[kHistBuckets] = {0};
  if (_currentMap.tileDir) {
    for (uint16_t i = 0; i < _currentMap.tileCount; i++) {
      uint32_t ps = _currentMap.tileDir[i].payloadSize;
      if (ps > 0) {
        nonEmptyTiles++;
        totalPayload += ps;
        if (ps > maxPayload) maxPayload = ps;
        int bucket = (ps - 1) / 4096;
        if (bucket >= kHistBuckets) bucket = kHistBuckets - 1;
        histogram[bucket]++;
      }
    }
  }

  // Determine tier configuration from histogram
  // Each populated bucket range becomes a tier; sparse buckets merge upward
  // Tier slot sizes are 4KB-aligned: 4KB, 8KB, 12KB, 16KB, ...
  struct TierSpec { uint32_t slotSize; uint16_t tileCount; };
  TierSpec tierSpecs[MAP_CACHE_MAX_TIERS];
  uint8_t numTiers = 0;

  uint32_t maxSlotSize = (maxPayload + 4095) & ~4095u;
  if (maxSlotSize < MAP_CACHE_MIN_SLOT) maxSlotSize = MAP_CACHE_MIN_SLOT;

  // Merge threshold: buckets with fewer than 5% of tiles merge into next tier
  uint16_t mergeThreshold = nonEmptyTiles / 20;
  if (mergeThreshold < 2) mergeThreshold = 2;

  uint16_t pendingCount = 0;
  for (int b = 0; b < kHistBuckets; b++) {
    pendingCount += histogram[b];
    if (pendingCount == 0) continue;

    uint32_t tierSlotSize = ((uint32_t)(b + 1)) * 4096;
    if (tierSlotSize < MAP_CACHE_MIN_SLOT) tierSlotSize = MAP_CACHE_MIN_SLOT;

    // Check if this is the last populated bucket or we have enough tiles for a tier
    bool isLastPopulated = true;
    for (int nb = b + 1; nb < kHistBuckets; nb++) {
      if (histogram[nb] > 0) { isLastPopulated = false; break; }
    }

    bool shouldFlush = isLastPopulated || pendingCount >= mergeThreshold ||
                       numTiers == MAP_CACHE_MAX_TIERS - 1;

    if (shouldFlush && numTiers < MAP_CACHE_MAX_TIERS) {
      // This is the last tier we'll create - either the final populated
      // bucket, or we've hit the tier-count cap (only one tier slot left). It
      // must hold the largest tile in the map (nothing bigger gets its own
      // tier), and be credited with every still-unassigned tile so the pool
      // split gives it enough slots. The old code only bumped on
      // isLastPopulated, so when a map spanned more than MAP_CACHE_MAX_TIERS
      // size buckets the biggest tiles had no tier and were dropped every frame.
      bool isFinalTier = isLastPopulated || numTiers == MAP_CACHE_MAX_TIERS - 1;
      if (isFinalTier) {
        if (tierSlotSize < maxSlotSize) tierSlotSize = maxSlotSize;
        // Fold in tiles from any larger buckets - they get no tier of their own
        // and will land in this (now largest) tier at load time.
        for (int nb = b + 1; nb < kHistBuckets; nb++) pendingCount += histogram[nb];
      }
      tierSpecs[numTiers].slotSize = tierSlotSize;
      tierSpecs[numTiers].tileCount = pendingCount;
      numTiers++;
      pendingCount = 0;
    }
  }

  // Fallback: if no tiers created (no tiles), make one default tier
  if (numTiers == 0) {
    tierSpecs[0].slotSize = MAP_CACHE_MIN_SLOT;
    tierSpecs[0].tileCount = 1;
    numTiers = 1;
  }

  // Allocate pool — size driven by gSettings.mapCacheSizeKb (default 1280 KB).
  // Halves on alloc failure so the cache still comes up on tight PSRAM.
  size_t poolSize = (size_t)gSettings.mapCacheSizeKb * 1024;
  if (poolSize < 64 * 1024) poolSize = 64 * 1024;          // sanity floor
  if (poolSize > 8 * 1024 * 1024) poolSize = 8 * 1024 * 1024; // sanity cap
  uint8_t* pool = nullptr;
  // The pool must hold one slot of every tier; a smaller one is refused.
  uint64_t minPool = 0;
  for (uint8_t t = 0; t < numTiers; t++) minPool += tierSpecs[t].slotSize;
  while (poolSize >= minPool && !pool) {
    pool = (uint8_t*)ps_alloc(poolSize, AllocPref::RequirePsram, "maps.tilecache.pool");
    if (!pool) {
      poolSize /= 2;
    }
  }
  if (!pool) {
    ERROR_MAPSF("Failed to allocate tile cache pool in PSRAM");
    pollResume();
    unloadMap();
    return refused("not enough memory for the tile cache");
  }

  // Distribute pool budget proportionally to each tier's weighted need
  uint64_t totalWeighted = 0;
  for (uint8_t t = 0; t < numTiers; t++) {
    totalWeighted += (uint64_t)tierSpecs[t].tileCount * tierSpecs[t].slotSize;
  }
  if (totalWeighted == 0) totalWeighted = 1;

  // Assign slot counts per tier, ensuring at least 1 slot each
  size_t poolRemaining = poolSize;
  uint16_t totalSlots = 0;
  CacheTier tiers[MAP_CACHE_MAX_TIERS];

  for (uint8_t t = 0; t < numTiers; t++) {
    // Hold back one slot (bytes and slot index) for every later tier, so the
    // one-slot minimum below always fits in what is left of the pool.
    size_t reserveAfter = 0;
    for (uint8_t n = t + 1; n < numTiers; n++) reserveAfter += tierSpecs[n].slotSize;
    uint16_t slotsAfter = (uint16_t)(numTiers - 1 - t);
    uint64_t tierWeight = (uint64_t)tierSpecs[t].tileCount * tierSpecs[t].slotSize;
    size_t tierBytes = (size_t)((tierWeight * poolSize) / totalWeighted);
    // Don't exceed remaining pool
    if (tierBytes > poolRemaining - reserveAfter) tierBytes = poolRemaining - reserveAfter;
    uint16_t slotCount = (uint16_t)(tierBytes / tierSpecs[t].slotSize);
    if (slotCount == 0) slotCount = 1;
    // Cap total slots
    if (totalSlots + slotCount + slotsAfter > MAP_CACHE_MAX_SLOTS) {
      slotCount = MAP_CACHE_MAX_SLOTS - totalSlots - slotsAfter;
    }
    tiers[t].slotSize = tierSpecs[t].slotSize;
    tiers[t].slotCount = slotCount;
    tiers[t].firstSlotIndex = totalSlots;
    tiers[t].poolOffset = poolSize - poolRemaining;

    size_t tierUsed = (size_t)slotCount * tierSpecs[t].slotSize;
    poolRemaining -= tierUsed;
    totalSlots += slotCount;
  }

  // If there's leftover pool space, give extra slots to the smallest tier
  if (poolRemaining >= tiers[0].slotSize && totalSlots < MAP_CACHE_MAX_SLOTS) {
    uint16_t extraSlots = (uint16_t)(poolRemaining / tiers[0].slotSize);
    if (totalSlots + extraSlots > MAP_CACHE_MAX_SLOTS) {
      extraSlots = MAP_CACHE_MAX_SLOTS - totalSlots;
    }
    if (extraSlots > 0) {
      // Shift all tiers after tier 0 to make room
      size_t extraBytes = (size_t)extraSlots * tiers[0].slotSize;
      for (uint8_t t = 1; t < numTiers; t++) {
        tiers[t].firstSlotIndex += extraSlots;
        tiers[t].poolOffset += extraBytes;
      }
      tiers[0].slotCount += extraSlots;
      totalSlots += extraSlots;
    }
  }

  // Allocate slot metadata array
  TileCacheSlot* slots = (TileCacheSlot*)ps_alloc(sizeof(TileCacheSlot) * totalSlots,
                                                  AllocPref::RequirePsram, "maps.tilecache.slots");
  if (!slots) {
    free(pool);
    ERROR_MAPSF("Failed to allocate %u tile cache slot entries", totalSlots);
    pollResume();
    unloadMap();
    return refused("not enough memory for the tile cache");
  }
  // Initialize all slots as empty, with correct tier assignment
  for (uint8_t t = 0; t < numTiers; t++) {
    for (uint16_t i = tiers[t].firstSlotIndex;
         i < tiers[t].firstSlotIndex + tiers[t].slotCount; i++) {
      slots[i].tileIdx = -1;
      slots[i].dataSize = 0;
      slots[i].lastAccessSeq = 0;
      slots[i].tierIdx = t;
    }
  }

  _currentMap.cachePool = pool;
  _currentMap.cachePoolSize = poolSize;
  memcpy(_currentMap.tiers, tiers, sizeof(tiers));
  _currentMap.numTiers = numTiers;
  _currentMap.numSlots = totalSlots;
  _currentMap.accessSeq = 0;
  _currentMap.slots = slots;
  _currentMap.cacheHits = 0;
  _currentMap.cacheMisses = 0;
  _currentMap.tilesDropped = 0;

  uint32_t avgPayload = nonEmptyTiles ? (totalPayload / nonEmptyTiles) : 0;
  INFO_MAPSF("Tile cache: %uKB pool, %u tiers, %u total slots | tiles: %u non-empty, avg %uB, max %uB",
                (unsigned)(poolSize / 1024), numTiers, totalSlots,
                nonEmptyTiles, avgPayload, maxPayload);
  for (uint8_t t = 0; t < numTiers; t++) {
    INFO_MAPSF("  Tier %u: %uKB slots x %u = %uKB (offset %u, slots %u-%u)",
                  t, (unsigned)(tiers[t].slotSize / 1024), tiers[t].slotCount,
                  (unsigned)(tiers[t].slotSize * tiers[t].slotCount / 1024),
                  (unsigned)tiers[t].poolOffset,
                  tiers[t].firstSlotIndex,
                  tiers[t].firstSlotIndex + tiers[t].slotCount - 1);
  }

  // === PRE-WARM CACHE: load all tiles that fit into slots at load time ===
  if (_currentMap.mapFile && _currentMap.tileDir && nonEmptyTiles <= totalSlots) {
    // Track next-available slot per tier for sequential pre-warm filling
    uint16_t nextSlot[MAP_CACHE_MAX_TIERS];
    for (uint8_t t = 0; t < numTiers; t++) {
      nextSlot[t] = tiers[t].firstSlotIndex;
    }
    uint16_t preloaded = 0;
    uint32_t preloadStart = millis();
    for (uint16_t i = 0; i < _currentMap.tileCount; i++) {
      uint32_t ps = _currentMap.tileDir[i].payloadSize;
      if (ps == 0) continue;
      // Find smallest tier that fits this tile
      int t = 0;
      while (t < numTiers && tiers[t].slotSize < ps) t++;
      // Overflow upward if ideal tier is full
      while (t < numTiers && nextSlot[t] >= tiers[t].firstSlotIndex + tiers[t].slotCount) t++;
      if (t >= numTiers) {
        DEBUG_MAPS_LOADINGF("[MAPS] prewarm: tile %u payload %u, no tier/slot available, skipping", i, ps);
        continue;
      }
      uint16_t si = nextSlot[t]++;
      uint8_t* slotData = pool + tiers[t].poolOffset +
                           (size_t)(si - tiers[t].firstSlotIndex) * tiers[t].slotSize;
      _currentMap.mapFile.seek(_currentMap.tileDir[i].offset);
      size_t got = _currentMap.mapFile.read(slotData, ps);
      if (got == ps) {
        slots[si].tileIdx = (int16_t)i;
        slots[si].dataSize = ps;
        slots[si].lastAccessSeq = ++_currentMap.accessSeq;
        preloaded++;
      }
    }
    INFO_MAPSF("Cache pre-warmed: %u tiles loaded in %lums (zero runtime misses expected)",
                  preloaded, (unsigned long)(millis() - preloadStart));
  } else if (nonEmptyTiles > totalSlots) {
    INFO_MAPSF("Map too large for full pre-warm: %u tiles > %u slots (LRU will handle misses)",
                  nonEmptyTiles, totalSlots);
  }
  
  // Invalidate location context since map changed
  LocationContextManager::invalidate();
  
  // Load waypoints for this map
  WaypointManager::loadWaypoints();
  
  // Resume sensor polling
  pollResume();
  
  return true;
}

void MapCore::unloadMap() {
  // Take the map lock BEFORE the FS lock (global order: map -> FS) so we can't
  // free cachePool/slots/tileDir while a render is mid-parse holding pointers
  // into them. Reentrant: no-op when called from loadMapFile (already holds it).
  MapCacheGuard mapGuard("MapCore.unloadMap");
  FsLockGuard fsGuard("MapCore.unloadMap");

  // Log cache stats before freeing
  if (_currentMap.valid && (_currentMap.cacheHits > 0 || _currentMap.cacheMisses > 0)) {
    uint32_t total = _currentMap.cacheHits + _currentMap.cacheMisses;
    INFO_MAPSF("Tile cache stats: %u hits, %u misses (%.1f%% hit rate), %u slots, %u dropped",
                  _currentMap.cacheHits, _currentMap.cacheMisses,
                  total > 0 ? (100.0f * _currentMap.cacheHits / total) : 0.0f,
                  _currentMap.numSlots, _currentMap.tilesDropped);
  }
  
  // Close persistent file handle
  if (_currentMap.mapFile) {
    _currentMap.mapFile.close();
  }
  
  // Free multi-slot cache
  if (_currentMap.slots) {
    free(_currentMap.slots);
    _currentMap.slots = nullptr;
  }
  if (_currentMap.cachePool) {
    free(_currentMap.cachePool);
    _currentMap.cachePool = nullptr;
  }
  _currentMap.cachePoolSize = 0;
  memset(_currentMap.tiers, 0, sizeof(_currentMap.tiers));
  _currentMap.numTiers = 0;
  _currentMap.numSlots = 0;
  _currentMap.accessSeq = 0;
  _currentMap.cacheHits = 0;
  _currentMap.cacheMisses = 0;
  _currentMap.tilesDropped = 0;
  
  if (_currentMap.names) {
    free(_currentMap.names);
    _currentMap.names = nullptr;
  }
  // Free tile directory
  if (_currentMap.tileDir) {
    free(_currentMap.tileDir);
    _currentMap.tileDir = nullptr;
  }
  _currentMap.tileCount = 0;
  _currentMap.tileGridSize = 0;
  
  _currentMap.valid = false;
  _currentMap.fileSize = 0;
  _currentMap.filename[0] = '\0';
  _currentMap.filepath[0] = '\0';
  _currentMap.nameCount = 0;
  
  // Invalidate context when map unloaded
  LocationContextManager::invalidate();
}

const char* MapCore::getName(uint16_t index) {
  if (!_currentMap.valid || !_currentMap.names || index >= _currentMap.nameCount) {
    return nullptr;
  }
  return _currentMap.names[index].name;
}

// Helper: compute data pointer for a slot using tier-aware offsets
static inline uint8_t* slotDataPtr(const LoadedMap& map, uint16_t slotIdx) {
  const CacheTier& tier = map.tiers[map.slots[slotIdx].tierIdx];
  return map.cachePool + tier.poolOffset +
         (size_t)(slotIdx - tier.firstSlotIndex) * tier.slotSize;
}

// Helper: Load tile data via multi-tier slab cache
// Returns pointer to tile data in cache slot, or nullptr on error
// Caller MUST hold gMapCacheMutex across BOTH this call and its use of the
// returned pointer (it points into the shared LRU pool a concurrent miss could
// evict). The guard here is reentrant, so it's a no-op when called from
// renderMap/updateContext (which already hold it) and a real lock only if some
// future caller forgets — but such a caller would still be unsafe once it
// parses the returned bytes outside the lock, so hold it at the call site.
const uint8_t* MapCore::loadTileData(uint16_t tileIdx, size_t* outSize) {
  MapCacheGuard mapGuard("MapCore.loadTileData");
  if (!_currentMap.valid || !_currentMap.tileDir || tileIdx >= _currentMap.tileCount) {
    return nullptr;
  }

  HwMapTileDirEntry& tile = _currentMap.tileDir[tileIdx];
  if (tile.payloadSize == 0) {
    if (outSize) *outSize = 0;
    return nullptr;
  }

  if (!_currentMap.cachePool || !_currentMap.slots || _currentMap.numSlots == 0) {
    DEBUG_MAPS_RENDERINGF("[MAPS] loadTileData: cache not initialized!");
    return nullptr;
  }

  // === CACHE LOOKUP: search slots for this tile ===
  for (uint16_t i = 0; i < _currentMap.numSlots; i++) {
    if (_currentMap.slots[i].tileIdx == (int16_t)tileIdx) {
      // Cache hit - update LRU counter and return
      _currentMap.slots[i].lastAccessSeq = ++_currentMap.accessSeq;
      _currentMap.cacheHits++;
      if (outSize) *outSize = _currentMap.slots[i].dataSize;
      return slotDataPtr(_currentMap, i);
    }
  }

  // === CACHE MISS ===
  _currentMap.cacheMisses++;

  uint32_t payloadSize = tile.payloadSize;

  // Find the ideal tier: smallest tier whose slotSize >= payloadSize
  int idealTier = -1;
  for (uint8_t t = 0; t < _currentMap.numTiers; t++) {
    if (_currentMap.tiers[t].slotSize >= payloadSize) {
      idealTier = t;
      break;
    }
  }
  if (idealTier < 0) {
    // Tile too large for any tier — drop it
    _currentMap.tilesDropped++;
    DEBUG_MAPS_RENDERINGF("[TILE_CACHE] DROP tile=%u payload=%uB > max tier %uB",
                          tileIdx, payloadSize, _currentMap.tiers[_currentMap.numTiers - 1].slotSize);
    return nullptr;
  }

  // Search ideal tier for an empty slot
  int16_t targetSlot = -1;
  uint32_t oldestSeq = UINT32_MAX;
  int16_t lruSlot = -1;
  {
    const CacheTier& tier = _currentMap.tiers[idealTier];
    uint16_t end = tier.firstSlotIndex + tier.slotCount;
    for (uint16_t i = tier.firstSlotIndex; i < end; i++) {
      if (_currentMap.slots[i].tileIdx == -1) {
        targetSlot = i;
        break;
      }
      if (_currentMap.slots[i].lastAccessSeq < oldestSeq) {
        oldestSeq = _currentMap.slots[i].lastAccessSeq;
        lruSlot = i;
      }
    }
  }

  // Overflow upward: try larger tiers for an empty slot
  if (targetSlot < 0) {
    for (int t = idealTier + 1; t < _currentMap.numTiers && targetSlot < 0; t++) {
      const CacheTier& tier = _currentMap.tiers[t];
      uint16_t end = tier.firstSlotIndex + tier.slotCount;
      for (uint16_t i = tier.firstSlotIndex; i < end; i++) {
        if (_currentMap.slots[i].tileIdx == -1) {
          targetSlot = i;
          break;
        }
      }
    }
  }

  // If no empty slot found anywhere, evict LRU from the ideal tier
  if (targetSlot < 0) {
    targetSlot = (lruSlot >= 0) ? lruSlot : _currentMap.tiers[idealTier].firstSlotIndex;
  }

  DEBUG_MAPS_PERFF("[TILE_CACHE] miss tile=%u slot=%d payload=%uB %s (hits=%u misses=%u seq=%u)",
                   tileIdx, targetSlot, tile.payloadSize,
                   _currentMap.slots[targetSlot].tileIdx == -1 ? "empty" : "evict",
                   _currentMap.cacheHits, _currentMap.cacheMisses, _currentMap.accessSeq);

  // Read tile data from file into the target slot
  uint8_t* slotData = slotDataPtr(_currentMap, (uint16_t)targetSlot);

  {
    FsLockGuard fsGuard("MapCore.loadTileData");
    bool usedPersistent = false;
    size_t bytesRead = 0;

    // Prefer persistent handle (no open/close overhead)
    if (_currentMap.mapFile) {
      _currentMap.mapFile.seek(tile.offset);
      bytesRead = _currentMap.mapFile.read(slotData, payloadSize);
      usedPersistent = true;
    } else {
      // Fallback: open/close per miss
      File f = VFS::openGuarded(_currentMap.filepath, "r", currentAuthContext());
      if (!f) {
        DEBUG_MAPS_RENDERINGF("[MAPS] loadTileData: failed to open '%s'", _currentMap.filepath);
        return nullptr;
      }
      f.seek(tile.offset);
      bytesRead = f.read(slotData, payloadSize);
      f.close();
    }

    if (bytesRead != payloadSize) {
      DEBUG_MAPS_RENDERINGF("[MAPS] loadTileData: short read tile %u: got %zu, expected %u (persistent=%d)",
                            tileIdx, bytesRead, payloadSize, usedPersistent);
      if (bytesRead == 0) { return nullptr; }
      payloadSize = bytesRead;
    }
  }

  // Update slot metadata (keep the tierIdx of the slot we landed in, not idealTier)
  _currentMap.slots[targetSlot].tileIdx = (int16_t)tileIdx;
  _currentMap.slots[targetSlot].dataSize = payloadSize;
  _currentMap.slots[targetSlot].lastAccessSeq = ++_currentMap.accessSeq;

  if (outSize) *outSize = payloadSize;
  return slotData;
}

int MapCore::searchNamesByPrefix(const char* prefix, const char** results, int maxResults) {
  if (!_currentMap.valid || !_currentMap.names || !results || maxResults <= 0) {
    return 0;
  }
  
  if (!prefix || prefix[0] == '\0') {
    // No prefix - return first N names
    int count = min((int)_currentMap.nameCount, maxResults);
    for (int i = 0; i < count; i++) {
      results[i] = _currentMap.names[i].name;
    }
    return count;
  }
  
  int prefixLen = strlen(prefix);
  int count = 0;
  
  // Case-insensitive prefix search
  for (int i = 0; i < _currentMap.nameCount && count < maxResults; i++) {
    const char* name = _currentMap.names[i].name;
    if (name && strncasecmp(name, prefix, prefixLen) == 0) {
      results[count++] = name;
    }
  }
  
  return count;
}

bool MapCore::isPositionInMap(float lat, float lon) {
  if (!_currentMap.valid) return false;
  
  int32_t latMicro = (int32_t)(lat * 1000000);
  int32_t lonMicro = (int32_t)(lon * 1000000);
  
  return (latMicro >= _currentMap.header.minLat &&
          latMicro <= _currentMap.header.maxLat &&
          lonMicro >= _currentMap.header.minLon &&
          lonMicro <= _currentMap.header.maxLon);
}

int MapCore::getAvailableMaps(char maps[][96], int maxMaps, bool* more) {
  int count = 0;
  if (more) *more = false;

  FsLockGuard fsGuard("MapCore.getAvailableMaps");
  
  if (!VFS::existsGuarded("/maps", currentAuthContext())) {
    return 0;
  }

  File dir = VFS::openGuarded("/maps", "r", currentAuthContext());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return 0;
  }
  
  File entry = dir.openNextFile();
  // With `more`, the scan goes on past a full list until one further map is found.
  while (entry && (count < maxMaps || (more && !*more))) {
    if (entry.isDirectory()) {
      String dirName = String(entry.name());
      if (dirName.startsWith("/maps/")) dirName = dirName.substring(6);
      if (dirName.startsWith("/")) dirName = dirName.substring(1);
      if (dirName.length() > 0 && dirName.indexOf('/') == -1) {
        char subPathBuf[64];
        snprintf(subPathBuf, sizeof(subPathBuf), "/maps/%s", dirName.c_str());
        String subPath = subPathBuf;
        File sub = VFS::openGuarded(subPath, "r", currentAuthContext());
        if (sub && sub.isDirectory()) {
          String preferred = dirName + ".hwmap";
          String found = "";
          File f = sub.openNextFile();
          while (f) {
            if (!f.isDirectory()) {
              String fn = String(f.name());
              String prefix = subPath + "/";
              if (fn.startsWith(prefix)) fn = fn.substring(prefix.length());
              if (fn.indexOf('/') == -1) {
                if (fn.length() > 6 && fn.substring(fn.length() - 6).equalsIgnoreCase(".hwmap")) {
                  if (fn == preferred) { found = fn; break; }
                  if (found.length() == 0) found = fn;
                }
              }
            }
            f = sub.openNextFile();
          }
          sub.close();
          if (found.length() > 0 && count >= maxMaps) {
            if (more) *more = true;
          } else if (found.length() > 0) {
            String rel = dirName + "/" + found;
            strncpy(maps[count], rel.c_str(), 95);
            maps[count][95] = '\0';
            count++;
          }
        } else {
          if (sub) sub.close();
        }
      }
    }
    entry = dir.openNextFile();
  }
  dir.close();
  
  return count;
}

// =============================================================================
// MapCore - Display-Agnostic Rendering
// =============================================================================

void MapCore::geoToScreen(int32_t lat, int32_t lon,
                          int32_t centerLat, int32_t centerLon,
                          int32_t scaleX, int32_t scaleY,
                          int viewWidth, int viewHeight,
                          int16_t& screenX, int16_t& screenY) {
  // Center of viewport
  const int16_t cx = viewWidth / 2;
  const int16_t cy = viewHeight / 2;
  
  // Delta from center in microdegrees
  int32_t dLon = lon - centerLon;
  int32_t dLat = lat - centerLat;
  
  // Convert to screen pixels (scaleX/Y = microdegrees per pixel)
  float x = (float)dLon / (float)scaleX;
  float y = -(float)dLat / (float)scaleY;  // Y is inverted (north = up)
  
  // Apply rotation around center if rotation is set
  if (gMapRotation != 0.0f) {
    float rad = gMapRotation * PI / 180.0f;
    float cosR = cosf(rad);
    float sinR = sinf(rad);
    float rx = x * cosR - y * sinR;
    float ry = x * sinR + y * cosR;
    x = rx;
    y = ry;
  }
  
  // Clamp before casting to int16_t to prevent overflow-wrap producing false on-screen coords
  screenX = cx + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, x));
  screenY = cy + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, y));
}

// Thread-safe renderMap: all mutable state comes from params, no global reads.
// Held for the WHOLE render, not just cache bookkeeping: loadTileData hands
// back pointers into the shared LRU pool that the loop below parses, so a
// concurrent render (OLED task vs G2 map page) or unloadMap must not evict/free
// those tiles mid-parse. See MapCacheGuard.
void MapCore::renderMap(MapRenderer* renderer, float centerLat, float centerLon,
                        const MapRenderParams& params) {
  MapCacheGuard mapGuard("MapCore.renderMap");
  if (!_currentMap.valid || !renderer || !_currentMap.tileDir) {
    DEBUG_MAPS_RENDERINGF("[MAPS] renderMap early exit: valid=%d renderer=%p tileDir=%p",
                          _currentMap.valid, renderer, _currentMap.tileDir);
    return;
  }
  
  const float zoom = params.zoom;
  const float rotation = params.rotation;

  // Reset per-frame drop counter (overlay reads this after render)
  _currentMap.tilesDropped = 0;

  const uint32_t perfStart = millis();
  uint32_t perfTileIOus = 0;
  
  int viewWidth = renderer->getWidth();
  int viewHeight = renderer->getHeight();
  
  // Convert center to microdegrees
  int32_t centerLatMicro = (int32_t)(centerLat * 1000000);
  int32_t centerLonMicro = (int32_t)(centerLon * 1000000);
  
  // Calculate scale through the dependency-light viewport helper also used by
  // discrete panning. This prevents the visible span and pan distance from
  // drifting apart when projection constants or zoom clamping change.
  const hw1_map_viewport::Scale viewportScale =
      hw1_map_viewport::computeScale(viewWidth, zoom);
  int32_t scaleX = viewportScale.lonMicroPerPixel;
  int32_t scaleY = viewportScale.latMicroPerPixel;
  
  // Pre-compute values for fast coordinate transform (avoids per-point division + trig)
  const float invScaleX = 1.0f / (float)scaleX;
  const float invScaleY = 1.0f / (float)scaleY;
  const int16_t cx = viewWidth / 2;
  const int16_t cy = viewHeight / 2;
  const bool hasRotation = (rotation != 0.0f);
  float cosR = 1.0f, sinR = 0.0f;
  if (hasRotation) {
    float rad = rotation * (float)PI / 180.0f;
    cosR = cosf(rad);
    sinR = sinf(rad);
  }
  
  // Points carry the map's own number of bits (16 unless the header says less).
  const uint8_t quantBits = _currentMap.quantBits;
  const uint16_t qEdgeMax = (uint16_t)((1u << quantBits) - 1u);

  // Calculate visible tile range based on viewport. A rotated view covers the
  // bounding box of the turned screen, so its corners reach further out.
  int32_t viewHalfWidthPx = viewWidth / 2;
  int32_t viewHalfHeightPx = viewHeight / 2;
  if (hasRotation) {
    const float halfW = (float)viewHalfWidthPx;
    const float halfH = (float)viewHalfHeightPx;
    viewHalfWidthPx = (int32_t)ceilf(fabsf(cosR) * halfW + fabsf(sinR) * halfH);
    viewHalfHeightPx = (int32_t)ceilf(fabsf(sinR) * halfW + fabsf(cosR) * halfH);
  }
  int32_t viewHalfWidth = viewHalfWidthPx * scaleX;
  int32_t viewHalfHeight = viewHalfHeightPx * scaleY;
  int32_t viewMinLon = centerLonMicro - viewHalfWidth;
  int32_t viewMaxLon = centerLonMicro + viewHalfWidth;
  int32_t viewMinLat = centerLatMicro - viewHalfHeight;
  int32_t viewMaxLat = centerLatMicro + viewHalfHeight;
  
  // Determine which tiles intersect the viewport
  int minTileX = (viewMinLon - _currentMap.header.minLon) / _currentMap.tileW;
  int maxTileX = (viewMaxLon - _currentMap.header.minLon) / _currentMap.tileW;
  int minTileY = (viewMinLat - _currentMap.header.minLat) / _currentMap.tileH;
  int maxTileY = (viewMaxLat - _currentMap.header.minLat) / _currentMap.tileH;
  
  // Clamp to valid tile range
  int rawMinTX = minTileX, rawMaxTX = maxTileX, rawMinTY = minTileY, rawMaxTY = maxTileY;
  if (minTileX < 0) minTileX = 0;
  if (maxTileX >= _currentMap.tileGridSize) maxTileX = _currentMap.tileGridSize - 1;
  if (minTileY < 0) minTileY = 0;
  if (maxTileY >= _currentMap.tileGridSize) maxTileY = _currentMap.tileGridSize - 1;
  
  // If visible tiles > numSlots, increase tileStep to cap work (LRU can't hold all tiles at once).
  // When each tile is still several pixels wide, stride looks like a checkerboard — overridden below.
  int tileStep = 1;
  int numTilesX = maxTileX - minTileX + 1;
  int numTilesY = maxTileY - minTileY + 1;
  // Smaller axis of map tile in screen pixels (stride leaves gaps only when this is tiny)
  float pxPerTileX = (scaleX > 0) ? (float)_currentMap.tileW / (float)scaleX : 0.f;
  float pxPerTileY = (scaleY > 0) ? (float)_currentMap.tileH / (float)scaleY : 0.f;
  float minTilePx = (pxPerTileX < pxPerTileY) ? pxPerTileX : pxPerTileY;

  if (_currentMap.numSlots > 0) {
    while (((numTilesX + tileStep - 1) / tileStep) * ((numTilesY + tileStep - 1) / tileStep) > (int)_currentMap.numSlots && tileStep < 6) {
      tileStep++;
    }
  }
  // At 0.2x–0.3x zoom the viewport can exceed numSlots; stride=2 looks like a checkerboard because
  // each tile is still a few pixels wide. Prefer LRU thrashing over skipping tiles in that case.
  if (tileStep > 1 && minTilePx >= MAP_TILE_STRIDE_OK_BELOW_PX) {
    DEBUG_MAPS_RENDERINGF("[MAPS] render: stride=%d -> 1 (minTilePx=%.2f >= %.2f, avoid checkerboard)",
                          tileStep, minTilePx, MAP_TILE_STRIDE_OK_BELOW_PX);
    tileStep = 1;
  }

  DEBUG_MAPS_RENDERINGF("[MAPS] render: center=%.5f,%.5f zoom=%.2f scale=%ld,%ld grid=%d tiles=%d-%d/%d-%d (raw %d-%d/%d-%d) step=%d minTilePx=%.2f slots=%u",
                        centerLat, centerLon, zoom, (long)scaleX, (long)scaleY,
                        _currentMap.tileGridSize,
                        minTileX, maxTileX, minTileY, maxTileY,
                        rawMinTX, rawMaxTX, rawMinTY, rawMaxTY, tileStep, minTilePx,
                        (unsigned)_currentMap.numSlots);

  int totalFeatures = 0, totalDrawn = 0, tilesLoaded = 0, tilesEmpty = 0;

  // Actual tile iterations for this frame (stride reduces visits; numTilesX*Y does not).
  const int visTileX = (maxTileX >= minTileX) ? (maxTileX - minTileX) / tileStep + 1 : 0;
  const int visTileY = (maxTileY >= minTileY) ? (maxTileY - minTileY) / tileStep + 1 : 0;
  const int visibleTileVisits = visTileX * visTileY;

  // When we draw every visible tile but have fewer slots, LRU + flash reads can run long (e.g. OLED
  // mapRenderTask). Yield occasionally so WiFi/idle/watchdog peers aren't starved on that core.
  const bool cachePressure =
      _currentMap.numSlots > 0 && (numTilesX * numTilesY) > (int)_currentMap.numSlots;
  const bool heavyTileFrame =
      cachePressure || (visibleTileVisits >= MAP_RENDER_YIELD_MANY_VISITS);
  // More frequent yields when thrashing; moderate when many tiles even if slots "fit"; rare on tiny views.
  const unsigned tileYieldMask =
      cachePressure ? 7u : (visibleTileVisits >= MAP_RENDER_YIELD_MANY_VISITS ? 15u : 63u);
  uint32_t tileVisitCounter = 0;

  // Iterate through visible tiles (with stride to cap tile count within cache budget)
  for (int ty = minTileY; ty <= maxTileY; ty += tileStep) {
    for (int tx = minTileX; tx <= maxTileX; tx += tileStep) {
      if (heavyTileFrame && (++tileVisitCounter & tileYieldMask) == 0u) {
        taskYIELD();
      }
      uint16_t tileIdx = ty * _currentMap.tileGridSize + tx;
      if (tileIdx >= _currentMap.tileCount) continue;
      
      // Bail early if map was unloaded mid-render (async safety)
      if (!_currentMap.valid) return;
      
      HwMapTileDirEntry& tile = _currentMap.tileDir[tileIdx];
      if (tile.payloadSize == 0) { tilesEmpty++; continue; }
      
      // Calculate tile halo bounds for dequantization
      int32_t tileMinLon = _currentMap.header.minLon + tx * _currentMap.tileW - _currentMap.haloW;
      int32_t tileMaxLon = _currentMap.header.minLon + (tx + 1) * _currentMap.tileW + _currentMap.haloW;
      int32_t tileMinLat = _currentMap.header.minLat + ty * _currentMap.tileH - _currentMap.haloH;
      int32_t tileMaxLat = _currentMap.header.minLat + (ty + 1) * _currentMap.tileH + _currentMap.haloH;
      int32_t haloLonSpan = tileMaxLon - tileMinLon;
      int32_t haloLatSpan = tileMaxLat - tileMinLat;
      
      // Load tile data
      size_t tileDataSize;
      uint32_t tileIoStart = micros();
      const uint8_t* tileData = loadTileData(tileIdx, &tileDataSize);
      perfTileIOus += (uint32_t)(micros() - tileIoStart);
      if (!tileData || tileDataSize == 0) {
        DEBUG_MAPS_RENDERINGF("[MAPS] tile(%d,%d) idx=%u: loadTileData failed (ptr=%p size=%zu offset=%u payloadSize=%u)",
                              tx, ty, tileIdx, tileData, tileDataSize, tile.offset, tile.payloadSize);
        continue;
      }
      
      const uint8_t* ptr = tileData;
      const uint8_t* end = tileData + tileDataSize;
      
      // Feature count is at the START of each tile's payload (2 bytes)
      if (ptr + 2 > end) continue;
      uint16_t featureCount = ptr[0] | (ptr[1] << 8);
      ptr += 2;
      tilesLoaded++;
      totalFeatures += featureCount;
      
      // Parse and render features in this tile
      for (uint16_t f = 0; f < featureCount; f++) {
        if (heavyTileFrame && f != 0 &&
            (f % (uint16_t)MAP_RENDER_FEATURE_YIELD_STRIDE) == 0) {
          taskYIELD();
        }
        if (ptr + HWMAP_FEATURE_HEADER_SIZE > end) break;
        
        uint8_t ftype = ptr[0];
        uint8_t fsubtype = ptr[1];
        // type(1) + subtype(1) + nameIndex(2) + pointCount(2)
        uint16_t nameIndex = ptr[2] | (ptr[3] << 8);
        uint16_t pointCount = ptr[4] | (ptr[5] << 8);
        ptr += HWMAP_FEATURE_HEADER_SIZE;
        
        size_t pointsBytes = pointCount * 4;
        if (ptr + pointsBytes > end) break;
        
        if (pointCount < 2) {
          ptr += pointsBytes;
          continue;
        }
        
        // Check layer visibility (uses snapshot, not globals)
        if (!paramLayerIsVisible(params, ftype)) {
          ptr += pointsBytes;
          continue;
        }
        
        // Check per-subtype visibility (uses snapshot)
        if (!paramSubtypeIsVisible(params, ftype, fsubtype)) {
          ptr += pointsBytes;
          continue;
        }
        
        // Zoom LOD (single implementation: mapLodFeatureVisibleAtZoom in System_Maps.h)
        if (!mapLodFeatureVisibleAtZoom(ftype, fsubtype, zoom)) {
          ptr += pointsBytes;
          continue;
        }
        
        // Subtype-level filtering (renderer can skip specific type+subtype combos)
        if (!renderer->shouldRenderFeature(ftype, fsubtype)) {
          ptr += pointsBytes;
          continue;
        }
        
        // Get style
        MapFeatureStyle style = renderer->getFeatureStyle((MapFeatureType)ftype);
        if (!style.render || style.lineStyle == LINE_NONE) {
          ptr += pointsBytes;
          continue;
        }
        
        // Check highlighting
        bool isHighlighted = mapHighlightMatches(nameIndex, ftype);
        if (isHighlighted && !mapHighlightIsVisible()) {
          ptr += pointsBytes;
          continue;
        }
        
        // Area polygons (water bodies, land/coast mask) are clipped to the
        // tile+halo box by the generator, which turns each cut into an edge that
        // runs along the box boundary (quantized coord 0 or its maximum). Drawn as a
        // wireframe outline those trace the tile/halo grid. For such features,
        // suppress any segment whose BOTH endpoints lie on the same box edge -
        // that only happens for a clip edge; real shoreline points are interior.
        const bool suppressTileEdges =
            (ftype == MAP_FEATURE_WATER && fsubtype != SUBTYPE_WATER_RIVER) ||
            ftype == MAP_FEATURE_LAND_MASK;

        // Read and dequantize first point (inline transform using pre-computed values)
        uint16_t qLat = ptr[0] | (ptr[1] << 8);
        uint16_t qLon = ptr[2] | (ptr[3] << 8);
        ptr += 4;
        
        int32_t lat = tileMinLat + (int32_t)((int64_t)qLat * haloLatSpan >> quantBits);
        int32_t lon = tileMinLon + (int32_t)((int64_t)qLon * haloLonSpan >> quantBits);
        
        int16_t prevX, prevY;
        {
          float fx = (float)(lon - centerLonMicro) * invScaleX;
          float fy = -(float)(lat - centerLatMicro) * invScaleY;
          if (hasRotation) { float rx = fx*cosR - fy*sinR; fy = fx*sinR + fy*cosR; fx = rx; }
          // Clamp before the int16 cast (matches geoToScreen): a far-offscreen
          // halo point must not wrap modulo 2^16 into the +/-50px visibility
          // window below and draw a phantom line across the view.
          prevX = cx + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, fx));
          prevY = cy + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, fy));
        }
        uint16_t prevQLat = qLat, prevQLon = qLon;

        // Process remaining points
        for (uint16_t p = 1; p < pointCount; p++) {
          qLat = ptr[0] | (ptr[1] << 8);
          qLon = ptr[2] | (ptr[3] << 8);
          ptr += 4;
          
          lat = tileMinLat + (int32_t)((int64_t)qLat * haloLatSpan >> quantBits);
          lon = tileMinLon + (int32_t)((int64_t)qLon * haloLonSpan >> quantBits);
          
          int16_t curX, curY;
          {
            float fx = (float)(lon - centerLonMicro) * invScaleX;
            float fy = -(float)(lat - centerLatMicro) * invScaleY;
            if (hasRotation) { float rx = fx*cosR - fy*sinR; fy = fx*sinR + fy*cosR; fx = rx; }
            curX = cx + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, fx));
            curY = cy + (int16_t)fmaxf(-30000.0f, fminf(30000.0f, fy));
          }
          
          // Simple visibility check
          bool visible = (prevX >= -50 && prevX < viewWidth + 50 &&
                          prevY >= -50 && prevY < viewHeight + 50) ||
                         (curX >= -50 && curX < viewWidth + 50 &&
                          curY >= -50 && curY < viewHeight + 50);
          
          // Drop tile/halo-boundary clip edges of area polygons (see above).
          bool tileEdge = suppressTileEdges &&
              ((prevQLat == 0 && qLat == 0) || (prevQLat == qEdgeMax && qLat == qEdgeMax) ||
               (prevQLon == 0 && qLon == 0) || (prevQLon == qEdgeMax && qLon == qEdgeMax));

          if (visible && !tileEdge) {
            renderer->drawLine(prevX, prevY, curX, curY, style);
            totalDrawn++;
          }

          prevX = curX;
          prevY = curY;
          prevQLat = qLat;
          prevQLon = qLon;
        }
      }
    }
  }
  
  DEBUG_MAPS_RENDERINGF("[MAPS] render done: %d tiles loaded, %d empty, %d features, %d lines drawn",
                        tilesLoaded, tilesEmpty, totalFeatures, totalDrawn);

  // Draw waypoints on map
  WaypointManager::renderWaypoints(renderer, centerLat, centerLon, scaleX, scaleY);
  
  // Draw GPS position marker at center
  renderer->drawPositionMarker(viewWidth / 2, viewHeight / 2);
  
  uint32_t perfTotal = millis() - perfStart;
  DEBUG_MAPS_PERFF("[MAP_PERF] render: %lums total | tileIO: %luus | tiles:%d feat:%d lines:%d | zoom:%.2f viewport:%dx%d",
                   (unsigned long)perfTotal, (unsigned long)perfTileIOus,
                   tilesLoaded, totalFeatures, totalDrawn, zoom, viewWidth, viewHeight);
}

// =============================================================================
// OffscreenMapRenderer Implementation (shade framebuffer for async rendering)
// =============================================================================

OffscreenMapRenderer::OffscreenMapRenderer(uint8_t* buffer, int bufWidth, int bufHeight,
                                           int viewW, int viewH, int offsetY)
  : _buffer(buffer), _bufW(bufWidth), _bufH(bufHeight), _offsetY(offsetY) {
  _width = viewW;
  _height = viewH;
  _scale = (int16_t)(bufWidth / 128);
  if (_scale < 1) _scale = 1;
}

void OffscreenMapRenderer::setViewport(int width, int height) {
  _width = width;
  _height = height;
}

void OffscreenMapRenderer::clear() {
  if (_buffer) memset(_buffer, 0, (size_t)_bufW * (size_t)_bufH);
}

// Byte-per-pixel shade write: max(existing, shade) so brighter classes win
// overlaps regardless of feature draw order (see MapFeatureStyle).
void OffscreenMapRenderer::drawPixel(int16_t x, int16_t y, uint8_t shade) {
  int16_t ay = y + _offsetY;
  if (x < 0 || x >= _bufW || ay < 0 || ay >= _bufH) return;
  uint8_t& px = _buffer[(size_t)ay * _bufW + x];
  if (shade > px) px = shade;
}

bool OffscreenMapRenderer::clipLine(int16_t& x0, int16_t& y0, int16_t& x1, int16_t& y1) {
  // Cohen-Sutherland clipping to [0, _offsetY] .. [_width-1, _offsetY+_height-1]
  const int16_t xmin = 0, ymin = _offsetY, xmax = _width - 1, ymax = _offsetY + _height - 1;
  
  auto outcode = [&](int16_t x, int16_t y) -> int {
    int code = 0;
    if (x < xmin) code |= 1;
    else if (x > xmax) code |= 2;
    if (y < ymin) code |= 4;
    else if (y > ymax) code |= 8;
    return code;
  };
  
  int code0 = outcode(x0, y0);
  int code1 = outcode(x1, y1);
  
  for (int iter = 0; iter < 10; iter++) {
    if (!(code0 | code1)) return true;
    if (code0 & code1) return false;
    
    int codeOut = code0 ? code0 : code1;
    int16_t x, y;
    int32_t dx = x1 - x0, dy = y1 - y0;
    
    if (codeOut & 8) {
      x = (dy != 0) ? (int16_t)(x0 + dx * (int32_t)(ymax - y0) / dy) : x0;
      y = ymax;
    } else if (codeOut & 4) {
      x = (dy != 0) ? (int16_t)(x0 + dx * (int32_t)(ymin - y0) / dy) : x0;
      y = ymin;
    } else if (codeOut & 2) {
      y = (dx != 0) ? (int16_t)(y0 + dy * (int32_t)(xmax - x0) / dx) : y0;
      x = xmax;
    } else {
      y = (dx != 0) ? (int16_t)(y0 + dy * (int32_t)(xmin - x0) / dx) : y0;
      x = xmin;
    }
    
    if (codeOut == code0) {
      x0 = x; y0 = y;
      code0 = outcode(x0, y0);
    } else {
      x1 = x; y1 = y;
      code1 = outcode(x1, y1);
    }
  }
  return false;
}

void OffscreenMapRenderer::bresenhamLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint8_t shade) {
  int16_t dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int16_t dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int16_t err = dx + dy;

  for (;;) {
    // Direct max-write (already clipped; y0 already includes _offsetY from clipLine)
    if (y0 >= 0 && y0 < _bufH && x0 >= 0 && x0 < _bufW) {
      uint8_t& px = _buffer[(size_t)y0 * _bufW + x0];
      if (shade > px) px = shade;
    }

    if (x0 == x1 && y0 == y1) break;
    int16_t e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

void OffscreenMapRenderer::drawDashedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int dashLen, uint8_t shade) {
  int adx = abs(x1 - x0), ady = abs(y1 - y0);
  int len = (adx > ady) ? (adx + ady / 2) : (ady + adx / 2);
  if (len < 1) return;

  float invLen = 1.0f / len;
  float dx = (x1 - x0) * invLen;
  float dy = (y1 - y0) * invLen;
  float x = x0, y = y0;
  bool draw = true;
  int segLen = 0;

  for (int t = 0; t < len; t++) {
    if (draw) {
      int16_t px = (int16_t)x, py = (int16_t)y;
      if (px >= 0 && px < _bufW && py >= 0 && py < _bufH) {
        uint8_t& p = _buffer[(size_t)py * _bufW + px];
        if (shade > p) p = shade;
      }
    }
    x += dx; y += dy;
    if (++segLen >= dashLen) { segLen = 0; draw = !draw; }
  }
}

void OffscreenMapRenderer::drawDottedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int spacing, uint8_t shade) {
  int adx = abs(x1 - x0), ady = abs(y1 - y0);
  int len = (adx > ady) ? (adx + ady / 2) : (ady + adx / 2);
  if (len < 1) return;

  float invLen = 1.0f / len;
  float dx = (x1 - x0) * invLen;
  float dy = (y1 - y0) * invLen;

  for (int t = 0; t <= len; t += spacing) {
    int16_t px = x0 + (int16_t)(dx * t);
    int16_t py = y0 + (int16_t)(dy * t);
    if (px >= 0 && px < _bufW && py >= 0 && py < _bufH) {
      uint8_t& p = _buffer[(size_t)py * _bufW + px];
      if (shade > p) p = shade;
    }
  }
}

void OffscreenMapRenderer::drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                                     const MapFeatureStyle& style) {
  if (!_buffer) return;

  // Apply content area offset
  y0 += _offsetY;
  y1 += _offsetY;

  // Clip to content area
  if (!clipLine(x0, y0, x1, y1)) return;

  // One styled pass. Dash/dot pitch scales with buffer resolution so patterns
  // keep the same visual proportions on the 288-wide G2 as on the 128-wide OLED.
  auto pass = [&](int16_t ax0, int16_t ay0, int16_t ax1, int16_t ay1) {
    switch (style.lineStyle) {
      case LINE_SOLID:  bresenhamLine(ax0, ay0, ax1, ay1, style.shade); break;
      case LINE_DASHED: drawDashedLine(ax0, ay0, ax1, ay1, 4 * _scale, style.shade); break;
      case LINE_DOTTED: drawDottedLine(ax0, ay0, ax1, ay1, 3 * _scale, style.shade); break;
      case LINE_NONE:
      default: break;
    }
  };

  // Line weight = thickness: lay down `weight` parallel passes offset across the
  // line's minor axis, so road class reads by thickness (highway thick -> minor
  // thin). Thickness works on BOTH sinks - it is the G2's strongest cue and the
  // ONLY per-class cue the 1-bit OLED can show (shade is inert there). The base
  // line is already content-clipped; each offset pass is re-clipped so a thick
  // line at the very top/bottom of the OLED map can't bleed into the header/footer.
  int weight = style.lineWeight < 1 ? 1 : style.lineWeight;
  bool horizontal = abs(x1 - x0) >= abs(y1 - y0);
  for (int i = 0; i < weight; i++) {
    int16_t off = (int16_t)(i - weight / 2);   // w1->{0}, w2->{-1,0}, w3->{-1,0,1}
    if (off == 0) { pass(x0, y0, x1, y1); continue; }   // base pass, already clipped
    int16_t ax0, ay0, ax1, ay1;
    if (horizontal) { ax0 = x0; ay0 = (int16_t)(y0 + off); ax1 = x1; ay1 = (int16_t)(y1 + off); }
    else            { ax0 = (int16_t)(x0 + off); ay0 = y0; ax1 = (int16_t)(x1 + off); ay1 = y1; }
    if (clipLine(ax0, ay0, ax1, ay1)) pass(ax0, ay0, ax1, ay1);
  }
}

void OffscreenMapRenderer::drawPositionMarker(int16_t x, int16_t y) {
  if (!_buffer) return;
  y += _offsetY;

  const int16_t ymin = _offsetY, ymax = _offsetY + _height - 1;
  if (y < ymin || y > ymax) return;

  // Crosshair (arm length scales with buffer resolution)
  const int16_t arm = 4 * _scale;
  int16_t x0 = x - arm, x1 = x + arm;
  int16_t yt = (y - arm < ymin) ? ymin : y - arm;
  int16_t yb = (y + arm > ymax) ? ymax : y + arm;

  // Horizontal
  int16_t cy0 = y, cy1 = y;
  if (clipLine(x0, cy0, x1, cy1)) bresenhamLine(x0, cy0, x1, cy1, MAP_SHADE_MAX);
  // Vertical
  int16_t cx0 = x, cx1 = x;
  if (clipLine(cx0, yt, cx1, yb)) bresenhamLine(cx0, yt, cx1, yb, MAP_SHADE_MAX);

  // Simple circle (midpoint algorithm)
  const int16_t r0 = 3 * _scale;
  if (y - r0 >= ymin && y + r0 <= ymax) {
    int16_t r = r0, px = r, py = 0, err = 1 - r;
    while (px >= py) {
      drawPixel(x + px, y + py - _offsetY, MAP_SHADE_MAX);
      drawPixel(x - px, y + py - _offsetY, MAP_SHADE_MAX);
      drawPixel(x + px, y - py - _offsetY, MAP_SHADE_MAX);
      drawPixel(x - px, y - py - _offsetY, MAP_SHADE_MAX);
      drawPixel(x + py, y + px - _offsetY, MAP_SHADE_MAX);
      drawPixel(x - py, y + px - _offsetY, MAP_SHADE_MAX);
      drawPixel(x + py, y - px - _offsetY, MAP_SHADE_MAX);
      drawPixel(x - py, y - px - _offsetY, MAP_SHADE_MAX);
      py++;
      if (err < 0) {
        err += 2 * py + 1;
      } else {
        px--;
        err += 2 * (py - px) + 1;
      }
    }
  }
}

// Feature styles for the offscreen (shade-buffer) renderer, shared by the G2
// lens and the OLED. Roads carry a thickness hierarchy and each class a distinct
// line style (both visible on 1-bit); shade is the G2's brightness band and is
// inert on the OLED, which crushes any shade>0 to a set bit.
MapFeatureStyle OffscreenMapRenderer::getFeatureStyle(MapFeatureType type) {
  // Shared style ladder for BOTH sinks. Weight (thickness) and line style
  // (solid/dash/dot) differentiate classes on the G2 AND the 1-bit OLED; shade
  // adds the G2's green brightness bands and doubles as z-order (max-write:
  // brighter draws on top) but is inert on the OLED (packed to a set bit). What
  // differs per sink is only shouldRenderFeature - water/coast area outlines are
  // surfaced on the G2 and kept off the low-pixel OLED. Bands:
  //   roads 10-14 (bright, + thick->thin weight)   transit/rail 6-9 (mid, dash/dot)
  //   water/coast/buildings 3-5 (dim).   Overlays sit above all at shade 15.
  switch (type) {
    case MAP_FEATURE_HIGHWAY:    return {LINE_SOLID,  3, 14, true};  // thickest + brightest
    case MAP_FEATURE_ROAD_MAJOR: return {LINE_SOLID,  2, 12, true};  // medium
    case MAP_FEATURE_STATION:    return {LINE_SOLID,  1, 11, true};  // point marker
    case MAP_FEATURE_ROAD_MINOR: return {LINE_SOLID,  1, 10, true};  // thin
    case MAP_FEATURE_RAILWAY:    return {LINE_DASHED, 1,  9, true};
    case MAP_FEATURE_PATH:       return {LINE_DOTTED, 1,  7, true};
    case MAP_FEATURE_BUS:        return {LINE_DASHED, 1,  7, true};
    case MAP_FEATURE_FERRY:      return {LINE_DASHED, 1,  6, true};  // over water
    case MAP_FEATURE_WATER:      return {LINE_SOLID,  1,  5, true};  // lakes/rivers/coast, dim solid
    case MAP_FEATURE_LAND_MASK:  return {LINE_DOTTED, 1,  4, true};  // coastline outline
    case MAP_FEATURE_BUILDING:   return {LINE_DOTTED, 1,  3, true};  // dimmest
    case MAP_FEATURE_PARK:       return {LINE_NONE,   1,  0, false}; // area fill, meaningless as wireframe
    default:                     return {LINE_SOLID,  1, 10, true};
  }
}

bool OffscreenMapRenderer::shouldRenderFeature(uint8_t type, uint8_t subtype) {
  if (!_surfaceAreas) {
    // Low-pixel 1-bit OLED: rivers only, skip parks + land_mask. Area outlines
    // (lakes, coastlines, land mask) are just more ON lines at 1-bit with no
    // brightness to set them apart from roads, so they clutter more than clarify.
    switch (type) {
      case MAP_FEATURE_WATER:     return (subtype == SUBTYPE_WATER_RIVER);
      case MAP_FEATURE_PARK:
      case MAP_FEATURE_LAND_MASK: return false;
      default:                    return true;
    }
  }
  // G2 lens: surface water bodies (lakes + rivers + coastline) and the
  // land/coastline mask as wireframe outlines, so shoreline and water read
  // instead of only rivers. Parks stay off: an unfilled park outline is noise.
  switch (type) {
    case MAP_FEATURE_PARK:
      return false;
    default:
      return true;
  }
}

// =============================================================================
// OledMapRenderer Implementation
// =============================================================================

#if ENABLE_OLED_DISPLAY

OledMapRenderer::OledMapRenderer(Adafruit_SSD1306* display) : _display(display) {
  _width = SCREEN_WIDTH;
  _height = OLED_CONTENT_HEIGHT;  // Content area only (between header and footer)
  _offsetY = OLED_CONTENT_START_Y;  // Offset to content area start
}

// The content area of the live layout (it turns with `oledrotation`).
void OledMapRenderer::setViewport(int width, int height) {
  _width = width;
  _height = height;
  _offsetY = OLED_CONTENT_START_Y;
}

void OledMapRenderer::clear() {
  // Don't clear - OLED display is managed by the mode system
}

// Cohen-Sutherland line clipping to content area [0, _offsetY, _width-1, _offsetY+_height-1]
bool OledMapRenderer::clipToContent(int16_t& x0, int16_t& y0, int16_t& x1, int16_t& y1) {
  const int16_t xmin = 0, ymin = _offsetY, xmax = _width - 1, ymax = _offsetY + _height - 1;
  
  auto outcode = [&](int16_t x, int16_t y) -> int {
    int code = 0;
    if (x < xmin) code |= 1;
    else if (x > xmax) code |= 2;
    if (y < ymin) code |= 4;
    else if (y > ymax) code |= 8;
    return code;
  };
  
  int code0 = outcode(x0, y0);
  int code1 = outcode(x1, y1);
  
  for (int iter = 0; iter < 10; iter++) {
    if (!(code0 | code1)) return true;   // Both inside
    if (code0 & code1) return false;     // Both outside same side
    
    int codeOut = code0 ? code0 : code1;
    int16_t x, y;
    int32_t dx = x1 - x0, dy = y1 - y0;
    
    if (codeOut & 8) {        // Below ymax
      x = (dy != 0) ? (int16_t)(x0 + dx * (int32_t)(ymax - y0) / dy) : x0;
      y = ymax;
    } else if (codeOut & 4) { // Above ymin
      x = (dy != 0) ? (int16_t)(x0 + dx * (int32_t)(ymin - y0) / dy) : x0;
      y = ymin;
    } else if (codeOut & 2) { // Right of xmax
      y = (dx != 0) ? (int16_t)(y0 + dy * (int32_t)(xmax - x0) / dx) : y0;
      x = xmax;
    } else {                  // Left of xmin
      y = (dx != 0) ? (int16_t)(y0 + dy * (int32_t)(xmin - x0) / dx) : y0;
      x = xmin;
    }
    
    if (codeOut == code0) {
      x0 = x; y0 = y;
      code0 = outcode(x0, y0);
    } else {
      x1 = x; y1 = y;
      code1 = outcode(x1, y1);
    }
  }
  return false;
}

void OledMapRenderer::drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                                const MapFeatureStyle& style) {
  if (!_display) return;
  
  // Apply content area offset for actual display drawing
  y0 += _offsetY;
  y1 += _offsetY;
  
  // Clip line to content area - prevents drawing into header/footer
  if (!clipToContent(x0, y0, x1, y1)) return;
  
  switch (style.lineStyle) {
    case LINE_SOLID:
      _display->drawLine(x0, y0, x1, y1, SSD1306_WHITE);
      break;
    case LINE_DASHED:
      drawDashedLine(x0, y0, x1, y1, 4);
      break;
    case LINE_DOTTED:
      drawDottedLine(x0, y0, x1, y1, 3);
      break;
    case LINE_NONE:
    default:
      break;
  }
}

void OledMapRenderer::drawDashedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int dashLen) {
  int adx = abs(x1 - x0);
  int ady = abs(y1 - y0);
  int len = (adx > ady) ? (adx + ady / 2) : (ady + adx / 2);  // Fast length approx
  if (len < 1) return;
  
  float invLen = 1.0f / len;
  float dx = (x1 - x0) * invLen;
  float dy = (y1 - y0) * invLen;
  
  float x = x0, y = y0;
  bool draw = true;
  int segLen = 0;
  
  const int16_t ymin = _offsetY, ymax = _offsetY + _height - 1;
  for (int t = 0; t < len; t++) {
    if (draw) {
      int16_t py = (int16_t)y;
      if (py >= ymin && py <= ymax)
        _display->drawPixel((int16_t)x, py, SSD1306_WHITE);
    }
    x += dx;
    y += dy;
    if (++segLen >= dashLen) {
      segLen = 0;
      draw = !draw;
    }
  }
}

void OledMapRenderer::drawDottedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int spacing) {
  int adx = abs(x1 - x0);
  int ady = abs(y1 - y0);
  int len = (adx > ady) ? (adx + ady / 2) : (ady + adx / 2);  // Fast length approx
  if (len < 1) return;
  
  float invLen = 1.0f / len;
  float dx = (x1 - x0) * invLen;
  float dy = (y1 - y0) * invLen;
  
  const int16_t ymin2 = _offsetY, ymax2 = _offsetY + _height - 1;
  for (int t = 0; t <= len; t += spacing) {
    int16_t px = x0 + (int16_t)(dx * t);
    int16_t py = y0 + (int16_t)(dy * t);
    if (py >= ymin2 && py <= ymax2)
      _display->drawPixel(px, py, SSD1306_WHITE);
  }
}

void OledMapRenderer::drawPositionMarker(int16_t x, int16_t y) {
  if (!_display) return;
  
  // Apply content area offset
  y += _offsetY;
  
  // Clip marker to content area
  const int16_t ymin = _offsetY, ymax = _offsetY + _height - 1;
  if (y < ymin || y > ymax) return;
  
  // Draw crosshair (clamp vertical line to content area)
  _display->drawLine(x - 4, y, x + 4, y, SSD1306_WHITE);
  int16_t yt = (y - 4 < ymin) ? ymin : y - 4;
  int16_t yb = (y + 4 > ymax) ? ymax : y + 4;
  _display->drawLine(x, yt, x, yb, SSD1306_WHITE);
  
  // Draw circle around crosshair (only if fully within content area)
  if (y - 3 >= ymin && y + 3 <= ymax)
    _display->drawCircle(x, y, 3, SSD1306_WHITE);
}

void OledMapRenderer::drawOverlayText(int16_t x, int16_t y, const char* text, bool inverted) {
  if (!_display) return;
  
  _display->setCursor(x, y + _offsetY);
  if (inverted) {
    _display->setTextColor(SSD1306_BLACK, SSD1306_WHITE);
  } else {
    _display->setTextColor(SSD1306_WHITE);
  }
  _display->print(text);
  _display->setTextColor(SSD1306_WHITE);  // Reset
}

void OledMapRenderer::drawContextBar(const char* text, int scrollOffset) {
  if (!_display || !text) return;
  
  // Context bar at top of content area (8 pixels high)
  // Draw inverted bar background
  _display->fillRect(0, _offsetY, _width, 8, SSD1306_WHITE);
  
  // Set text color to black on white
  _display->setTextColor(SSD1306_BLACK, SSD1306_WHITE);
  _display->setTextSize(1);
  
  // Calculate text width and apply scroll offset
  int textLen = strlen(text);
  int textWidth = textLen * 6; // 6 pixels per char at size 1
  
  // If text is wider than screen, scroll it
  int x = -scrollOffset;
  if (textWidth > _width) {
    // Wrap around for continuous scrolling
    x = x % (textWidth + 20); // +20 for gap before repeat
    if (x > 0) x -= (textWidth + 20);
  } else {
    // Center if fits on screen
    x = (_width - textWidth) / 2;
  }
  
  _display->setCursor(x, _offsetY);
  _display->print(text);
  
  // If scrolling and text wrapped, draw it again for seamless loop
  if (textWidth > _width && x < -20) {
    _display->setCursor(x + textWidth + 20, _offsetY);
    _display->print(text);
  }
  
  _display->setTextColor(SSD1306_WHITE);  // Reset
}

void OledMapRenderer::flush() {
  // Display update is handled by OLED mode system
}

MapFeatureStyle OledMapRenderer::getFeatureStyle(MapFeatureType type) {
  // OLED-optimized styles - ALL features rendered as white lines (the OLED
  // draws 1-bit, so shade values here are inert; kept on the shared band
  // ladder for consistency)
  switch (type) {
    case MAP_FEATURE_HIGHWAY:
      return {LINE_SOLID, 1, 13, true};
    case MAP_FEATURE_ROAD_MAJOR:
      return {LINE_SOLID, 1, 11, true};
    case MAP_FEATURE_ROAD_MINOR:
      return {LINE_SOLID, 1, 9, true};   // Solid thin line
    case MAP_FEATURE_PATH:
      return {LINE_DOTTED, 1, 5, true};
    case MAP_FEATURE_WATER:
      return {LINE_SOLID, 1, 7, true};   // Rivers only (lakes/coastlines filtered by shouldRenderFeature)
    case MAP_FEATURE_PARK:
      return {LINE_NONE, 1, 0, false};   // Skip: polygon fill only (meaningless as wireframe)
    case MAP_FEATURE_LAND_MASK:
      return {LINE_NONE, 1, 0, false};   // Skip: land mask is only meaningful as filled region
    case MAP_FEATURE_RAILWAY:
      return {LINE_DASHED, 1, 7, true};
    case MAP_FEATURE_BUS:
      return {LINE_DASHED, 1, 5, true};  // Dashed for bus routes
    case MAP_FEATURE_FERRY:
      return {LINE_DASHED, 1, 5, true};  // Dashed for ferries
    case MAP_FEATURE_BUILDING:
      return {LINE_DOTTED, 1, 3, true};  // Dotted for buildings
    case MAP_FEATURE_STATION:
      return {LINE_SOLID, 1, 9, true};   // Solid for stations (drawn as point)
    default:
      return {LINE_SOLID, 1, 9, true};
  }
}

bool OledMapRenderer::shouldRenderFeature(uint8_t type, uint8_t subtype) {
  switch (type) {
    case MAP_FEATURE_WATER:
      // Only render rivers (linear feature) — skip lakes/coastlines (polygon outlines)
      return (subtype == SUBTYPE_WATER_RIVER);
    case MAP_FEATURE_PARK:
    case MAP_FEATURE_LAND_MASK:
      return false;  // Never render polygon fills as wireframes
    default:
      return true;
  }
}

#endif // ENABLE_OLED_DISPLAY

// =============================================================================
// Command Handlers
// =============================================================================

const char* cmd_map(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  
  const LoadedMap& currentMap = MapCore::getCurrentMap();

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    doc["valid"] = currentMap.valid;
    if (currentMap.valid) {
      char rgn[9]; memcpy(rgn, currentMap.header.regionName, 8); rgn[8] = '\0';
      doc["filename"]     = String(currentMap.filename);
      doc["region"]       = String(rgn);
      doc["featureCount"] = (unsigned long)currentMap.header.featureCount;
      doc["fileSize"]     = (unsigned long)currentMap.fileSize;
      JsonObject b = doc["bounds"].to<JsonObject>();
      b["minLat"] = currentMap.header.minLat / 1000000.0;
      b["minLon"] = currentMap.header.minLon / 1000000.0;
      b["maxLat"] = currentMap.header.maxLat / 1000000.0;
      b["maxLon"] = currentMap.header.maxLon / 1000000.0;
    }
    serializeJson(doc, getDebugBuffer(), 1024);
    return getDebugBuffer();
  }

  if (!currentMap.valid) {
    return "Error: No map loaded. Use 'mapload <path>' or upload to /maps/";
  }
  
  snprintf(getDebugBuffer(), 1024,
           "Map: %s\n"
           "Region: %.8s\n"
           "Features: %lu\n"
           "Size: %zu bytes\n"
           "Bounds: %.4f,%.4f to %.4f,%.4f",
           currentMap.filename,
           currentMap.header.regionName,
           currentMap.header.featureCount,
           currentMap.fileSize,
           currentMap.header.minLat / 1000000.0f,
           currentMap.header.minLon / 1000000.0f,
           currentMap.header.maxLat / 1000000.0f,
           currentMap.header.maxLon / 1000000.0f);
  
  return getDebugBuffer();
}

const char* cmd_mapload(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedToken(a, 0, path);
  if (qerr) return qerr;
  if (a.has(1)) return "Error: unexpected argument — usage: mapload \"<path>\"";

  const char* why = nullptr;
  if (MapCore::loadMapFile(path.c_str(), &why)) {
    const LoadedMap& currentMap = MapCore::getCurrentMap();
    if (!ensureDebugBuffer()) return "Map loaded";
    snprintf(getDebugBuffer(), 1024, "Loaded: %s (%lu features)", 
             currentMap.filename, currentMap.header.featureCount);
    return getDebugBuffer();
  }

  // A file that is not a readable map leaves the loaded map in place; a load
  // that failed later has already given it up.
  const char* state = MapCore::hasValidMap() ? "The previous map is still loaded."
                                             : "No map is loaded now; pick one from maplist.";
  if (!ensureDebugBuffer()) return "Error: Map not loaded. Pick one from maplist.";
  snprintf(getDebugBuffer(), 1024, "Error: Map not loaded: %s. %s", why ? why : "load failed", state);
  return getDebugBuffer();
}

const char* cmd_mapunload(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  (void)argsInput;
  if (!MapCore::hasValidMap()) {
    return "Error: No map is loaded. Load one with 'mapload \"<path>\"'.";
  }
  MapCore::unloadMap();
  return "Map unloaded (PSRAM/cache freed on device).";
}

const char* cmd_whereami(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  
  const LocationContext& ctx = LocationContextManager::getContext();

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    doc["valid"] = ctx.valid;
    if (ctx.valid) {
      if (ctx.nearestRoad[0] != '\0') {
        doc["road"]          = String(ctx.nearestRoad);
        doc["roadDistanceM"] = ctx.roadDistanceM;
      }
      if (ctx.nearestArea[0] != '\0') {
        doc["area"]          = String(ctx.nearestArea);
        doc["areaDistanceM"] = ctx.areaDistanceM;
      }
    }
    serializeJson(doc, getDebugBuffer(), 1024);
    return getDebugBuffer();
  }

  if (!ctx.valid) {
    return "Error: Location context not available. Need GPS fix and loaded map.";
  }
  
  char* buf = getDebugBuffer();
  int pos = 0;
  
  if (ctx.nearestRoad[0] != '\0') {
    pos += snprintf(buf + pos, 1024 - pos, "Road: %s (%.0fm)\n", 
                    ctx.nearestRoad, ctx.roadDistanceM);
  }
  
  if (ctx.nearestArea[0] != '\0') {
    pos += snprintf(buf + pos, 1024 - pos, "Near: %s (%.0fm)\n", 
                    ctx.nearestArea, ctx.areaDistanceM);
  }
  
  if (pos == 0) {
    return "No nearby features found";
  }
  
  return buf;
}

const char* cmd_search(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  CommandArgs a(argsInput);
  if (!a.hasMinArgs(1)) return "Error: invalid arguments — Usage: search <name>";

  // Held through the loop: a map change on another task frees the name table.
  MapCacheGuard mapGuard("cmd.search");
  if (!MapCore::hasValidMap()) {
    cliHint("search needs a loaded map - list them with 'maplist', then load one with 'mapload \"<path>\"'");
    return "Error: No map loaded";
  }

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  // Search through all feature names
  const LoadedMap& map = MapCore::getCurrentMap();
  char* buf = getDebugBuffer();
  int pos = 0;
  int found = 0;

  // Convert search term to lowercase for case-insensitive search (preserve spaces)
  String searchTerm = a.raw();
  searchTerm.toLowerCase();
  
  for (uint16_t i = 0; i < map.nameCount && found < 10; i++) {
    const char* name = MapCore::getName(i);
    if (!name) continue;
    
    String nameLower = String(name);
    nameLower.toLowerCase();
    
    if (nameLower.indexOf(searchTerm) >= 0) {
      pos += snprintf(buf + pos, 1024 - pos, "%s\n", name);
      found++;
    }
  }
  
  if (found == 0) {
    return "No matches found";
  }
  
  if (found >= 10) {
    pos += snprintf(buf + pos, 1024 - pos, "...and more");
  }
  
  return buf;
}

const char* cmd_maplist(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  char maps[8][96];
  bool more = false;  // the device holds more maps than the list
  int count = MapCore::getAvailableMaps(maps, 8, &more);

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    JsonArray arr = doc["maps"].to<JsonArray>();
    for (int i = 0; i < count; i++) arr.add(String("/maps/") + maps[i]);
    doc["count"] = count;
    if (more) doc["truncated"] = true;
    serializeJson(doc, getDebugBuffer(), 1024);
    return getDebugBuffer();
  }

  if (count == 0) {
    return "No maps found in /maps/";
  }
  
  char* buf = getDebugBuffer();
  int offset = snprintf(buf, 1024, "Available maps:\n");

  for (int i = 0; i < count && offset < 900; i++) {
    offset += snprintf(buf + offset, 1024 - offset, "  /maps/%s\n", maps[i]);
  }
  if (more && offset < 960) {
    snprintf(buf + offset, 1024 - offset, "  ... (more maps not shown; the list holds %d)\n", count);
  }

  cliHint("to load one of these, use 'mapload \"<path>\"'");
  return buf;
}

// =============================================================================
// WaypointManager Implementation
// =============================================================================

static void sanitizeWaypointTextCopy(char* dst, size_t dstSize, const char* src, const char* fallback, bool allowNewlines) {
  if (!dst || dstSize == 0) return;
  const char* in = src ? src : "";
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < dstSize; i++) {
    unsigned char c = static_cast<unsigned char>(in[i]);
    if (allowNewlines && c == '\n') {
      dst[j++] = '\n';
      continue;
    }
    if (c < 0x20 || c == 0x7F) continue;
    dst[j++] = static_cast<char>(c);
  }
  dst[j] = '\0';

  if (fallback && fallback[0] && dst[0] == '\0') {
    strlcpy(dst, fallback, dstSize);
  }
}

Waypoint* WaypointManager::_waypoints = nullptr;
int WaypointManager::_selectedTarget = -1;
ConfigLoad::Status WaypointManager::_waypointsLoad = ConfigLoad::Status::NotLoaded;

bool WaypointManager::ensureStorage() {
  if (_waypoints) return true;
  _waypoints = (Waypoint*)ps_alloc(MAX_WAYPOINTS * sizeof(Waypoint),
                                   AllocPref::RequirePsram, "maps.waypoints");
  if (!_waypoints) {
    ERROR_MAPSF("[WAYPOINTS] Failed to allocate %u-byte waypoint table",
                (unsigned)(MAX_WAYPOINTS * sizeof(Waypoint)));
    _selectedTarget = -1;
    return false;
  }
  memset(_waypoints, 0, MAX_WAYPOINTS * sizeof(Waypoint));
  return true;
}

bool WaypointManager::loadWaypoints() {
  const LoadedMap& map = MapCore::getCurrentMap();
  if (!map.valid) return false;

  FsLockGuard fsGuard("WaypointManager.loadWaypoints");
  
  String mapPath = String(map.filepath);
  int slash = mapPath.lastIndexOf('/');
  String mapDir = (slash > 0) ? mapPath.substring(0, slash) : String("/maps");
  
  // Extract map base name from filepath (e.g., "/maps/staten/staten.hwmap" -> "staten")
  String mapFileName = mapPath.substring(slash + 1);
  String mapBase = mapFileName;
  if (mapBase.endsWith(".hwmap")) {
    mapBase = mapBase.substring(0, mapBase.length() - 6);
  }
  
  // Try to find waypoints file with pattern: waypoints_<mapbase>.json or waypoints_<mapbase>.hwmap.json
  char wp1[128], wp2[128], wp3[128];
  snprintf(wp1, sizeof(wp1), "%s/waypoints_%s.hwmap.json", mapDir.c_str(), mapBase.c_str());
  snprintf(wp2, sizeof(wp2), "%s/waypoints_%s.json", mapDir.c_str(), mapBase.c_str());
  snprintf(wp3, sizeof(wp3), "%s/waypoints.json", mapDir.c_str());
  String wpPathStr1 = wp1;
  String wpPathStr2 = wp2;
  String wpPathStr3 = wp3;  // Fallback to old format
  
  String wpPathStr;
  if (VFS::existsGuarded(wpPathStr1, currentAuthContext())) {
    wpPathStr = wpPathStr1;
  } else if (VFS::existsGuarded(wpPathStr2, currentAuthContext())) {
    wpPathStr = wpPathStr2;
  } else if (VFS::existsGuarded(wpPathStr3, currentAuthContext())) {
    wpPathStr = wpPathStr3;
  } else {
    // No waypoints file for this map — clear any stale data from a previous map
    if (_waypoints) memset(_waypoints, 0, MAX_WAYPOINTS * sizeof(Waypoint));
    _selectedTarget = -1;
    _waypointsLoad = ConfigLoad::Status::AbsentOk;   // absent is savable — this is how a map gets its first waypoint
    return false;
  }
  
  char wpPath[128];
  strlcpy(wpPath, wpPathStr.c_str(), sizeof(wpPath));
  
  // Every failed exit below clears the table BEFORE returning and records why.
  // Otherwise the PREVIOUS map's waypoints stay live in _waypoints with its
  // savable status, and saveWaypoints() would write them into THIS map's file:
  // cross-map contamination on top of a wipe.
  auto failLoad = [](ConfigLoad::Status why) {
    if (_waypoints) memset(_waypoints, 0, MAX_WAYPOINTS * sizeof(Waypoint));
    _selectedTarget = -1;
    _waypointsLoad = why;
    return false;
  };

  File f = VFS::openGuarded(wpPath, "r", currentAuthContext());
  if (!f) {
    WARN_MAPSF("Waypoint file would not open: %s", wpPath);
    return failLoad(ConfigLoad::Status::OpenFailed);
  }

  PSRAM_JSON_DOC(doc);
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  
  if (err) {
    WARN_MAPSF("Waypoint JSON parse error: %s", err.c_str());
    return failLoad(ConfigLoad::classifyParse(err));
  }
  if (ConfigLoad::classifySchema(ConfigLoad::storedSchema(doc)) == ConfigLoad::Status::Newer) {
    // A newer firmware's waypoints: not shown, never saved over.
    ConfigLoad::reportNewer(wpPath, ConfigLoad::storedSchema(doc));
    return failLoad(ConfigLoad::Status::Newer);
  }
  
  if (!ensureStorage()) return failLoad(ConfigLoad::Status::NoMemory);

  // Clear existing
  memset(_waypoints, 0, MAX_WAYPOINTS * sizeof(Waypoint));
  _selectedTarget = -1;
  
  _waypointsLoad = ConfigLoad::Status::Ok;   // parsed cleanly
  JsonArray arr = doc["waypoints"].as<JsonArray>();
  int i = 0;
  for (JsonObject wp : arr) {
    if (i >= MAX_WAYPOINTS) break;
    _waypoints[i].lat = wp["lat"] | 0.0f;
    _waypoints[i].lon = wp["lon"] | 0.0f;
    sanitizeWaypointTextCopy(_waypoints[i].name, WAYPOINT_NAME_LEN, wp["name"] | "WP", "WP", false);
    sanitizeWaypointTextCopy(_waypoints[i].notes, WAYPOINT_NOTES_LEN, wp["notes"] | "", "", true);
    _waypoints[i].active = true;
    
    // Load files array
    _waypoints[i].fileCount = 0;
    memset(_waypoints[i].files, 0, sizeof(_waypoints[i].files));
    if (wp["files"].is<JsonArray>()) {
      JsonArray files = wp["files"].as<JsonArray>();
      for (JsonVariant file : files) {
        if (_waypoints[i].fileCount >= MAX_WAYPOINT_FILES) break;
        const char* path = file.as<const char*>();
        if (path && path[0]) {
          sanitizeWaypointTextCopy(_waypoints[i].files[_waypoints[i].fileCount], WAYPOINT_FILE_PATH_LEN, path, "", false);
          _waypoints[i].fileCount++;
        }
      }
    }
    i++;
  }
  
  _selectedTarget = doc["target"] | -1;
  if (_selectedTarget >= MAX_WAYPOINTS || (_selectedTarget >= 0 && !_waypoints[_selectedTarget].active)) {
    _selectedTarget = -1;
  }
  
  INFO_MAPSF("Loaded %d waypoints", i);
  return true;
}

bool WaypointManager::saveWaypoints() {
  const LoadedMap& map = MapCore::getCurrentMap();
  if (!map.valid) return false;
  if (!ConfigLoad::savable(_waypointsLoad)) {
    WARN_MAPSF("waypoint save REFUSED - this map's waypoint file was not loaded (%s)",
               ConfigLoad::statusName(_waypointsLoad));
    return false;
  }

  FsLockGuard fsGuard("WaypointManager.saveWaypoints");
  
  PSRAM_JSON_DOC(doc);
  doc["schema"] = ConfigLoad::kStateSchema;
  JsonArray arr = doc["waypoints"].to<JsonArray>();
  
  for (int i = 0; _waypoints && i < MAX_WAYPOINTS; i++) {
    if (_waypoints[i].active) {
      JsonObject wp = arr.add<JsonObject>();
      wp["lat"] = _waypoints[i].lat;
      wp["lon"] = _waypoints[i].lon;
      wp["name"] = _waypoints[i].name;
      wp["notes"] = _waypoints[i].notes;
      
      // Save files array if any
      if (_waypoints[i].fileCount > 0) {
        JsonArray files = wp["files"].to<JsonArray>();
        for (int j = 0; j < _waypoints[i].fileCount && j < MAX_WAYPOINT_FILES; j++) {
          if (_waypoints[i].files[j][0]) {
            files.add(_waypoints[i].files[j]);
          }
        }
      }
    }
  }
  
  doc["target"] = _selectedTarget;
  
  String mapPath = String(map.filepath);
  int slash = mapPath.lastIndexOf('/');
  String mapDir = (slash > 0) ? mapPath.substring(0, slash) : String("/maps");
  // Waypoints are one file rewritten on every change. Accounts below admin
  // never write to an existing file (the path rules), so a map under /maps has
  // its waypoints file written by the system confined to the map's folder,
  // after the waypoint command's own check. A map loaded from anywhere else
  // keeps the caller's own rights.
  const bool inMaps = mapDir == "/maps" || mapDir.startsWith("/maps/") ||
                      mapDir == "/sd/maps" || mapDir.startsWith("/sd/maps/");
  const AuthContext wpWriter =
      inMaps ? VFS::systemAuth(mapDir.c_str(), "waypoints save") : currentAuthContext();
  if (!VFS::existsGuarded(mapDir, wpWriter)) {
    VFS::mkdirGuarded(mapDir, wpWriter);
  }
  
  // Extract map base name and save with pattern: waypoints_<mapbase>.json
  String mapFileName = mapPath.substring(slash + 1);
  String mapBase = mapFileName;
  if (mapBase.endsWith(".hwmap")) {
    mapBase = mapBase.substring(0, mapBase.length() - 6);
  }
  
  char wpPath[128];
  snprintf(wpPath, sizeof(wpPath), "%s/waypoints_%s.json", mapDir.c_str(), mapBase.c_str());
  
  File f = VFS::openGuarded(wpPath, "w", wpWriter, true);
  if (!f) {
    ERROR_MAPSF("Failed to write waypoints file: %s", wpPath);
    return false;
  }
  
  serializeJson(doc, f);
  f.close();
  return true;
}

int WaypointManager::addWaypoint(float lat, float lon, const char* name) {
  return addWaypoint(lat, lon, name, nullptr);
}

int WaypointManager::addWaypoint(float lat, float lon, const char* name, const char* notes) {
  if (!ensureStorage()) return -1;
  for (int i = 0; i < MAX_WAYPOINTS; i++) {
    if (!_waypoints[i].active) {
      _waypoints[i].lat = lat;
      _waypoints[i].lon = lon;
      sanitizeWaypointTextCopy(_waypoints[i].name, WAYPOINT_NAME_LEN, name, "WP", false);
      sanitizeWaypointTextCopy(_waypoints[i].notes, WAYPOINT_NOTES_LEN, notes ? notes : "", "", true);
      _waypoints[i].fileCount = 0;
      memset(_waypoints[i].files, 0, sizeof(_waypoints[i].files));
      _waypoints[i].active = true;
      if (!saveWaypoints()) {
        // Not on disk: release the slot so the list matches the file and
        // every caller reports the failure instead of a waypoint that is
        // gone after the next map load or reboot.
        _waypoints[i].active = false;
        return kNotSaved;
      }
      return i;
    }
  }
  return -1;  // No free slots
}

WaypointManager::Change WaypointManager::setNotes(int index, const char* notes) {
  if (!_waypoints) return Change::Invalid;
  if (index < 0 || index >= MAX_WAYPOINTS) return Change::Invalid;
  if (!_waypoints[index].active) return Change::Invalid;
  char previous[WAYPOINT_NOTES_LEN];
  strlcpy(previous, _waypoints[index].notes, sizeof(previous));
  sanitizeWaypointTextCopy(_waypoints[index].notes, WAYPOINT_NOTES_LEN, notes ? notes : "", "", true);
  if (!saveWaypoints()) {
    // Not on disk: keep the notes the file holds.
    strlcpy(_waypoints[index].notes, previous, WAYPOINT_NOTES_LEN);
    return Change::NotSaved;
  }
  return Change::Ok;
}

WaypointManager::Change WaypointManager::setName(int index, const char* name) {
  if (!_waypoints) return Change::Invalid;
  if (index < 0 || index >= MAX_WAYPOINTS) return Change::Invalid;
  if (!_waypoints[index].active) return Change::Invalid;
  char previous[WAYPOINT_NAME_LEN];
  strlcpy(previous, _waypoints[index].name, sizeof(previous));
  sanitizeWaypointTextCopy(_waypoints[index].name, WAYPOINT_NAME_LEN, name ? name : "WP", "WP", false);
  if (!saveWaypoints()) {
    // Not on disk: keep the name the file holds.
    strlcpy(_waypoints[index].name, previous, WAYPOINT_NAME_LEN);
    return Change::NotSaved;
  }
  return Change::Ok;
}

// File attachment management methods
WaypointManager::Change WaypointManager::addFile(int waypointIndex, const char* filePath) {
  if (!_waypoints) return Change::Invalid;
  if (waypointIndex < 0 || waypointIndex >= MAX_WAYPOINTS) return Change::Invalid;
  if (!_waypoints[waypointIndex].active) return Change::Invalid;
  if (!filePath || !filePath[0]) return Change::Invalid;
  if (_waypoints[waypointIndex].fileCount >= MAX_WAYPOINT_FILES) return Change::Invalid;

  char sanitized[WAYPOINT_FILE_PATH_LEN];
  sanitizeWaypointTextCopy(sanitized, sizeof(sanitized), filePath, "", false);
  if (!sanitized[0]) return Change::Invalid;
  
  // Check if file already exists
  for (int i = 0; i < _waypoints[waypointIndex].fileCount; i++) {
    if (strcmp(_waypoints[waypointIndex].files[i], sanitized) == 0) {
      return Change::Invalid;  // Already linked
    }
  }
  
  strlcpy(_waypoints[waypointIndex].files[_waypoints[waypointIndex].fileCount], 
          sanitized, WAYPOINT_FILE_PATH_LEN);
  _waypoints[waypointIndex].fileCount++;
  if (!saveWaypoints()) {
    // Not on disk: drop the link again.
    _waypoints[waypointIndex].fileCount--;
    _waypoints[waypointIndex].files[_waypoints[waypointIndex].fileCount][0] = '\0';
    return Change::NotSaved;
  }
  return Change::Ok;
}

WaypointManager::Change WaypointManager::removeFile(int waypointIndex, int fileIndex) {
  if (!_waypoints) return Change::Invalid;
  if (waypointIndex < 0 || waypointIndex >= MAX_WAYPOINTS) return Change::Invalid;
  if (!_waypoints[waypointIndex].active) return Change::Invalid;
  if (fileIndex < 0 || fileIndex >= _waypoints[waypointIndex].fileCount) return Change::Invalid;

  char removed[WAYPOINT_FILE_PATH_LEN];
  strlcpy(removed, _waypoints[waypointIndex].files[fileIndex], sizeof(removed));
  
  // Shift remaining files down
  for (int i = fileIndex; i < _waypoints[waypointIndex].fileCount - 1; i++) {
    strlcpy(_waypoints[waypointIndex].files[i], 
            _waypoints[waypointIndex].files[i + 1], WAYPOINT_FILE_PATH_LEN);
  }
  _waypoints[waypointIndex].fileCount--;
  _waypoints[waypointIndex].files[_waypoints[waypointIndex].fileCount][0] = '\0';
  if (!saveWaypoints()) {
    // Not on disk: put the link back where it was.
    for (int i = _waypoints[waypointIndex].fileCount; i > fileIndex; i--) {
      strlcpy(_waypoints[waypointIndex].files[i],
              _waypoints[waypointIndex].files[i - 1], WAYPOINT_FILE_PATH_LEN);
    }
    strlcpy(_waypoints[waypointIndex].files[fileIndex], removed, WAYPOINT_FILE_PATH_LEN);
    _waypoints[waypointIndex].fileCount++;
    return Change::NotSaved;
  }
  return Change::Ok;
}

int WaypointManager::getFileCount(int waypointIndex) {
  if (!_waypoints) return 0;
  if (waypointIndex < 0 || waypointIndex >= MAX_WAYPOINTS) return 0;
  if (!_waypoints[waypointIndex].active) return 0;
  return _waypoints[waypointIndex].fileCount;
}

const char* WaypointManager::getFile(int waypointIndex, int fileIndex) {
  if (!_waypoints) return nullptr;
  if (waypointIndex < 0 || waypointIndex >= MAX_WAYPOINTS) return nullptr;
  if (!_waypoints[waypointIndex].active) return nullptr;
  if (fileIndex < 0 || fileIndex >= _waypoints[waypointIndex].fileCount) return nullptr;
  return _waypoints[waypointIndex].files[fileIndex];
}

int WaypointManager::findWaypointByName(const char* name) {
  if (!name || !name[0]) return -1;
  if (!_waypoints) return -1;
  for (int i = 0; i < MAX_WAYPOINTS; i++) {
    if (_waypoints[i].active && strcasecmp(_waypoints[i].name, name) == 0) {
      return i;
    }
  }
  return -1;
}

bool WaypointManager::clearAll() {
  if (!_waypoints) {
    _selectedTarget = -1;
    return true;
  }
  bool wasActive[MAX_WAYPOINTS];
  const int previousTarget = _selectedTarget;
  bool hadAny = false;
  for (int i = 0; i < MAX_WAYPOINTS; i++) {
    wasActive[i] = _waypoints[i].active;
    if (_waypoints[i].active) {
      _waypoints[i].active = false;
      hadAny = true;
    }
  }
  _selectedTarget = -1;
  if (hadAny && !saveWaypoints()) {
    // The file still holds them: keep the waypoints (and target) in memory too.
    for (int i = 0; i < MAX_WAYPOINTS; i++) _waypoints[i].active = wasActive[i];
    _selectedTarget = previousTarget;
    return false;
  }
  return true;
}

bool WaypointManager::deleteWaypoint(int index) {
  if (!_waypoints) return false;
  if (index < 0 || index >= MAX_WAYPOINTS) return false;
  if (!_waypoints[index].active) return false;

  const int previousTarget = _selectedTarget;
  _waypoints[index].active = false;
  if (_selectedTarget == index) _selectedTarget = -1;
  if (!saveWaypoints()) {
    // The file still holds it: keep the waypoint (and target) in memory too.
    _waypoints[index].active = true;
    _selectedTarget = previousTarget;
    return false;
  }
  return true;
}

const Waypoint* WaypointManager::getWaypoint(int index) {
  if (!_waypoints) return nullptr;
  if (index < 0 || index >= MAX_WAYPOINTS) return nullptr;
  if (!_waypoints[index].active) return nullptr;
  return &_waypoints[index];
}

int WaypointManager::getActiveCount() {
  if (!_waypoints) return 0;
  int count = 0;
  for (int i = 0; i < MAX_WAYPOINTS; i++) {
    if (_waypoints[i].active) count++;
  }
  return count;
}

bool WaypointManager::selectTarget(int index) {
  if (!_waypoints) {
    _selectedTarget = -1;
    return true;
  }
  if (index < 0 || index >= MAX_WAYPOINTS) {
    _selectedTarget = -1;
  } else if (_waypoints[index].active) {
    _selectedTarget = index;
  } else {
    _selectedTarget = -1;
  }
  return saveWaypoints();
}

bool WaypointManager::getDistanceBearingToIndex(int index, float fromLat, float fromLon,
                                                 float& distanceM, float& bearingDeg) {
  if (!_waypoints) return false;
  if (index < 0 || index >= MAX_WAYPOINTS || !_waypoints[index].active) {
    return false;
  }

  const Waypoint& wp = _waypoints[index];

  // Haversine distance
  const float R = 6371000.0f;  // Earth radius in meters
  float lat1 = fromLat * PI / 180.0f;
  float lat2 = wp.lat * PI / 180.0f;
  float dLat = (wp.lat - fromLat) * PI / 180.0f;
  float dLon = (wp.lon - fromLon) * PI / 180.0f;

  float a = sinf(dLat/2) * sinf(dLat/2) +
            cosf(lat1) * cosf(lat2) * sinf(dLon/2) * sinf(dLon/2);
  float c = 2 * atan2f(sqrtf(a), sqrtf(1-a));
  distanceM = R * c;

  // Bearing
  float y = sinf(dLon) * cosf(lat2);
  float x = cosf(lat1) * sinf(lat2) - sinf(lat1) * cosf(lat2) * cosf(dLon);
  bearingDeg = atan2f(y, x) * 180.0f / PI;
  if (bearingDeg < 0) bearingDeg += 360.0f;

  return true;
}

bool WaypointManager::getDistanceBearing(float fromLat, float fromLon,
                                          float& distanceM, float& bearingDeg) {
  return getDistanceBearingToIndex(_selectedTarget, fromLat, fromLon, distanceM, bearingDeg);
}

bool WaypointManager::getDistanceBearingToName(const char* name, float fromLat, float fromLon,
                                               float& distanceM, float& bearingDeg) {
  int index = findWaypointByName(name);
  if (index < 0) return false;
  return getDistanceBearingToIndex(index, fromLat, fromLon, distanceM, bearingDeg);
}

void WaypointManager::renderWaypoints(MapRenderer* renderer,
                                       float centerLat, float centerLon,
                                       int32_t scaleX, int32_t scaleY) {
  if (!_waypoints || !renderer) return;
  int viewWidth = renderer->getWidth();
  int viewHeight = renderer->getHeight();
  int32_t centerLatMicro = (int32_t)(centerLat * 1000000);
  int32_t centerLonMicro = (int32_t)(centerLon * 1000000);
  
  for (int i = 0; i < MAX_WAYPOINTS; i++) {
    if (!_waypoints[i].active) continue;
    
    int32_t wpLatMicro = (int32_t)(_waypoints[i].lat * 1000000);
    int32_t wpLonMicro = (int32_t)(_waypoints[i].lon * 1000000);
    
    int16_t screenX, screenY;
    MapCore::geoToScreen(wpLatMicro, wpLonMicro, centerLatMicro, centerLonMicro,
                         scaleX, scaleY, viewWidth, viewHeight, screenX, screenY);
    
    // Only render if on screen
    if (screenX >= 0 && screenX < viewWidth && screenY >= 0 && screenY < viewHeight) {
      // Draw waypoint marker: X shape, or filled for selected target.
      // Marker size scales with viewport resolution (1 on the 128-wide OLED,
      // 2 on the 288-wide G2) so markers stay legible on denser targets.
      const int16_t mf = (viewWidth >= 256) ? 2 : 1;
      bool isTarget = (i == _selectedTarget);
      if (isTarget) {
        // Filled diamond for target
        MapFeatureStyle style = {LINE_SOLID, 1, MAP_SHADE_MAX, true};
        renderer->drawLine(screenX - 3 * mf, screenY, screenX, screenY - 3 * mf, style);
        renderer->drawLine(screenX, screenY - 3 * mf, screenX + 3 * mf, screenY, style);
        renderer->drawLine(screenX + 3 * mf, screenY, screenX, screenY + 3 * mf, style);
        renderer->drawLine(screenX, screenY + 3 * mf, screenX - 3 * mf, screenY, style);
      } else {
        // Small X for regular waypoints
        MapFeatureStyle style = {LINE_SOLID, 1, MAP_SHADE_MAX, true};
        renderer->drawLine(screenX - 2 * mf, screenY - 2 * mf, screenX + 2 * mf, screenY + 2 * mf, style);
        renderer->drawLine(screenX - 2 * mf, screenY + 2 * mf, screenX + 2 * mf, screenY - 2 * mf, style);
      }
    }
  }
}

// =============================================================================
// GPS Track Manager Implementation
// =============================================================================

namespace {
// State access is short and never calls the filesystem, renderer or commands.
// Lifecycle work uses a separate try-lock: reject overlapping/reentrant work
// rather than wait while a caller may already own a map or filesystem lock.
StaticSemaphore_t sTrackStateMutexStorage;
SemaphoreHandle_t sTrackStateMutex = xSemaphoreCreateMutexStatic(&sTrackStateMutexStorage);
StaticSemaphore_t sTrackOperationMutexStorage;
SemaphoreHandle_t sTrackOperationMutex = xSemaphoreCreateMutexStatic(&sTrackOperationMutexStorage);

class TrackStateGuard {
public:
  TrackStateGuard() { xSemaphoreTake(sTrackStateMutex, portMAX_DELAY); }
  ~TrackStateGuard() { xSemaphoreGive(sTrackStateMutex); }
  TrackStateGuard(const TrackStateGuard&) = delete;
  TrackStateGuard& operator=(const TrackStateGuard&) = delete;
};

class TrackOperationGuard {
public:
  TrackOperationGuard() : held(xSemaphoreTake(sTrackOperationMutex, 0) == pdTRUE) {}
  ~TrackOperationGuard() { if (held) xSemaphoreGive(sTrackOperationMutex); }
  explicit operator bool() const { return held; }
  TrackOperationGuard(const TrackOperationGuard&) = delete;
  TrackOperationGuard& operator=(const TrackOperationGuard&) = delete;
private:
  bool held;
};

GpsTrackBounds copyTrackMapBounds() {
  // Copy before taking the track lock. MapCore's lock order remains Map -> FS.
  MapCacheGuard mapGuard("gpstrack.bounds");
  GpsTrackBounds bounds = {};
  if (MapCore::hasValidMap()) {
    const auto& header = MapCore::getCurrentMap().header;
    bounds = {header.minLat / 1000000.0f, header.minLon / 1000000.0f,
              header.maxLat / 1000000.0f, header.maxLon / 1000000.0f, true};
  }
  return bounds;
}

TrackValidation validateTrackPoints(const GpsTrackPoint* points, int count,
                                    const GpsTrackBounds& mapBounds, float& coverage) {
  coverage = 0;
  if (!count) return TRACK_EMPTY;
  if (!mapBounds.valid) return TRACK_NO_MAP_LOADED;
  int inside = 0;
  for (int i = 0; i < count; ++i) {
    if (points[i].lat >= mapBounds.minLat && points[i].lat <= mapBounds.maxLat &&
        points[i].lon >= mapBounds.minLon && points[i].lon <= mapBounds.maxLon) ++inside;
  }
  coverage = inside * 100.0f / count;
  if (coverage > 90.0f) return TRACK_VALID;
  if (coverage >= 50.0f) return TRACK_PARTIAL;
  return TRACK_OUT_OF_BOUNDS;
}

bool copyTrackSnapshot(GpsTrackSnapshot& out, const GpsTrackPoint* points,
                       const GpsTrackStatus& status, int maxPoints) {
  out = GpsTrackSnapshot{};
  if (maxPoints < 0) return false;
  const int count = status.pointCount < maxPoints ? status.pointCount : maxPoints;
  if (count) {
    out.points.reset(static_cast<GpsTrackPoint*>(ps_alloc(
        count * sizeof(GpsTrackPoint), AllocPref::PreferPsram, "gps.snapshot")));
    if (!out.points) return false;
    memcpy(out.points.get(), points + status.pointCount - count, count * sizeof(GpsTrackPoint));
  }
  out.status = status;
  out.pointCount = count;
  return true;
}
}  // namespace

GpsTrackPoint* GpsTrackManager::_points = nullptr;
int GpsTrackManager::_pointCount = 0;
GpsTrackBounds GpsTrackManager::_bounds = {0, 0, 0, 0, false};
GpsTrackStats GpsTrackManager::_stats = {0, 0, 0, false};
EXT_RAM_BSS_ATTR char GpsTrackManager::_filename[256];
bool GpsTrackManager::_liveTracking = false;
uint32_t GpsTrackManager::_liveLogSessionId = 0;
uint32_t GpsTrackManager::_lastUpdateMs = 0;

// Haversine formula for distance between two GPS points (returns meters)
float GpsTrackManager::haversineDistance(float lat1, float lon1, float lat2, float lon2) {
  const float R = 6371000.0f;  // Earth radius in meters
  float dLat = (lat2 - lat1) * M_PI / 180.0f;
  float dLon = (lon2 - lon1) * M_PI / 180.0f;
  float lat1Rad = lat1 * M_PI / 180.0f;
  float lat2Rad = lat2 * M_PI / 180.0f;
  
  float a = sinf(dLat / 2) * sinf(dLat / 2) +
            cosf(lat1Rad) * cosf(lat2Rad) * sinf(dLon / 2) * sinf(dLon / 2);
  float c = 2 * atan2f(sqrtf(a), sqrtf(1 - a));
  
  return R * c;
}

// Calculate track statistics (total distance point-to-point, duration, avg speed)
GpsTrackStats GpsTrackManager::calculateStats(const GpsTrackPoint* points, int count) {
  GpsTrackStats stats = {};
  
  if (count < 2) return stats;
  
  // Sum distances between consecutive points
  for (int i = 1; i < count; i++) {
    float dist = haversineDistance(
      points[i-1].lat, points[i-1].lon,
      points[i].lat, points[i].lon
    );
    stats.totalDistanceM += dist;
  }
  
  // Duration from first to last point (using timestamps if available)
  if (points[count - 1].timestamp > points[0].timestamp) {
    stats.durationSec = (points[count - 1].timestamp - points[0].timestamp) / 1000.0f;
  } else {
    // Estimate based on point count and typical logging interval (1 second)
    stats.durationSec = (float)(count - 1);
  }
  
  // Average speed
  if (stats.durationSec > 0) {
    stats.avgSpeedMps = stats.totalDistanceM / stats.durationSec;
  }
  
  stats.valid = true;
  return stats;
}

bool GpsTrackManager::parseGpsLine(const char* line, float& lat, float& lon) {
  // Skip comment lines
  if (line[0] == '#') return false;
  
  // Skip signal loss/regain markers (contain "---" or "~~~")
  if (strstr(line, "SIGNAL_LOST") || strstr(line, "SIGNAL_REGAINED")) {
    return false;
  }
  
  // Try Format 1: General sensor log
  // "gps: lat=37.123456 lon=-122.123456 alt=10.5m speed=0.0kn sats=8 q=1"
  const char* latPtr = strstr(line, "lat=");
  const char* lonPtr = strstr(line, "lon=");
  
  if (latPtr && lonPtr) {
    lat = atof(latPtr + 4);
    lon = atof(lonPtr + 4);
  } else {
    // A general sensor-log line carries a "gps:" tag; reaching here means it had
    // no lat=/lon= (a no_fix reading), so reject it outright. Without this, the
    // CSV fallback below would blindly parse the first "<num>,<num>" on the line
    // — which in a multi-sensor log could be a comma-bearing co-logged sensor
    // (e.g. thermal "20.5,21.0,22.3"), injecting a bogus position. The dedicated
    // GPS-track CSV format has no "gps:" marker, so it is unaffected.
    if (strstr(line, "gps:")) return false;
    // Try Format 2: Dedicated GPS track CSV
    // "timestamp_ms,lat,lon,alt_m,speed_kn,satellites": the sensor log's row
    // stamp (UTC epoch ms when the clock was set, else uptime ms)
    // e.g., "1795357805123,0.000000,0.000000,10.5,0.0,8"
    char* endptr;
    
    // Skip the stamp (first field)
    const char* p = strchr(line, ',');
    if (!p) return false;
    p++;  // Skip comma
    
    // Check for signal markers (second field is "---" or "~~~")
    if (*p == '-' || *p == '~') return false;
    
    // Parse lat
    lat = strtof(p, &endptr);
    if (endptr == p || *endptr != ',') return false;
    p = endptr + 1;
    
    // Parse lon
    lon = strtof(p, &endptr);
    if (endptr == p) return false;
  }
  
  // Basic sanity check
  if (lat < -90.0f || lat > 90.0f || lon < -180.0f || lon > 180.0f) {
    return false;
  }
  
  return true;
}

GpsTrackBounds GpsTrackManager::calculateBounds(const GpsTrackPoint* points, int count) {
  GpsTrackBounds bounds = {};
  if (count == 0) {
    bounds.valid = false;
    return bounds;
  }
  
  bounds.minLat = points[0].lat;
  bounds.maxLat = points[0].lat;
  bounds.minLon = points[0].lon;
  bounds.maxLon = points[0].lon;
  
  for (int i = 1; i < count; i++) {
    if (points[i].lat < bounds.minLat) bounds.minLat = points[i].lat;
    if (points[i].lat > bounds.maxLat) bounds.maxLat = points[i].lat;
    if (points[i].lon < bounds.minLon) bounds.minLon = points[i].lon;
    if (points[i].lon > bounds.maxLon) bounds.maxLon = points[i].lon;
  }
  
  bounds.valid = true;
  return bounds;
}

bool GpsTrackManager::loadTrack(const char* filepath, String& errorMsg,
                                GpsTrackSnapshot& loaded, bool rejectOutOfBounds) {
  loaded = GpsTrackSnapshot{};
  GpsTrackStatus status;
  return loadTrackImpl(filepath, errorMsg, status, &loaded, rejectOutOfBounds);
}

bool GpsTrackManager::loadTrack(const char* filepath, String& errorMsg,
                                GpsTrackStatus& loaded, bool rejectOutOfBounds) {
  return loadTrackImpl(filepath, errorMsg, loaded, nullptr, rejectOutOfBounds);
}

bool GpsTrackManager::loadTrackImpl(const char* filepath, String& errorMsg,
                                    GpsTrackStatus& loaded, GpsTrackSnapshot* snapshot,
                                    bool rejectOutOfBounds) {
  loaded = GpsTrackStatus{};
  errorMsg = "";
  TrackOperationGuard operation;
  if (!operation) {
    errorMsg = "Another track operation is in progress";
    return false;
  }
  if (isLiveTracking()) {
    errorMsg = "Stop live tracking before loading another track";
    return false;
  }

  // Parse privately. Readers keep seeing the previous complete track until
  // the new points, metadata and result copy are all ready to publish.
  std::unique_ptr<GpsTrackPoint, decltype(&free)> pending(nullptr, &free);
  int count = 0;
  {
    FsLockGuard fsGuard("GpsTrackManager.loadTrack");
    if (!VFS::existsGuarded(filepath, currentAuthContext())) {
      errorMsg = "File not found";
      return false;
    }
    pending.reset(static_cast<GpsTrackPoint*>(ps_alloc(
        MAX_TRACK_POINTS * sizeof(GpsTrackPoint), AllocPref::PreferPsram, "gps.track")));
    if (!pending) {
      errorMsg = "Memory allocation failed";
      return false;
    }
    File f = VFS::openGuarded(filepath, "r", currentAuthContext());
    if (!f) {
      errorMsg = "Failed to open file";
      return false;
    }
    // Rows open with the class of the path they are read at.
    String classPath;
    if (!normalizeFsPath(String(filepath), classPath)) classPath = "";
    sealedlog::LineState lineKinds = sealedlog::stateFor(classPath.c_str());
    while (f.available() && count < MAX_TRACK_POINTS) {
      String line = f.readStringUntil('\n');
      line.trim();
      if (line.length() == 0) continue;
      // A track sealed at rest (every capture on the card, B11; on flash by
      // capturecrypt): the caller passed the guarded open above, so its rows
      // are revealed for parsing. A row this device cannot open parses as
      // nothing and is skipped, and so is a plain line in a sealed file:
      // only sealed rows are points there, whoever put the line in.
      const sealedlog::Line kind = captureCryptoRevealFileLine(classPath.c_str(), lineKinds, line);
      if (kind == sealedlog::Line::Unsealed || kind == sealedlog::Line::NewerSeal) continue;
      float lat, lon;
      if (!parseGpsLine(line.c_str(), lat, lon)) continue;
      // GPS logs often repeat the same fix at sub-1Hz intervals.
      if (count && pending.get()[count - 1].lat == lat && pending.get()[count - 1].lon == lon) continue;
      pending.get()[count++] = {lat, lon, 0};
    }
    f.close();
  }
  if (!count) {
    errorMsg = "No GPS data found in file";
    return false;
  }

  GpsTrackStatus status;
  status.pointCount = count;
  status.bounds = calculateBounds(pending.get(), count);
  status.stats = calculateStats(pending.get(), count);
  strlcpy(status.filename, filepath, sizeof(status.filename));
  status.validation = validateTrackPoints(pending.get(), count, copyTrackMapBounds(), status.coveragePercent);
  if (rejectOutOfBounds && status.validation == TRACK_OUT_OF_BOUNDS) {
    errorMsg = getValidationMessage(status.validation, status.coveragePercent);
    return false;
  }
  if (snapshot && !copyTrackSnapshot(*snapshot, pending.get(), status, MAX_TRACK_POINTS)) {
    errorMsg = "Memory allocation failed for track snapshot";
    return false;
  }
  {
    TrackStateGuard state;
    clearTrackLocked();
    _points = pending.release();
    _pointCount = count;
    _bounds = status.bounds;
    _stats = status.stats;
    strlcpy(_filename, status.filename, sizeof(_filename));
  }
  loaded = status;
  INFO_MAPSF("Loaded GPS track: %d points from %s", count, filepath);
  return true;
}

void GpsTrackManager::clearTrackLocked() {
  _liveTracking = false;
  _liveLogSessionId = 0;
  free(_points);
  _points = nullptr;
  _pointCount = 0;
  _bounds = {};
  _stats = {};
  _filename[0] = '\0';
  _lastUpdateMs = 0;
}

bool GpsTrackManager::clearTrack() {
  TrackOperationGuard operation;
  if (!operation) return false;
  TrackStateGuard state;
  if (isLiveTrackingLocked()) return false;
  clearTrackLocked();
  return true;
}

bool GpsTrackManager::deleteTrackFile(const char* filepath) {
  if (!filepath || filepath[0] != '/') return false;
  TrackOperationGuard operation;
  if (!operation) return false;
  {
    TrackStateGuard state;
    if (strcmp(_filename, filepath) == 0) {
      if (isLiveTrackingLocked()) return false;
      clearTrackLocked();
    }
  }
  FsLockGuard fsGuard("gpstrack.delete");
  return VFS::removeGuarded(filepath, currentAuthContext());
}

bool GpsTrackManager::hasTrack() {
  TrackStateGuard state;
  return _pointCount > 0;
}

GpsTrackStatus GpsTrackManager::readStatusLocked(const GpsTrackBounds& mapBounds) {
  GpsTrackStatus status;
  status.pointCount = _pointCount;
  status.bounds = _bounds;
  status.stats = _stats;
  strlcpy(status.filename, _filename, sizeof(status.filename));
  status.live = isLiveTrackingLocked();
  status.lastUpdateMs = _lastUpdateMs;
  status.validation = validateTrackPoints(_points, _pointCount, mapBounds, status.coveragePercent);
  return status;
}

GpsTrackStatus GpsTrackManager::readStatus() {
  const auto mapBounds = copyTrackMapBounds();
  TrackStateGuard state;
  return readStatusLocked(mapBounds);
}

bool GpsTrackManager::readSnapshot(GpsTrackSnapshot& out, int maxPoints) {
  const auto mapBounds = copyTrackMapBounds();
  TrackStateGuard state;
  return copyTrackSnapshot(out, _points, readStatusLocked(mapBounds), maxPoints);
}

bool GpsTrackManager::saveTrack(char* outPath, size_t outPathSize, int* savedPointCount) {
  if (savedPointCount) *savedPointCount = 0;
  if (!outPath || outPathSize == 0) return false;
  GpsTrackSnapshot snapshot;
  if (!readSnapshot(snapshot) || snapshot.pointCount == 0) return false;

  const char* dir = "/logging_captures/tracks";
  time_t now = time(nullptr);
  char timestamp[24];
  if (Clock::isValidEpoch(now)) {
    struct tm tmLocal;
    if (!localtime_r(&now, &tmLocal) ||
        !strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H-%M-%S", &tmLocal)) return false;
  } else {
    const int len = snprintf(timestamp, sizeof(timestamp), "%lu", millis());
    if (len < 0 || static_cast<size_t>(len) >= sizeof(timestamp)) return false;
  }

  char destination[96];
  const int pathLength = snprintf(destination, sizeof(destination), "%s/track-%s.csv", dir, timestamp);
  if (pathLength < 0 || static_cast<size_t>(pathLength) >= sizeof(destination) ||
      static_cast<size_t>(pathLength) >= outPathSize) return false;
  char temporary[sizeof(destination) + 4];
  const int tempLength = snprintf(temporary, sizeof(temporary), "%s.tmp", destination);
  if (tempLength < 0 || static_cast<size_t>(tempLength) >= sizeof(temporary)) return false;

  // Keep this system-owned export serialized through promotion and cleanup.
  // The owned point snapshot needs no track-state lock during filesystem I/O.
  // trusted: confined to the capture tree of the tier the track folder is on.
  const AuthContext sys = VFS::systemAuth(VFS::captureScopeFor(String(dir)), "gpstrack.save");
  {
    FsLockGuard fsGuard("gpstrack.save");
    if (!VFS::existsGuarded(dir, sys) && !VFS::mkdirGuarded(dir, sys)) return false;

    File file = VFS::openGuarded(temporary, "w", sys, true);
    bool complete = false;
    if (file && !file.isDirectory()) {
      static const char header[] = "# GPS Track\n# index,lat,lon\n";
      size_t expectedBytes = sizeof(header) - 1;
      complete = file.write(reinterpret_cast<const uint8_t*>(header), expectedBytes) == expectedBytes &&
                 !file.getWriteError();
      char line[64];
      for (int i = 0; complete && i < snapshot.pointCount; i++) {
        const int len = snprintf(line, sizeof(line), "%d,%.6f,%.6f", i,
                                 snapshot.points.get()[i].lat, snapshot.points.get()[i].lon);
        if (len < 0 || static_cast<size_t>(len) >= sizeof(line)) {
          complete = false;
          break;
        }
        size_t written = 0;
        complete = writeLineChecked(file, reinterpret_cast<const uint8_t*>(line), len, written);
        expectedBytes += static_cast<size_t>(len) + 1;
      }
      // File's flush/close do not report backend errors; check the completion
      // signals available before allowing the temporary to replace a saved track.
      file.flush();
      complete = complete && file.size() == expectedBytes && !file.getWriteError();
    }
    if (file) file.close();
    // This fixed capture path uses LittleFS, which supports rename-over-existing.
    // A same-second save still replaces the previous one, but only when complete.
    if (!complete || !VFS::renameGuarded(temporary, destination, sys)) {
      VFS::removeGuarded(temporary, sys);
      return false;
    }
  }

  memcpy(outPath, destination, static_cast<size_t>(pathLength) + 1);
  if (savedPointCount) *savedPointCount = snapshot.pointCount;
  INFO_MAPSF("Saved GPS track: %d points to %s", snapshot.pointCount, outPath);
  return true;
}

bool GpsTrackManager::isLiveTrackingLocked() {
  return _liveTracking && _liveLogSessionId != 0 &&
         sensorLogCurrentSessionId() == _liveLogSessionId;
}

bool GpsTrackManager::isLiveTracking() {
  TrackStateGuard state;
  return isLiveTrackingLocked();
}

const char* GpsTrackManager::startLiveTracking() {
#if !ENABLE_GPS_SENSOR
  return "Error: GPS support is not enabled in this build";
#else
  TrackOperationGuard operation;
  if (!operation) return "Error: Another track operation is in progress";
  if (isLiveTracking()) {
    return "Error: Live tracking is already running. Stop it first with 'gpstrack live stop' to restart it.";
  }
  if (gSensorLoggingRunning) return "Error: Stop the existing sensor log before starting a live track";
  if (gSettings.healthLoggingEnabled) return "Error: Disable health logging before starting a live track";
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  // Keep an imported/previous track intact if GPS or logger startup fails.
  // A newly allocated buffer is released automatically on every failure path.
  std::unique_ptr<GpsTrackPoint, decltype(&free)> pending(nullptr, &free);
  bool needsBuffer;
  {
    TrackStateGuard state;
    needsBuffer = !_points;
  }
  if (needsBuffer) {
    pending.reset((GpsTrackPoint*)ps_alloc(
        MAX_TRACK_POINTS * sizeof(GpsTrackPoint), AllocPref::PreferPsram, "gps.live"));
    if (!pending) return "Error: Cannot allocate live track buffer";
  }

  const char* result = cmd_gpsstart("");
  if (!result) return "Error: GPS startup returned no result";
  // An open GPS, or one whose start is already queued, is what the track
  // needs. opengps answers both with an Error (already running / already
  // queued), which is not a failure here; any other refusal (a stop still
  // pending) stays one. Same rule as gpslog.
  const bool gpsRefused = commandReplyIsFailure(result);
  const bool gpsAlreadyRunning = gpsRefused && gGpsRunning &&
                                 strstr(result, "already running") != nullptr;
  const bool gpsAlreadyQueued = gpsRefused && strstr(result, "already queued") != nullptr;
  if (gpsRefused && !gpsAlreadyRunning && !gpsAlreadyQueued) return result;
  // Command replies share a borrowed buffer.
  const String gpsStatus(gpsAlreadyRunning ? "GPS sensor already running"
                         : gpsAlreadyQueued ? "GPS sensor start already queued"
                                            : result);

  // A transient GPS-only TRACK capture at the literal path: the logger keeps
  // the user's saved session (path, interval, sensors, format) untouched and
  // restores its live values when this capture stops. gpslog instead creates
  // a dated session and enables boot auto-start.
  result = sensorLogStartLiveTrack("/logging_captures/tracks/live.csv", 1000);
  if (!result) return "Error: Sensor logger returned no result";
  if (commandReplyIsFailure(result)) return result;
  if (!commandReplyConfirms(result)) return "Error: Sensor logger did not confirm startup";

  const uint32_t sessionId = sensorLogCurrentSessionId();
  if (!sessionId) return "Error: Live track logger is no longer active";
  {
    TrackStateGuard state;
    if (pending) _points = pending.release();
    _pointCount = 0;
    _bounds = {};
    _stats = {};
    _lastUpdateMs = 0;
    strlcpy(_filename, "[LIVE]", sizeof(_filename));
    _liveLogSessionId = sessionId;
    _liveTracking = true;
  }
  INFO_MAPSF("Live tracking started");
  snprintf(getDebugBuffer(), 1024, "SUCCESS: Live track recording started\n  GPS: %s",
           gpsStatus.c_str());
  return getDebugBuffer();
#endif
}

const char* GpsTrackManager::stopLiveTracking() {
  TrackOperationGuard operation;
  if (!operation) return "Error: Another track operation is in progress";
  uint32_t sessionId;
  {
    TrackStateGuard state;
    // Never started, or already stopped: nothing to stop (the owner's
    // 2026-11-18 rule). A live track whose logger session another owner ended
    // is still live state here and is cleaned up below.
    if (!_liveTracking) {
#if ENABLE_GPS_SENSOR
      return "Error: Live tracking is not running. Start it with 'gpstrack live start'.";
#else
      return "Error: Live tracking is not running. This build has no GPS support to start it.";
#endif
    }
    _liveTracking = false;
    sessionId = _liveLogSessionId;
    _liveLogSessionId = 0;
    _bounds = calculateBounds(_points, _pointCount);
    _stats = calculateStats(_points, _pointCount);
  }
  // Stop only our capture, after releasing state access for readers.
  const bool stopped = sensorLogStopSession(sessionId);
  return stopped ? "SUCCESS: Live tracking stopped"
                 : "SUCCESS: Live tracking inactive; other logging left unchanged";
}

bool GpsTrackManager::appendPoint(float lat, float lon) {
  TrackStateGuard state;
  if (!isLiveTrackingLocked() || !_points) return false;
  if (_pointCount >= MAX_TRACK_POINTS) return false;
  
  // Skip if too close to last point (avoid clutter)
  if (_pointCount > 0) {
    float dist = haversineDistance(_points[_pointCount-1].lat, _points[_pointCount-1].lon, lat, lon);
    if (dist < 2.0f) return false;  // Less than 2 meters, skip
  }
  
  _points[_pointCount].lat = lat;
  _points[_pointCount].lon = lon;
  _points[_pointCount].timestamp = millis();
  _pointCount++;
  _lastUpdateMs = millis();
  
  // Update bounds incrementally
  if (_pointCount == 1) {
    _bounds.minLat = _bounds.maxLat = lat;
    _bounds.minLon = _bounds.maxLon = lon;
    _bounds.valid = true;
  } else {
    if (lat < _bounds.minLat) _bounds.minLat = lat;
    if (lat > _bounds.maxLat) _bounds.maxLat = lat;
    if (lon < _bounds.minLon) _bounds.minLon = lon;
    if (lon > _bounds.maxLon) _bounds.maxLon = lon;
  }
  
  // Update stats incrementally
  if (_pointCount >= 2) {
    float dist = haversineDistance(_points[_pointCount-2].lat, _points[_pointCount-2].lon, lat, lon);
    _stats.totalDistanceM += dist;
    _stats.durationSec = (_points[_pointCount-1].timestamp - _points[0].timestamp) / 1000.0f;
    if (_stats.durationSec > 0) {
      _stats.avgSpeedMps = _stats.totalDistanceM / _stats.durationSec;
    }
    _stats.valid = true;
  }
  
  return true;
}

String GpsTrackManager::getValidationMessage(TrackValidation result, float coverage) {
  char msg[128];
  
  switch (result) {
    case TRACK_VALID:
      snprintf(msg, sizeof(msg), "Track valid (%.0f%% visible)", coverage);
      break;
    case TRACK_PARTIAL:
      snprintf(msg, sizeof(msg), "Warning: Only %.0f%% of track visible on map", coverage);
      break;
    case TRACK_OUT_OF_BOUNDS:
      snprintf(msg, sizeof(msg), "Error: Track outside map bounds (%.0f%% visible)", coverage);
      break;
    case TRACK_NO_MAP_LOADED:
      strlcpy(msg, "Error: No map loaded for validation", sizeof(msg));
      break;
    case TRACK_EMPTY:
      strlcpy(msg, "Error: No track loaded", sizeof(msg));
      break;
    default:
      strlcpy(msg, "Unknown validation status", sizeof(msg));
  }
  
  return msg;
}

int GpsTrackManager::copyPoints(GpsTrackPoint* dst, int cap) {
  if (!dst || cap <= 0) return 0;
  TrackStateGuard state;
  const int count = _pointCount < cap ? _pointCount : cap;
  if (count) memcpy(dst, _points + _pointCount - count, count * sizeof(GpsTrackPoint));
  return count;
}

void GpsTrackManager::renderTrack(MapRenderer* renderer,
                                   float centerLat, float centerLon,
                                   int32_t scaleX, int32_t scaleY) {
  if (!renderer || !hasTrack()) return;
  // The map render task is this function's only caller, so one reusable PSRAM
  // copy sized for the point cap replaces a full-track allocation per frame.
  // It is kept once a track has been drawn; a failed allocation is retried on
  // the next frame and reported instead of silently drawing nothing.
  static GpsTrackPoint* points = nullptr;
  if (!points) {
    points = static_cast<GpsTrackPoint*>(ps_alloc(
        MAX_TRACK_POINTS * sizeof(GpsTrackPoint), AllocPref::PreferPsram, "gps.render"));
    if (!points) {
      ERROR_MAPSF("Track render buffer unavailable (%u bytes)",
                  (unsigned)(MAX_TRACK_POINTS * sizeof(GpsTrackPoint)));
      return;
    }
  }
  const int pointCount = copyPoints(points, MAX_TRACK_POINTS);
  if (pointCount < 2) return;

  int viewWidth = renderer->getWidth();
  int viewHeight = renderer->getHeight();
  int32_t centerLatMicro = (int32_t)(centerLat * 1000000);
  int32_t centerLonMicro = (int32_t)(centerLon * 1000000);
  
  // Track style: dotted line to distinguish from roads; overlay shade so the
  // track stays visible over every map feature (max-write)
  MapFeatureStyle trackStyle = {LINE_DOTTED, 2, MAP_SHADE_MAX, true};
  
  // Suppress physically-impossible jumps between consecutive fixes: a stitched
  // day can place two valid but far-apart fixes next to each other across a GPS
  // dropout (parked, signal lost, or a reboot between sessions), and drawing
  // that segment throws a line clear across the map. Anything over 5 miles at
  // this sample rate can't be real, so that one segment is skipped — the rest
  // of the track stays connected. Equirectangular metres with cosLat fixed at
  // the view centre, compared squared, so there is no per-point sqrt/trig.
  const float kMetersPerDeg   = 111320.0f;
  const float cosLat          = cosf(centerLat * 0.017453292519943295f);
  const float kMaxSegMeters   = 5.0f * 1609.344f;  // 5 miles
  const float kMaxSegMeters2  = kMaxSegMeters * kMaxSegMeters;

  // Draw track as connected line segments
  int16_t prevX = -1, prevY = -1;
  bool prevValid = false;

  for (int i = 0; i < pointCount; i++) {
    int32_t latMicro = (int32_t)(points[i].lat * 1000000);
    int32_t lonMicro = (int32_t)(points[i].lon * 1000000);

    int16_t screenX, screenY;
    MapCore::geoToScreen(latMicro, lonMicro, centerLatMicro, centerLonMicro,
                         scaleX, scaleY, viewWidth, viewHeight, screenX, screenY);

    // Check if point is on screen (with margin)
    bool onScreen = (screenX >= -10 && screenX < viewWidth + 10 &&
                     screenY >= -10 && screenY < viewHeight + 10);

    bool tooLong = false;
    if (i > 0) {
      float dLatM = (points[i].lat - points[i - 1].lat) * kMetersPerDeg;
      float dLonM = (points[i].lon - points[i - 1].lon) * kMetersPerDeg * cosLat;
      tooLong = (dLatM * dLatM + dLonM * dLonM) > kMaxSegMeters2;
    }

    if (onScreen && prevValid && !tooLong) {
      renderer->drawLine(prevX, prevY, screenX, screenY, trackStyle);
    }

    prevX = screenX;
    prevY = screenY;
    prevValid = onScreen;
  }
  
  // Draw start marker (small circle)
  if (pointCount > 0) {
    int32_t startLatMicro = (int32_t)(points[0].lat * 1000000);
    int32_t startLonMicro = (int32_t)(points[0].lon * 1000000);
    int16_t startX, startY;
    MapCore::geoToScreen(startLatMicro, startLonMicro, centerLatMicro, centerLonMicro,
                         scaleX, scaleY, viewWidth, viewHeight, startX, startY);
    
    if (startX >= 0 && startX < viewWidth && startY >= 0 && startY < viewHeight) {
      MapFeatureStyle markerStyle = {LINE_SOLID, 1, MAP_SHADE_MAX, true};
      // Draw small circle for start
      renderer->drawLine(startX - 2, startY, startX + 2, startY, markerStyle);
      renderer->drawLine(startX, startY - 2, startX, startY + 2, markerStyle);
    }
  }
  
  // Draw end marker (small square)
  if (pointCount > 1) {
    int32_t endLatMicro = (int32_t)(points[pointCount - 1].lat * 1000000);
    int32_t endLonMicro = (int32_t)(points[pointCount - 1].lon * 1000000);
    int16_t endX, endY;
    MapCore::geoToScreen(endLatMicro, endLonMicro, centerLatMicro, centerLonMicro,
                         scaleX, scaleY, viewWidth, viewHeight, endX, endY);
    
    if (endX >= 0 && endX < viewWidth && endY >= 0 && endY < viewHeight) {
      MapFeatureStyle markerStyle = {LINE_SOLID, 1, MAP_SHADE_MAX, true};
      // Draw small square for end
      renderer->drawLine(endX - 2, endY - 2, endX + 2, endY - 2, markerStyle);
      renderer->drawLine(endX + 2, endY - 2, endX + 2, endY + 2, markerStyle);
      renderer->drawLine(endX + 2, endY + 2, endX - 2, endY + 2, markerStyle);
      renderer->drawLine(endX - 2, endY + 2, endX - 2, endY - 2, markerStyle);
    }
  }
}

const char* cmd_gpstrack(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  String sub = a.arg(0);
  sub.toLowerCase();

  if (sub == "live") {
    if (a.unterminatedQuote() || a.count() != 2) return "Error: Usage: gpstrack live <start|stop|toggle>";
    String action = a.arg(1);
    action.toLowerCase();
    // Live tracking is logging: administrators start and stop it.
    if (!currentExecIsAdmin()) return kCommandReplyLoggingAdminRequired;
    if (action == "start") return GpsTrackManager::startLiveTracking();
    if (action == "stop") return GpsTrackManager::stopLiveTracking();
    if (action == "toggle") {
      return GpsTrackManager::isLiveTracking()
          ? GpsTrackManager::stopLiveTracking() : GpsTrackManager::startLiveTracking();
    }
    return "Error: Usage: gpstrack live <start|stop|toggle>";
  }

  if (sub.length() == 0 || sub == "status") {
    const auto status = GpsTrackManager::readStatus();
    if (status.live) {
      snprintf(buf, 1024, "Live GPS track recording active\nPoints: %d%s",
               status.pointCount, status.pointCount ? "" : " (waiting for GPS fix)");
      return buf;
    }
    if (!status.pointCount) {
      cliHint("to load a track, use 'gpstrack load <filepath>'");
      return "No GPS track loaded";
    }
    const auto& bounds = status.bounds;
    const String message = GpsTrackManager::getValidationMessage(status.validation, status.coveragePercent);
    snprintf(buf, 1024,
             "GPS Track: %s\nPoints: %d\nBounds: %.5f,%.5f to %.5f,%.5f\n%s",
             status.filename, status.pointCount, bounds.minLat, bounds.minLon,
             bounds.maxLat, bounds.maxLon, message.c_str());
    return buf;
  }

  if (sub == "load") {
    if (!a.hasMinArgs(2)) return "Error: invalid arguments — Usage: gpstrack load <filepath>";
    String errorMsg;
    GpsTrackStatus loaded;
    if (GpsTrackManager::loadTrack(a.arg(1).c_str(), errorMsg, loaded, true)) {
      const String message = GpsTrackManager::getValidationMessage(
          loaded.validation, loaded.coveragePercent);
      snprintf(buf, 1024, "Loaded %d GPS points\n%s", loaded.pointCount, message.c_str());
    } else if (commandReplyIsError(errorMsg.c_str())) {
      // Validation refusals are already complete replies (the OLED toast
      // shows the same text); do not stack a second status prefix on them.
      strlcpy(buf, errorMsg.c_str(), 1024);
    } else {
      snprintf(buf, 1024, "Error: Failed to load track: %s", errorMsg.c_str());
    }
    return buf;
  }

  if (sub == "clear") {
    if (!GpsTrackManager::clearTrack()) return "Error: Track busy; stop live tracking or retry after the current operation";
    return kGpsTrackReplyCleared;
  }

  return "Error: invalid arguments — Usage: gpstrack [status|load <filepath>|clear|live <start|stop|toggle>]";
}

// Stitch several GPS/sensor capture logs into one file, in the given order, so
// a day split across multiple files (e.g. by power loss) can be loaded as a
// single track. Args: "<output>" "<in1>" "<in2>" ... — output first, then the
// inputs front-to-back. A newline boundary is guaranteed after each file so a
// torn last line from a power cut can't fuse into the next file's first line.
const char* cmd_gpstrackmerge(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  if (a.count() < 2) {
    return "Error: invalid arguments — Usage: gpstrackmerge \"<output>\" \"<in1>\" \"<in2>\" [...] "
           "(output first, then inputs in stitch order; max 9 inputs)";
  }
  // The parser stops at ten tokens (1 output + 9 inputs); text left after the
  // tenth is an input that would be dropped without a word (healthlogmerge twin).
  if (a.count() == 10 && a.remaining(9).length() > 0) {
    return "Error: Too many inputs. Merge at most 9 files per call.";
  }

  // Output (arg 0): a bare name lands in /logging_captures/tracks/ so the map
  // page's track picker finds it; ensure a log-ish extension.
  String outName;
  const char* qerr = requireQuotedToken(a, 0, outName);
  if (qerr) return qerr;
  String outPath = outName;
  if (!outPath.startsWith("/")) outPath = "/logging_captures/tracks/" + outPath;
  if (!(outPath.endsWith(".log") || outPath.endsWith(".csv") || outPath.endsWith(".txt")))
    outPath += ".log";

  String normalizedOutput;
  if (!normalizeFsPath(outPath, normalizedOutput)) return "Error: invalid output path";
  outPath = normalizedOutput;
  if (outPath != normalizedOutput) return "Error: output path allocation failed";
  String temporary = outPath;
  String backup = outPath;
  if (temporary.length() != outPath.length() || !temporary.concat(".tmp") ||
      backup.length() != outPath.length() || !backup.concat(".bak"))
    return "Error: output path allocation failed";

  const AuthContext& ctx    = currentAuthContext();
  // SCOPED — same reasoning as healthlogmerge's sysCtx: an unscoped system
  // identity bypasses pathWithinScope entirely and inherits PERM_ALL on rules
  // where admins are read-only. This is the UI-reachable twin (the Maps page
  // builds this command), so it matters more than the sensor-side clone.
  const AuthContext  sysCtx = VFS::systemAuth(VFS::captureScopeFor(outPath), "gps.stitch");
  FsLockGuard fsGuard("gpstrackmerge");

  // Validate every input up front (quoted, exists, not the output) so a bad
  // argument never leaves a half-written output behind.
  for (int i = 1; i < a.count(); i++) {
    String requested, in;
    const char* e = requireQuotedPath(a, i, requested);
    if (e) return e;
    if (!normalizeFsPath(requested, in)) return "Error: input not found (invalid path)";
    if (in == outPath) return "Error: an input file is the same as the output";
    if (in == temporary || in == backup) return "Error: input conflicts with output staging paths";
    if (!VFS::existsGuarded(in, ctx)) {
      snprintf(buf, 1024, "Error: input not found: %s", in.c_str());
      return buf;
    }
  }

  // Keep output and its staging files inside the authorized capture tree.
  if (!VFS::pathInCaptureTree(outPath)) {
    snprintf(buf, 1024,
             "Error: output must be inside %s (or its /sd mirror) — got %s",
             VFS::Scopes::CAPTURES, outPath.c_str());
    return buf;
  }

  VFS::mkdirGuarded("/logging_captures", sysCtx);
  VFS::mkdirGuarded("/logging_captures/tracks", sysCtx);

  // A temporary already at this name is the leftover of an interrupted run:
  // this command owns the name and holds the filesystem lock for its whole
  // run, so "w" simply truncates it. The previous output stays until promotion.
  File out = VFS::openGuarded(temporary, "w", sysCtx, true);
  if (!out || out.isDirectory()) {
    if (out) out.close();
    VFS::removeGuarded(temporary, sysCtx);
    snprintf(buf, 1024,
             "Error: cannot create output: %s (parent missing, filesystem full, "
             "or path not writable)", outPath.c_str());
    return buf;
  }

  unsigned long totalBytes = 0;
  int filesDone = 0;
  for (int i = 1; i < a.count(); i++) {
    String requested, in;
    requireQuotedPath(a, i, requested);  // re-derive the validated path
    if (!normalizeFsPath(requested, in)) {
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      return "Error: input path unavailable";
    }
    File f = VFS::openGuarded(in, "r", ctx);
    if (!f || f.isDirectory()) {
      if (f) f.close();
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024, "Error: cannot open input: %s", in.c_str());
      return buf;
    }
    uint8_t lastByte = (uint8_t)'\n';
    const size_t expectedInputBytes = f.size() - f.position();
    const unsigned long beforeCopy = totalBytes;
    bool copied = copyFileContents(f, out, totalBytes, lastByte) &&
                  totalBytes - beforeCopy == expectedInputBytes;
    f.close();
    if (copied && lastByte != (uint8_t)'\n') {
      copied = out.write((uint8_t)'\n') == 1;
      if (copied) totalBytes++;
    }
    if (!copied) {
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024, "Error: write failed (filesystem full?) after %lu bytes to %s",
               totalBytes, outPath.c_str());
      return buf;
    }
    filesDone++;
  }
  out.flush();
  const bool complete = !out.getWriteError() && out.size() == totalBytes;
  out.close();
  if (!complete || !VFS::replaceFileGuarded(temporary, outPath, sysCtx)) {
    VFS::removeGuarded(temporary, sysCtx);
    snprintf(buf, 1024, "Error: could not complete output: %s (check .bak on SD after a failed restore)", outPath.c_str());
    return buf;
  }

  snprintf(buf, 1024,
           "Stitched %d files into %s (%lu bytes). Load it: gpstrack load \"%s\"",
           filesDone, outPath.c_str(), totalBytes, outPath.c_str());
  return buf;
}

const char* cmd_waypoint(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  String sub = a.arg(0);
  sub.toLowerCase();

  if (sub.length() == 0 || sub == "list") {
    int offset = snprintf(buf, 1024, "Waypoints (%d/%d):\n",
                          WaypointManager::getActiveCount(), MAX_WAYPOINTS);
    int target = WaypointManager::getSelectedTarget();
    for (int i = 0; i < MAX_WAYPOINTS && offset < 900; i++) {
      const Waypoint* wp = WaypointManager::getWaypoint(i);
      if (wp) {
        offset += snprintf(buf + offset, 1024 - offset, "  %d%s: %s (%.5f, %.5f)\n",
                           i, (i == target) ? "*" : "", wp->name, wp->lat, wp->lon);
      }
    }
    return buf;
  }

  if (sub == "add") {
    if (!a.hasMinArgs(3)) return "Error: invalid arguments — Usage: waypoint add <lat> <lon> [name]";
    float lat = 0.0f, lon = 0.0f;
    if (!parseFloatArg(a.arg(1), -90.0, 90.0, lat) || !parseFloatArg(a.arg(2), -180.0, 180.0, lon)) {
      return "Error: Latitude and longitude must be decimal degrees (-90..90, -180..180). "
             "Example: waypoint add 47.6062 -122.3321 Home.";
    }
    // One token is taken as parsed (a quoted name loses its quotes, as the
    // name lookups read it); several words are taken as typed.
    String name = !a.has(3) ? String("WP") : (a.count() == 4 ? a.arg(3) : a.remaining(2));
    if (name.length() == 0) name = "WP";
    int idx = WaypointManager::addWaypoint(lat, lon, name.c_str());
    if (idx >= 0) {
      // waypointAddedIndex() reads the index back from this line.
      snprintf(buf, 1024, "Added waypoint %d: %s", idx, name.c_str());
    } else if (idx == WaypointManager::kNotSaved) {
      return "Error: Waypoint not saved (no map loaded or write failed)";
    } else {
      return "Error: No free waypoint slots";
    }
    return buf;
  }

  if (sub == "del") {
    if (!a.hasMinArgs(2)) return "Error: invalid arguments — Usage: waypoint del <index>";
    int idx = 0;
    if (!parseIntArg(a.arg(1), idx)) return kCommandReplyNotANumber;
    if (!WaypointManager::getWaypoint(idx)) return "Error: Invalid waypoint index";
    if (WaypointManager::deleteWaypoint(idx)) {
      snprintf(buf, 1024, "Deleted waypoint %d", idx);
    } else {
      return "Error: Waypoint deletion not saved (no map loaded or write failed)";
    }
    return buf;
  }

  if (sub == "goto") {
    if (!a.hasMinArgs(2)) return "Error: invalid arguments — Usage: waypoint goto <index>";
    int idx = 0;
    if (!parseIntArg(a.arg(1), idx)) return kCommandReplyNotANumber;
    const Waypoint* wp = WaypointManager::getWaypoint(idx);
    if (wp) {
      // The target is set in memory even when the file could not be written.
      const bool saved = WaypointManager::selectTarget(idx);
      snprintf(buf, 1024, "Navigation target: %s%s", wp->name,
               saved ? "" : " (not saved: no map loaded or write failed)");
    } else {
      return "Error: Invalid waypoint index";
    }
    return buf;
  }

  if (sub == "clearall") {
    if (!WaypointManager::clearAll()) {
      return "Error: Waypoints not cleared (no map loaded or write failed). Load the map and retry.";
    }
    return "All waypoints cleared";
  }

  if (sub == "clear") {
    const bool hadTarget = WaypointManager::getSelectedTarget() >= 0;
    if (!WaypointManager::selectTarget(-1) && hadTarget) {
      return "Navigation target cleared (not saved: no map loaded or write failed)";
    }
    return "Navigation target cleared";
  }

  if (sub == "rename") {
    if (!a.hasMinArgs(3)) return "Error: invalid arguments — Usage: waypoint rename <index> <name>";
    int idx = 0;
    if (!parseIntArg(a.arg(1), idx)) return kCommandReplyNotANumber;
    String name = a.remaining(1);  // everything after the index arg
    switch (WaypointManager::setName(idx, name.c_str())) {
      case WaypointManager::Change::Ok:
        snprintf(buf, 1024, "Renamed waypoint %d: %s", idx, name.c_str());
        break;
      case WaypointManager::Change::NotSaved:
        return WaypointManager::kReplyChangeNotSaved;
      case WaypointManager::Change::Invalid:
        return "Error: Invalid waypoint index";
    }
    return buf;
  }

  if (sub == "notes") {
    if (!a.hasMinArgs(3)) return "Error: invalid arguments — Usage: waypoint notes <index> <notes>";
    int idx = 0;
    if (!parseIntArg(a.arg(1), idx)) return kCommandReplyNotANumber;
    String notes = a.remaining(1);  // everything after the index arg
    switch (WaypointManager::setNotes(idx, notes.c_str())) {
      case WaypointManager::Change::Ok:
        snprintf(buf, 1024, "Set notes for waypoint %d", idx);
        break;
      case WaypointManager::Change::NotSaved:
        return WaypointManager::kReplyChangeNotSaved;
      case WaypointManager::Change::Invalid:
        return "Error: Invalid waypoint index";
    }
    return buf;
  }

  return "Error: invalid arguments — Usage: waypoint [list|add|del|goto|clear|clearall|rename|notes]";
}

int waypointAddedIndex(const char* reply) {
  static const char kLead[] = "Added waypoint ";
  const char* text = commandReplyBody(reply);
  if (strncmp(text, kLead, sizeof(kLead) - 1) != 0) return -1;
  const char* digits = text + sizeof(kLead) - 1;
  if (*digits < '0' || *digits > '9') return -1;
  char* end = nullptr;
  const long index = strtol(digits, &end, 10);
  if (*end != ':' || index >= MAX_WAYPOINTS) return -1;
  return (int)index;
}

// Link a file to a waypoint by GPS coordinates (creates waypoint if needed, or finds nearest)
const char* cmd_waypointfile(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  if (!a.hasMinArgs(2)) {
    return "Error: invalid arguments — Usage: waypointfile \"<file>\" <wpName>\n   or: waypointfile \"<file>\" <lat> <lon> [wpName]";
  }

  String filePathStr;
  const char* qerr = requireQuotedToken(a, 0, filePathStr);
  if (qerr) return qerr;
  char filepath[WAYPOINT_FILE_PATH_LEN];
  strlcpy(filepath, filePathStr.c_str(), sizeof(filepath));

  // Determine format: a number in arg(1) with a further token is a latitude.
  const String& arg1 = a.arg(1);
  float lat = 0.0f;
  bool hasLatLon = parseFloatArg(arg1, lat) && a.hasMinArgs(3);

  if (hasLatLon) {
    // Format: <filepath> <lat> <lon> [wpName]
    float lon = 0.0f;
    if (!parseFloatArg(a.arg(2), lon)) {
      return "Error: Longitude is not a decimal number. "
             "Example: waypointfile \"/photos/a.jpg\" 47.6062 -122.3321 Cabin.";
    }
    if (lat < -90.0f || lat > 90.0f || lon < -180.0f || lon > 180.0f) {
      return "Error: Latitude and longitude must be decimal degrees (-90..90, -180..180).";
    }
    char wpName[WAYPOINT_NAME_LEN] = "";
    strlcpy(wpName, a.arg(3).c_str(), sizeof(wpName));

    if (!VFS::existsGuarded(filepath, currentAuthContext())) {
      snprintf(buf, 1024, "Error: File not found: %s", filepath);
      return buf;
    }

    int wpIndex = -1;
    bool created = false;
    if (wpName[0]) {
      wpIndex = WaypointManager::findWaypointByName(wpName);
      if (wpIndex < 0) {
        wpIndex = WaypointManager::addWaypoint(lat, lon, wpName);
        if (wpIndex == WaypointManager::kNotSaved) {
          return "Error: Waypoint not saved (no map loaded or write failed)";
        }
        if (wpIndex < 0) return "Error: No free waypoint slots";
        created = true;
      }
    } else {
      // Find nearest waypoint within ~100m
      float minDist = 100.0f;
      for (int i = 0; i < MAX_WAYPOINTS; i++) {
        const Waypoint* wp = WaypointManager::getWaypoint(i);
        if (wp) {
          float dlat = (wp->lat - lat) * 111320.0f;
          float dlon = (wp->lon - lon) * 111320.0f * cosf(lat * M_PI / 180.0f);
          float dist = sqrtf(dlat * dlat + dlon * dlon);
          if (dist < minDist) {
            minDist = dist;
            wpIndex = i;
          }
        }
      }
      if (wpIndex < 0) return "Error: No nearby waypoint. Provide a name to create one.";
    }

    const WaypointManager::Change linked = WaypointManager::addFile(wpIndex, filepath);
    if (linked == WaypointManager::Change::Ok) {
      const Waypoint* wp = WaypointManager::getWaypoint(wpIndex);
      if (created) {
        snprintf(buf, 1024, "Created waypoint '%s' at %.5f, %.5f and linked %s (%d files)",
                 wp ? wp->name : wpName, lat, lon, filepath,
                 WaypointManager::getFileCount(wpIndex));
      } else {
        snprintf(buf, 1024, "Linked %s to '%s' (%d files)",
                 filepath, wp ? wp->name : "?", WaypointManager::getFileCount(wpIndex));
      }
    } else if (linked == WaypointManager::Change::NotSaved) {
      return WaypointManager::kReplyChangeNotSaved;
    } else {
      const Waypoint* wp = WaypointManager::getWaypoint(wpIndex);
      if (wp && wp->fileCount >= MAX_WAYPOINT_FILES) {
        snprintf(buf, 1024, "Error: '%s' has max files (%d)", wp->name, MAX_WAYPOINT_FILES);
      } else {
        return "Error: Failed to link (already linked?)";
      }
    }
    return buf;
  }

  // Format: <filepath> <wpName>
  char wpNameOnly[WAYPOINT_NAME_LEN];
  strlcpy(wpNameOnly, arg1.c_str(), sizeof(wpNameOnly));

  if (!VFS::existsGuarded(filepath, currentAuthContext())) {
    snprintf(buf, 1024, "Error: File not found: %s", filepath);
    return buf;
  }

  int wpIndex = WaypointManager::findWaypointByName(wpNameOnly);
  if (wpIndex < 0) {
    snprintf(buf, 1024, "Error: Waypoint not found: %s", wpNameOnly);
    return buf;
  }

  const WaypointManager::Change linked = WaypointManager::addFile(wpIndex, filepath);
  if (linked == WaypointManager::Change::Ok) {
    snprintf(buf, 1024, "Linked %s to '%s' (%d files)",
             filepath, wpNameOnly, WaypointManager::getFileCount(wpIndex));
  } else if (linked == WaypointManager::Change::NotSaved) {
    return WaypointManager::kReplyChangeNotSaved;
  } else {
    const Waypoint* wp = WaypointManager::getWaypoint(wpIndex);
    if (wp && wp->fileCount >= MAX_WAYPOINT_FILES) {
      snprintf(buf, 1024, "Error: '%s' has max files (%d)", wpNameOnly, MAX_WAYPOINT_FILES);
    } else {
      return "Error: Failed to link (already linked?)";
    }
  }
  return buf;
}

// List or remove files from a waypoint
const char* cmd_waypointfiles(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  if (!a.hasMinArgs(1)) return "Error: invalid arguments — Usage: waypointfiles <wpName> [del <index>]";

  const String& wpName = a.arg(0);
  int wpIndex = WaypointManager::findWaypointByName(wpName.c_str());
  if (wpIndex < 0) {
    snprintf(buf, 1024, "Error: Waypoint not found: %s", wpName.c_str());
    return buf;
  }

  // Delete action: waypointfiles <wpName> del <index>
  if (a.arg(1).equalsIgnoreCase("del")) {
    if (!a.hasMinArgs(3)) return "Error: invalid arguments — Usage: waypointfiles <wpName> del <index>";
    int fileIdx = 0;
    if (!parseIntArg(a.arg(2), fileIdx)) return kCommandReplyNotANumber;
    switch (WaypointManager::removeFile(wpIndex, fileIdx)) {
      case WaypointManager::Change::Ok:
        snprintf(buf, 1024, "Removed file %d from '%s'", fileIdx, wpName.c_str());
        break;
      case WaypointManager::Change::NotSaved:
        return WaypointManager::kReplyChangeNotSaved;
      case WaypointManager::Change::Invalid:
        snprintf(buf, 1024, "Error: Invalid file index %d for '%s'", fileIdx, wpName.c_str());
        break;
    }
    return buf;
  }
  // Any other second word is not a listing request.
  if (a.has(1)) return "Error: invalid arguments — Usage: waypointfiles <wpName> [del <index>]";

  // List files
  int count = WaypointManager::getFileCount(wpIndex);
  if (count == 0) {
    snprintf(buf, 1024, "Waypoint '%s' has no files", wpName.c_str());
    return buf;
  }

  int offset = snprintf(buf, 1024, "Files for '%s' (%d):\n", wpName.c_str(), count);
  for (int i = 0; i < count && offset < 900; i++) {
    const char* file = WaypointManager::getFile(wpIndex, i);
    if (file) {
      offset += snprintf(buf + offset, 1024 - offset, "  %d: %s\n", i, file);
    }
  }
  return buf;
}

bool isMapFileByMagic(const String& fullPath) {
  FsLockGuard guard("maps.magic");
  File f = VFS::openGuarded(fullPath, "r", currentAuthContext());
  if (!f) return false;
  char magic[4] = {0};
  size_t rd = f.read((uint8_t*)magic, 4);
  f.close();
  return (rd == 4 && memcmp(magic, "HWMP", 4) == 0);
}

static String mapBaseNameNoExt(const String& filename) {
  String base = filename;
  if (base.startsWith("/")) {
    int lastSlash = base.lastIndexOf('/');
    if (lastSlash >= 0) base = base.substring(lastSlash + 1);
  }
  if (base.endsWith(".hwmap")) base = base.substring(0, base.length() - 6);
  return base;
}

bool organizeMapFromAnyPath(const String& srcPath, String& outErr) {
  int lastSlash = srcPath.lastIndexOf('/');
  String fileName = (lastSlash >= 0) ? srcPath.substring(lastSlash + 1) : srcPath;
  String base = mapBaseNameNoExt(fileName);
  if (base.length() == 0) { outErr = "empty_base"; return false; }
  if (!VFS::existsGuarded(srcPath, currentAuthContext())) { outErr = "src_missing"; return false; }
  if (!isMapFileByMagic(srcPath)) { outErr = "not_map_file"; return false; }
  if (!VFS::existsGuarded("/maps", currentAuthContext())) {
    if (!VFS::mkdirGuarded("/maps", currentAuthContext())) { outErr = "maps_mkdir_failed"; return false; }
  }
  char dstDir[64], dstMap[96];
  snprintf(dstDir, sizeof(dstDir), "/maps/%s", base.c_str());
  snprintf(dstMap, sizeof(dstMap), "%s/%s.hwmap", dstDir, base.c_str());
  if (srcPath == dstMap) { outErr = "already_organized"; return false; }
  if (!VFS::existsGuarded(dstDir, currentAuthContext())) {
    if (!VFS::mkdirGuarded(dstDir, currentAuthContext())) { outErr = "mkdir_failed"; return false; }
  }
  if (VFS::existsGuarded(dstMap, currentAuthContext())) { outErr = "dst_exists"; return false; }
  if (!VFS::renameGuarded(srcPath, dstMap, currentAuthContext())) { outErr = "rename_failed"; return false; }
  return true;
}

bool tryOrganizeLegacyWaypointsAtRoot(const String& wpFileName, String& outErr) {
  if (!wpFileName.startsWith("waypoints_") || !wpFileName.endsWith(".json")) { outErr = "not_waypoints"; return false; }
  if (wpFileName.indexOf('/') >= 0) { outErr = "invalid_name"; return false; }
  String mapFileName = wpFileName.substring(10, wpFileName.length() - 5);
  String base = mapFileName.endsWith(".hwmap") ? mapFileName.substring(0, mapFileName.length() - 6) : mapFileName;
  if (base.length() == 0) { outErr = "empty_base"; return false; }
  char srcWp[96];
  snprintf(srcWp, sizeof(srcWp), "/maps/%s", wpFileName.c_str());
  if (!VFS::existsGuarded(srcWp, currentAuthContext())) { outErr = "src_missing"; return false; }
  char dstDir[64], dstWp[128];
  snprintf(dstDir, sizeof(dstDir), "/maps/%s", base.c_str());
  snprintf(dstWp, sizeof(dstWp), "%s/%s", dstDir, wpFileName.c_str());
  if (!VFS::existsGuarded(dstDir, currentAuthContext())) { outErr = "dst_dir_missing"; return false; }
  if (VFS::existsGuarded(dstWp, currentAuthContext())) { outErr = "dst_exists"; return false; }
  if (!VFS::renameGuarded(srcWp, dstWp, currentAuthContext())) { outErr = "rename_failed"; return false; }
  return true;
}

// Append "name(reason)" to a bounded diagnostics string so maporganize can
// surface WHY a file failed to organize instead of only reporting failed=N.
static void appendOrganizeFailure(String& details, const String& name, const String& reason) {
  if (details.length() >= 400) return;  // keep the summary within the 1024-byte debug buffer
  if (details.length()) details += ", ";
  details += name;
  details += '(';
  details += reason;
  details += ')';
}

const char* cmd_maporganize(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  FsLockGuard guard("cmd_maporganize");
  File dir = VFS::openGuarded("/maps", "r", currentAuthContext());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return "Error: /maps directory not found";
  }

  int moved = 0, skipped = 0, failed = 0;
  String failDetails;  // "name(reason), ..." surfaced when files fail to organize
  File entry = dir.openNextFile();
  while (entry) {
    // On arduino-esp32 core 3.x, File::name() returns the BASENAME only
    // (e.g. "foo.hwmap"), NOT the full path — so downstream FS ops must be
    // given an absolute path. We rebuild "/maps/<name>", matching cmd_maplist.
    String leaf = String(entry.name());
    bool isDir = entry.isDirectory();
    entry.close();
    if (!isDir) {
      String fn = leaf;
      if (fn.startsWith("/maps/")) fn = fn.substring(6);
      if (fn.startsWith("/")) fn = fn.substring(1);
      if (fn.indexOf('/') == -1) {
        String srcFull = String("/maps/") + fn;  // absolute path for FS operations
        bool isMapByExt = fn.endsWith(".hwmap");
        bool isMapByMagic = (!isMapByExt && !fn.endsWith(".json")) ? isMapFileByMagic(srcFull) : false;
        if (isMapByExt || isMapByMagic) {
          String err;
          if (organizeMapFromAnyPath(srcFull, err)) moved++;
          else { failed++; appendOrganizeFailure(failDetails, fn, err); }
        } else if (fn.startsWith("waypoints_") && fn.endsWith(".json")) {
          String err;
          if (tryOrganizeLegacyWaypointsAtRoot(fn, err)) moved++;
          else { failed++; appendOrganizeFailure(failDetails, fn, err); }
        } else { skipped++; }
      } else { skipped++; }
    } else { skipped++; }
    entry = dir.openNextFile();
  }
  dir.close();
  if (failed > 0) {
    snprintf(buf, 1024, "Error: Map organize incomplete: moved=%d skipped=%d failed=%d [%s]. "
                        "Fix the listed files and run maporganize again.",
             moved, skipped, failed, failDetails.c_str());
  } else {
    snprintf(buf, 1024, "Map organize: moved=%d skipped=%d failed=%d", moved, skipped, failed);
  }
  return buf;
}

// Command registry
// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
const CommandEntry mapCommands[] = {
  {"map", "Show current map info (add 'json' for JSON output)", false, cmd_map, nullptr},
  {"mapload", "Load map file: \"<path>\"", false, cmd_mapload, "Usage: mapload \"<path>\""},
  {"mapunload", "Unload current map (free PSRAM on device)", false, cmd_mapunload, nullptr},
  {"maplist", "List available maps (add 'json' for JSON output)", false, cmd_maplist, nullptr},
  {"whereami", "Show current location context (add 'json' for JSON output)", false, cmd_whereami, nullptr},
  {"search", "Search map features: <name>", false, cmd_search, "Usage: search <name>"},
  {"waypoint", "Manage waypoints: <list|add|del|goto|clear|clearall|rename|notes>", false, cmd_waypoint, "Usage: waypoint [list|add <lat> <lon> [name]|del <index>|goto <index>|clear|clearall|rename <index> <name>|notes <index> <notes>]"},
  {"gpstrack", "Manage GPS tracks: status, load, clear, live recording", false, cmd_gpstrack, "Usage: gpstrack [status|load <filepath>|clear|live <start|stop|toggle>]"},
  {"gpstrackmerge", "Stitch GPS logs in order: \"<out>\" \"<in1>\" \"<in2>\" ...", true, cmd_gpstrackmerge, "Usage: gpstrackmerge \"<output>\" \"<in1>\" \"<in2>\" [...]  (output first, then inputs in stitch order; max 9 inputs)"},
  {"waypointfile", "Link file to waypoint: \"<file>\" <wpName>", false, cmd_waypointfile, "Usage: waypointfile \"<file>\" <wpName> | waypointfile \"<file>\" <lat> <lon> [wpName]"},
  {"waypointfiles", "Waypoint files: <name> [del <idx>]", false, cmd_waypointfiles, "Usage: waypointfiles <wpName> [del <index>]"},
  {"maporganize", "Organize map files in /maps into subdirectories", true, cmd_maporganize, nullptr}
};
const size_t mapCommandsCount = sizeof(mapCommands) / sizeof(mapCommands[0]);

// =============================================================================
// LocationContextManager Implementation
// =============================================================================

bool LocationContextManager::shouldUpdate(float lat, float lon) {
  if (!MapCore::hasValidMap()) {
    return false;
  }
  
  uint32_t now = millis();
  
  // Check if enough time has passed
  if (_context.valid && (now - _context.lastUpdateMs) < CONTEXT_UPDATE_INTERVAL_MS) {
    // Also check if we've moved enough
    float dist = haversineDistance(_context.lastLat, _context.lastLon, lat, lon);
    if (dist < CONTEXT_UPDATE_MIN_DISTANCE) {
      return false;
    }
  }
  
  return true;
}

void LocationContextManager::updateContext(float lat, float lon) {
  // Runs on the OLED display task and reads tile data via loadTileData, so it
  // races the render task(s) on the shared LRU pool exactly like renderMap.
  // Hold the map lock across the whole scan (load + parse of every tile).
  MapCacheGuard mapGuard("LocationContext.updateContext");
  const LoadedMap& map = MapCore::getCurrentMap();
  if (!map.valid || !map.tileDir) {
    _context.valid = false;
    return;
  }
  
  // Reset context
  _context.nearestRoad[0] = '\0';
  _context.roadDistanceM = 999999.0f;
  _context.nearestArea[0] = '\0';
  _context.areaDistanceM = 999999.0f;
  
  // Convert position to microdegrees for tile lookup
  int32_t latMicro = (int32_t)(lat * 1000000);
  int32_t lonMicro = (int32_t)(lon * 1000000);
  
  // Find which tile contains this position
  int tileX = (lonMicro - map.header.minLon) / map.tileW;
  int tileY = (latMicro - map.header.minLat) / map.tileH;
  
  // Clamp to valid range
  if (tileX < 0) tileX = 0;
  if (tileX >= map.tileGridSize) tileX = map.tileGridSize - 1;
  if (tileY < 0) tileY = 0;
  if (tileY >= map.tileGridSize) tileY = map.tileGridSize - 1;
  
  // Check this tile and adjacent tiles (3x3 neighborhood)
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int tx = tileX + dx;
      int ty = tileY + dy;
      if (tx < 0 || tx >= map.tileGridSize || ty < 0 || ty >= map.tileGridSize) continue;
      
      uint16_t tileIdx = ty * map.tileGridSize + tx;
      if (tileIdx >= map.tileCount) continue;
      
      HwMapTileDirEntry& tile = map.tileDir[tileIdx];
      if (tile.payloadSize == 0) continue;
      
      // Calculate tile halo bounds for dequantization
      int32_t tileMinLon = map.header.minLon + tx * map.tileW - map.haloW;
      int32_t tileMaxLon = map.header.minLon + (tx + 1) * map.tileW + map.haloW;
      int32_t tileMinLat = map.header.minLat + ty * map.tileH - map.haloH;
      int32_t tileMaxLat = map.header.minLat + (ty + 1) * map.tileH + map.haloH;
      int32_t haloLonSpan = tileMaxLon - tileMinLon;
      int32_t haloLatSpan = tileMaxLat - tileMinLat;
      
      // Load tile data
      size_t tileDataSize;
      const uint8_t* tileData = MapCore::loadTileData(tileIdx, &tileDataSize);
      if (!tileData || tileDataSize == 0) continue;
      
      const uint8_t* ptr = tileData;
      const uint8_t* end = tileData + tileDataSize;
      
      // Feature count is at the START of each tile's payload (2 bytes)
      if (ptr + 2 > end) continue;
      uint16_t featureCount = ptr[0] | (ptr[1] << 8);
      ptr += 2;
      
      for (uint16_t f = 0; f < featureCount; f++) {
        if (ptr + HWMAP_FEATURE_HEADER_SIZE > end) break;
        
        uint8_t ftype = ptr[0];
        // type(1) + subtype(1) + nameIndex(2) + pointCount(2)
        uint16_t nameIndex = ptr[2] | (ptr[3] << 8);
        uint16_t pointCount = ptr[4] | (ptr[5] << 8);
        ptr += HWMAP_FEATURE_HEADER_SIZE;
        
        size_t pointsBytes = pointCount * 4;
        if (ptr + pointsBytes > end) break;
        
        if (pointCount < 2) {
          ptr += pointsBytes;
          continue;
        }
        
        // Only check roads and areas
        bool isRoad = (ftype == MAP_FEATURE_HIGHWAY || ftype == MAP_FEATURE_ROAD_MAJOR || 
                       ftype == MAP_FEATURE_ROAD_MINOR || ftype == MAP_FEATURE_PATH);
        bool isArea = (ftype == MAP_FEATURE_PARK || ftype == MAP_FEATURE_WATER);
        
        if (!isRoad && !isArea) {
          ptr += pointsBytes;
          continue;
        }
        
        // Dequantize first point
        uint16_t qLat = ptr[0] | (ptr[1] << 8);
        uint16_t qLon = ptr[2] | (ptr[3] << 8);
        ptr += 4;
        
        int32_t prevLat = tileMinLat + (int32_t)((int64_t)qLat * haloLatSpan >> map.quantBits);
        int32_t prevLon = tileMinLon + (int32_t)((int64_t)qLon * haloLonSpan >> map.quantBits);
        
        float minDist = 999999.0f;
        
        for (uint16_t p = 1; p < pointCount; p++) {
          qLat = ptr[0] | (ptr[1] << 8);
          qLon = ptr[2] | (ptr[3] << 8);
          ptr += 4;
          
          int32_t curLat = tileMinLat + (int32_t)((int64_t)qLat * haloLatSpan >> map.quantBits);
          int32_t curLon = tileMinLon + (int32_t)((int64_t)qLon * haloLonSpan >> map.quantBits);
          
          float dist = pointToSegmentDistance(lat, lon, prevLat, prevLon, curLat, curLon);
          if (dist < minDist) minDist = dist;
          
          prevLat = curLat;
          prevLon = curLon;
        }
        
        if (isRoad && minDist < _context.roadDistanceM) {
          _context.roadDistanceM = minDist;
          _context.roadType = (MapFeatureType)ftype;
          
          if (nameIndex != HWMAP_NO_NAME && nameIndex < map.nameCount && map.names) {
            strncpy(_context.nearestRoad, map.names[nameIndex].name, sizeof(_context.nearestRoad) - 1);
            _context.nearestRoad[sizeof(_context.nearestRoad) - 1] = '\0';
          } else {
            _context.nearestRoad[0] = '\0';
          }
        }
        
        if (isArea && minDist < _context.areaDistanceM) {
          _context.areaDistanceM = minDist;
          _context.areaType = (MapFeatureType)ftype;
          
          if (nameIndex != HWMAP_NO_NAME && nameIndex < map.nameCount && map.names) {
            strncpy(_context.nearestArea, map.names[nameIndex].name, sizeof(_context.nearestArea) - 1);
            _context.nearestArea[sizeof(_context.nearestArea) - 1] = '\0';
          } else {
            _context.nearestArea[0] = '\0';
          }
        }
      }
    }
  }
  
  _context.lastUpdateMs = millis();
  _context.lastLat = lat;
  _context.lastLon = lon;
  _context.valid = true;
}

float LocationContextManager::pointToSegmentDistance(float lat, float lon,
                                                      int32_t lat1, int32_t lon1,
                                                      int32_t lat2, int32_t lon2) {
  // Convert microdegrees to degrees for calculation
  float pLat = lat;
  float pLon = lon;
  float aLat = lat1 / 1000000.0f;
  float aLon = lon1 / 1000000.0f;
  float bLat = lat2 / 1000000.0f;
  float bLon = lon2 / 1000000.0f;
  
  // Vector from A to B
  float abLat = bLat - aLat;
  float abLon = bLon - aLon;
  
  // Vector from A to P
  float apLat = pLat - aLat;
  float apLon = pLon - aLon;
  
  // Project P onto line AB, clamped to segment
  float ab2 = abLat * abLat + abLon * abLon;
  if (ab2 < 0.0000001f) {
    // Segment is a point
    return haversineDistance(pLat, pLon, aLat, aLon);
  }
  
  float t = (apLat * abLat + apLon * abLon) / ab2;
  t = fmaxf(0.0f, fminf(1.0f, t));
  
  // Closest point on segment
  float closestLat = aLat + t * abLat;
  float closestLon = aLon + t * abLon;
  
  return haversineDistance(pLat, pLon, closestLat, closestLon);
}

float LocationContextManager::haversineDistance(float lat1, float lon1, float lat2, float lon2) {
  const float R = 6371000.0f;  // Earth radius in meters

  float dLat = (lat2 - lat1) * PI / 180.0f;
  float dLon = (lon2 - lon1) * PI / 180.0f;

  float a = sinf(dLat / 2) * sinf(dLat / 2) +
            cosf(lat1 * PI / 180.0f) * cosf(lat2 * PI / 180.0f) *
            sinf(dLon / 2) * sinf(dLon / 2);

  float c = 2 * atan2f(sqrtf(a), sqrtf(1 - a));

  return R * c;
}

// =============================================================================
// Maps Settings Module — persisted defaults under apps.maps
// =============================================================================
// Wired into the schema-driven settings registry. Field semantics:
//   mapZoom            — initial zoom applied to gMapZoom at boot
//   mapVisibleLayers   — initial visibility mask applied to sVisibleLayers
//   mapCacheSizeKb     — pool size for the tile LRU cache; takes effect at next
//                        map load (re-init of the pool happens per-map)
// CLI setters mirror the gSettings field into the matching live runtime
// variable so changes apply without a reboot (cache size aside).

static const char* cmd_mapzoom(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String v = argsInput; v.trim();
  if (v.length() == 0) return "Error: invalid arguments — Usage: mapzoom <0.5..20.0>";
  float f = 0.0f;
  if (!parseFloatArg(v, 0.5, 20.0, f)) {
    return "Error: mapzoom must be a decimal number from 0.5 to 20.0, for example 2.5.";
  }
  setSetting(gSettings.mapZoom, f);
  gMapZoom = f;
  snprintf(getDebugBuffer(), 1024, "mapZoom set to %.2f", f);
  return getDebugBuffer();
}

static const char* cmd_maplayers(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String v = argsInput; v.trim();
  if (v.length() == 0) return "Error: invalid arguments — Usage: maplayers <bitmask 0..1023>";
  int n = 0;
  if (!parseIntArg(v, n)) return kCommandReplyNotANumber;
  if (n < 0 || n > 0x3FF) return "Error: maplayers must be 0-1023.";
  setSetting(gSettings.mapVisibleLayers, n);
  sVisibleLayers = (uint16_t)n;
  snprintf(getDebugBuffer(), 1024, "mapVisibleLayers set to 0x%03X", n);
  return getDebugBuffer();
}

static const char* cmd_mapcachekb(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String v = argsInput; v.trim();
  if (v.length() == 0) return "Error: invalid arguments — Usage: mapcachekb <256..4096>";
  int n = 0;
  if (!parseIntArg(v, n)) return kCommandReplyNotANumber;
  if (n < 256 || n > 4096) return "Error: mapcachekb must be 256-4096.";
  setSetting(gSettings.mapCacheSizeKb, n);
  snprintf(getDebugBuffer(), 1024, "mapCacheSizeKB set to %d (effective on next map load)", n);
  return getDebugBuffer();
}

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kMapsSettingEntries[] = {
  { "zoom",        SETTING_FLOAT, &gSettings.mapZoom,           0,    1.0f, nullptr, 0, 0,    "Default zoom (0.5-20.0)",            nullptr, false, nullptr, "mapzoom" },
  { "layers",      SETTING_INT,   &gSettings.mapVisibleLayers,  0x3FF, 0,   nullptr, 0, 0x3FF, "Visible layers (bitmask, 0-0x3FF)", nullptr, false, nullptr, "maplayers" },
  { "cacheSizeKB", SETTING_INT,   &gSettings.mapCacheSizeKb,    1280, 0,    nullptr, 256, 4096, "Tile cache size (KB, effective on next map load)", nullptr, false, nullptr, "mapcachekb" },
};

// Columns: name, jsonSection, entries, count, isConnected, description
extern const SettingsModule mapsSettingsModule = {
  "maps",
  "apps.maps",
  kMapsSettingEntries,
  sizeof(kMapsSettingEntries) / sizeof(kMapsSettingEntries[0]),
  nullptr,
  "Map rendering defaults and tile cache"
};

// Apply persisted defaults to live runtime variables. Call after settings
// have loaded but before the first map render.
void mapsApplyPersistedSettings() {
  // A stored zoom outside the range 'mapzoom' accepts (0 or NaN included)
  // falls back to 1.0; the pan maths divides by the zoom.
  float zoom = gSettings.mapZoom;
  if (!(zoom >= 0.5f && zoom <= 20.0f)) zoom = 1.0f;
  gMapZoom = zoom;
  sVisibleLayers = (uint16_t)gSettings.mapVisibleLayers;
}

// CLI commands exposed to the global registry — picked up alongside
// mapCommands[] via the include in System_Command.cpp.
const CommandEntry mapsSettingCommands[] = {
  { "mapzoom",      "Set default map zoom: <0.5..20.0>",                 true, cmd_mapzoom,      "Usage: mapzoom <0.5..20.0>" },
  { "maplayers",    "Set visible layer bitmask: <0..1023>",              true, cmd_maplayers,    "Usage: maplayers <bitmask 0..1023>" },
  { "mapcachekb",   "Set tile cache size in KB (effective on next map load)",        true, cmd_mapcachekb,   "Usage: mapcachekb <256..4096>" },
};
const size_t mapsSettingCommandsCount = sizeof(mapsSettingCommands) / sizeof(mapsSettingCommands[0]);

#else // !ENABLE_MAPS

// Stubs so the linker is happy when maps are disabled
#include "System_Command.h"
const CommandEntry mapCommands[] = {};
const size_t mapCommandsCount = 0;
const CommandEntry mapsSettingCommands[] = {};
const size_t mapsSettingCommandsCount = 0;

#endif // ENABLE_MAPS
