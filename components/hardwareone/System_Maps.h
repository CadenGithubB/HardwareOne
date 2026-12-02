#ifndef SYSTEM_MAPS_H
#define SYSTEM_MAPS_H

#include <Arduino.h>
#include <FS.h>
#include <cstdlib>
#include <memory>

#include "System_BuildConfig.h"
#include "System_ConfigLoad.h"   // ConfigLoad::Status — waypoint file load state

// =============================================================================
// HardwareOne Map (.hwmap) File Format - VERSION 6 (TILED + SUBTYPES)
// =============================================================================
// Binary format for compact offline maps on ESP32
//
// Header (40 bytes):
//   Magic: "HWMP" (4 bytes)
//   Version: uint16 = 6 (2 bytes)
//   Flags: uint16 (encodes tiling params):
//     bits 0-1:  tileGridCode (0=16, 1=32, 2=64)
//     bits 2-6:  haloPct (0-31, representing %)
//     bits 7-10: quantBitsEnc = quantBits - 10 (0=10-bit .. 6=16-bit)
//   Bounds: minLat, minLon, maxLat, maxLon (4x int32, microdegrees)
//   FeatureCount: uint32 (total features across all tiles)
//   NameCount: uint16 (2 bytes)
//   RegionName: 8 bytes (null-padded)
//   Padding: 2 bytes
//
// Name Table (variable, immediately after header):
//   For each name (NameCount times):
//     Length: uint8 (max 63)
//     String: char[Length] (not null-terminated)
//
// Tile Directory (8 bytes per tile, tileGridSize * tileGridSize tiles):
//   Offset: uint32 (absolute file offset to tile's payload data)
//   PayloadSize: uint32 (size of tile's payload in bytes; 0 = empty tile)
//
// Tile Payload (per non-empty tile, at offset specified in directory):
//   uint16 featureCount
//   Per feature (6-byte header):
//     Type: uint8
//     Subtype: uint8
//     NameIndex: uint16 (0xFFFF = unnamed)
//     PointCount: uint16
//     Points: PointCount * (qLat: uint16, qLon: uint16)
//       Quantized to tile+halo local coords, decode with qMax=(1<<quantBits)-1

// =============================================================================
// Feature Types (must match web tool)
// =============================================================================

enum MapFeatureType : uint8_t {
  MAP_FEATURE_HIGHWAY    = 0x00,
  MAP_FEATURE_ROAD_MAJOR = 0x01,
  MAP_FEATURE_ROAD_MINOR = 0x02,
  MAP_FEATURE_PATH       = 0x03,
  MAP_FEATURE_WATER      = 0x10,
  MAP_FEATURE_PARK       = 0x11,
  MAP_FEATURE_LAND_MASK  = 0x12,
  MAP_FEATURE_RAILWAY    = 0x20,
  MAP_FEATURE_BUS        = 0x21,
  MAP_FEATURE_FERRY      = 0x22,
  MAP_FEATURE_BUILDING   = 0x30,
  MAP_FEATURE_STATION    = 0x40
};

// =============================================================================
// Feature Subtypes (v6 format - must match web tool FEATURE_SUBTYPES)
// =============================================================================

// Highway subtypes (type 0x00)
#define SUBTYPE_HIGHWAY_MOTORWAY  0
#define SUBTYPE_HIGHWAY_TRUNK     1

// Major road subtypes (type 0x01)
#define SUBTYPE_MAJOR_PRIMARY     0
#define SUBTYPE_MAJOR_SECONDARY   1

// Minor road subtypes (type 0x02)
#define SUBTYPE_MINOR_TERTIARY    0
#define SUBTYPE_MINOR_RESIDENTIAL 1
#define SUBTYPE_MINOR_SERVICE     2

// Path subtypes (type 0x03)
#define SUBTYPE_PATH_FOOTWAY      0
#define SUBTYPE_PATH_CYCLEWAY     1
#define SUBTYPE_PATH_TRACK        2

// Water subtypes (type 0x10)
#define SUBTYPE_WATER_LAKE        0
#define SUBTYPE_WATER_RIVER       1
#define SUBTYPE_WATER_COASTLINE   2

// Park/nature subtypes (type 0x11)
#define SUBTYPE_PARK_PARK         0
#define SUBTYPE_PARK_FOREST       1
#define SUBTYPE_PARK_GRASSLAND    2

// Railway subtypes (type 0x20)
#define SUBTYPE_RAILWAY_RAIL      0
#define SUBTYPE_RAILWAY_SUBWAY    1

// Building subtypes (type 0x30)
#define SUBTYPE_BUILDING_BUILDING   0
#define SUBTYPE_BUILDING_INDUSTRIAL 1
#define SUBTYPE_BUILDING_COMMERCIAL 2
#define SUBTYPE_BUILDING_RESIDENTIAL 3

// =============================================================================
// LOD Zoom Thresholds (shared between OLED and web renderers)
// Below each threshold the feature type is hidden entirely.
// Web renderer adds smooth fade-ins starting at these same cutoffs.
// =============================================================================

#define LOD_ZOOM_MAJOR_ROAD   0.15f  // Major roads (0x01) visible above this
#define LOD_ZOOM_WATER        0.30f  // Water (0x10) visible above this
#define LOD_ZOOM_RAILWAY      0.30f  // Railway (0x20) visible above this
#define LOD_ZOOM_MINOR_ROAD   0.50f  // Minor roads (0x02) visible above this
#define LOD_ZOOM_PARK         0.50f  // Parks (0x11) visible above this
#define LOD_ZOOM_TRANSIT      0.50f  // Bus (0x21) / Station (0x40) visible above this
#define LOD_ZOOM_PATH         1.00f  // Paths (0x03) visible above this
#define LOD_ZOOM_BUILDING     2.00f  // Buildings (0x30) visible above this

// Subtype-level LOD (applies on top of type-level cutoff)
#define LOD_ZOOM_SERVICE_ROAD 0.70f  // Service roads (0x02 / SUBTYPE_MINOR_SERVICE)
#define LOD_ZOOM_TRACK        0.70f  // Tracks (0x03 / SUBTYPE_PATH_TRACK)

// -----------------------------------------------------------------------------
// Single source of truth for zoom LOD (CPU / OLED render path).
// Call AFTER layer + subtype visibility checks; those use sVisibleLayers / subtype masks.
// Web map page injects the same LOD_ZOOM_* values as JS constants (see streamMapsPageLodZoomConstants).
// Note: LOD_ZOOM_RAILWAY / LOD_ZOOM_PARK / LOD_ZOOM_TRANSIT are semantic aliases — the cascade below
// uses MAJOR_ROAD, WATER, MINOR_ROAD, PATH, BUILDING steps; keep their numeric values aligned when tuning.
// -----------------------------------------------------------------------------
inline bool mapLodFeatureVisibleAtZoom(uint8_t ftype, uint8_t fsubtype, float zoom) {
  if (ftype == MAP_FEATURE_ROAD_MINOR && fsubtype == SUBTYPE_MINOR_SERVICE &&
      zoom < LOD_ZOOM_SERVICE_ROAD) {
    return false;
  }
  if (ftype == MAP_FEATURE_PATH && fsubtype == SUBTYPE_PATH_TRACK && zoom < LOD_ZOOM_TRACK) {
    return false;
  }
  if (zoom < LOD_ZOOM_MAJOR_ROAD) {
    return ftype == MAP_FEATURE_HIGHWAY;
  }
  if (zoom < LOD_ZOOM_WATER) {
    return ftype == MAP_FEATURE_HIGHWAY || ftype == MAP_FEATURE_ROAD_MAJOR;
  }
  if (zoom < LOD_ZOOM_MINOR_ROAD) {
    if (ftype == MAP_FEATURE_ROAD_MINOR || ftype == MAP_FEATURE_PATH ||
        ftype == MAP_FEATURE_BUILDING || ftype == MAP_FEATURE_PARK ||
        ftype == MAP_FEATURE_BUS || ftype == MAP_FEATURE_STATION) {
      return false;
    }
    return true;
  }
  if (zoom < LOD_ZOOM_PATH) {
    if (ftype == MAP_FEATURE_PATH) {
      return false;
    }
    return true;
  }
  if (ftype == MAP_FEATURE_BUILDING && zoom < LOD_ZOOM_BUILDING) {
    return false;
  }
  return true;
}

// =============================================================================
// Line Styles for Rendering
// =============================================================================

enum MapLineStyle : uint8_t {
  LINE_SOLID,
  LINE_DASHED,
  LINE_DOTTED,
  LINE_NONE       // Don't render
};

// Feature rendering style (display-agnostic)
// shade doubles as z-order: pixel writes are max(existing, shade), so brighter
// classes win overlaps regardless of draw order (renderMap streams features in
// tile/file order, unsorted; OR==max made order invisible in the 1-bit era).
// 1-bit sinks (OLED) crush shade>0 to a set bit at their pack step, so shade
// tuning can never change OLED output. Overlays (position marker, waypoints,
// GPS track) are pinned at MAP_SHADE_MAX so they beat every map feature.
struct MapFeatureStyle {
  MapLineStyle lineStyle;
  uint8_t lineWeight;     // 1 = thin, 2 = medium, 3 = thick
  uint8_t shade;          // 0-15 brightness class (4-bpp grayscale, 15 = brightest)
  bool render;            // Whether to render at all
};

#define MAP_SHADE_MAX 15  // Reserved for overlays (marker, waypoints, track)

// =============================================================================
// Map Data Structures (v6)
// =============================================================================

// Map header structure (40 bytes)
struct HwMapHeader {
  char magic[4];           // "HWMP"
  uint16_t version;        // 6
  uint16_t flags;          // Tiling params bitfield
  int32_t minLat;          // On disk: deci-microdegrees (lat * 10^7); normalized to microdegrees (10^6) on load
  int32_t minLon;
  int32_t maxLat;
  int32_t maxLon;
  uint32_t featureCount;
  uint16_t nameCount;      // Number of entries in name table
  char regionName[8];
  uint16_t featureTypeMask; // Bitmask of feature types present (HWMAP_FTYPE_*)
} __attribute__((packed));

// Feature type presence bitmask (written by export tool into header bytes 38-39)
// Each bit indicates the map contains at least one feature of that type
#define HWMAP_FTYPE_HIGHWAY   (1 << 0)   // MAP_FEATURE_HIGHWAY    0x00
#define HWMAP_FTYPE_MAJOR     (1 << 1)   // MAP_FEATURE_ROAD_MAJOR 0x01
#define HWMAP_FTYPE_MINOR     (1 << 2)   // MAP_FEATURE_ROAD_MINOR 0x02
#define HWMAP_FTYPE_PATH      (1 << 3)   // MAP_FEATURE_PATH       0x03
#define HWMAP_FTYPE_WATER     (1 << 4)   // MAP_FEATURE_WATER      0x10
#define HWMAP_FTYPE_PARK      (1 << 5)   // MAP_FEATURE_PARK       0x11
#define HWMAP_FTYPE_LAND      (1 << 6)   // MAP_FEATURE_LAND_MASK  0x12
#define HWMAP_FTYPE_RAILWAY   (1 << 7)   // MAP_FEATURE_RAILWAY    0x20
#define HWMAP_FTYPE_BUS       (1 << 8)   // MAP_FEATURE_BUS        0x21
#define HWMAP_FTYPE_FERRY     (1 << 9)   // MAP_FEATURE_FERRY      0x22
#define HWMAP_FTYPE_BUILDING  (1 << 10)  // MAP_FEATURE_BUILDING   0x30
#define HWMAP_FTYPE_STATION   (1 << 11)  // MAP_FEATURE_STATION    0x40

// Macros to extract tiling params from flags (matches generator encoding)
// bits 0-1: tileGridCode (0=16, 1=32, 2=64), bits 2-6: haloPct (0-31), bits 7-10: quantBits-10
#define HWMAP_GET_TILE_GRID_CODE(flags) ((flags) & 0x03)
#define HWMAP_GET_TILE_GRID_SIZE(flags) (HWMAP_GET_TILE_GRID_CODE(flags) == 0 ? 16 : HWMAP_GET_TILE_GRID_CODE(flags) == 2 ? 64 : 32)
#define HWMAP_GET_HALO_PCT(flags)      ((((flags) >> 2) & 0x1F) / 100.0f)
#define HWMAP_GET_QUANT_BITS(flags)    ((((flags) >> 7) & 0x0F) + 10)

// Tile directory entry (8 bytes per tile)
// Note: featureCount is stored at the START of each tile's payload, not here
struct HwMapTileDirEntry {
  uint32_t offset;         // File offset to tile's payload data
  uint32_t payloadSize;    // Size of tile's payload in bytes (0 = empty tile)
} __attribute__((packed));

// Feature header (6 bytes - points follow as quantized pairs)
struct HwMapFeatureHeader {
  uint8_t type;
  uint8_t subtype;         // Subtype for granular classification
  uint16_t nameIndex;      // Index into name table, 0xFFFF = unnamed
  uint16_t pointCount;     // Number of quantized points following
} __attribute__((packed));

// Feature header size (always 6 bytes for v6)
#define HWMAP_FEATURE_HEADER_SIZE 6

// Marker for unnamed features
#define HWMAP_NO_NAME 0xFFFF

// Maximum names to load (memory limit)
#define MAX_MAP_NAMES 512

// Maximum tiles (64x64 = 4096 max; tool generates 16/32/64 grids)
#define HWMAP_MAX_TILES 4096

// =============================================================================
// Map Feature Highlighting System (generic, can highlight any feature)
// =============================================================================

// Highlight mode types
enum MapHighlightMode : uint8_t {
  HIGHLIGHT_NONE = 0,        // No highlighting active
  HIGHLIGHT_BY_NAME,         // Match features by name (exact or prefix)
  HIGHLIGHT_BY_TYPE,         // Match all features of a type
  HIGHLIGHT_BY_NAME_AND_TYPE // Match name AND type
};

// Highlight configuration
struct MapHighlight {
  MapHighlightMode mode;
  char name[64];             // Name to match (if mode includes name)
  uint8_t featureType;       // Type to match (if mode includes type)
  bool prefixMatch;          // If true, match name prefix instead of exact
  uint32_t blinkIntervalMs;  // Blink interval in ms (0 = solid highlight)
  uint32_t startTime;        // When highlight started (for blink timing)
  bool active;               // Is highlight currently active
};

// Global highlight state (extern, defined in cpp)
extern MapHighlight gMapHighlight;

// Highlight API
void mapHighlightClear();
void mapHighlightByName(const char* name, bool prefixMatch = false, uint32_t blinkMs = 300);
void mapHighlightByType(uint8_t featureType, uint32_t blinkMs = 300);
void mapHighlightByNameAndType(const char* name, uint8_t featureType, uint32_t blinkMs = 300);
bool mapHighlightMatches(uint16_t nameIndex, uint8_t featureType);
bool mapHighlightIsVisible();  // Returns false during "off" phase of blink

// =============================================================================
// Layer Visibility API (for toggling feature types on OLED/Web)
// =============================================================================

// Layer flags for bulk operations
#define LAYER_HIGHWAYS   (1 << 0)
#define LAYER_MAJOR      (1 << 1)
#define LAYER_MINOR      (1 << 2)
#define LAYER_PATHS      (1 << 3)
#define LAYER_WATER      (1 << 4)
#define LAYER_PARKS      (1 << 5)
#define LAYER_RAILWAYS   (1 << 6)
#define LAYER_TRANSIT    (1 << 7)
#define LAYER_BUILDINGS  (1 << 8)
#define LAYER_LAND_MASK  (1 << 9)
#define LAYER_ALL        0x3FF

// Get/set layer visibility
uint16_t mapLayersGetVisible();
void mapLayersSetVisible(uint16_t layers);
void mapLayerToggle(uint16_t layer);
bool mapLayerIsVisible(uint8_t featureType);  // Check if a feature type should render

// Per-subtype visibility (bit N of mask = subtype N is visible; default all on)
bool    mapSubtypeIsVisible(uint8_t featureType, uint8_t subtype);
void    mapSubtypeToggle(uint8_t featureType, uint8_t subtype);
uint8_t mapSubtypeGetMask(uint8_t featureType);
void    mapSubtypeSetMask(uint8_t featureType, uint8_t mask);

// Name entry (parsed from name table)
struct MapNameEntry {
  char name[64];  // Truncated if longer than 63
};

// Multi-tier slab cache configuration
#define MAP_CACHE_POOL_SIZE  (1 * 1024 * 1024)  // 1MB pool in PSRAM
#define MAP_CACHE_MAX_SLOTS  512                  // Max tracked slots (across all tiers)
#define MAP_CACHE_MIN_SLOT   4096                 // Minimum 4KB per slot
#define MAP_CACHE_MAX_TIERS  4                    // Max number of size tiers

// Tile stride (subsampling) avoids LRU/flash thrashing when visible tiles > numSlots, but skipping
// tiles draws a visible checkerboard whenever each map tile still covers several screen pixels.
// Only allow stride when tiles project smaller than this (sub-pixel / tiny tiles OK).
// Note: OLED uses mapRenderTask (async) + double buffer; longer renders mean more stale blits until
// catch-up — still preferable to wrong (skipped) tiles. renderMap may taskYIELD under cache pressure.
#define MAP_TILE_STRIDE_OK_BELOW_PX  2.5f

// renderMap() runs on the same core as other work (e.g. OLED mapRenderTask on CPU0). Yield cadence:
// - cache thrash (visible tiles > LRU slots): often (every 8 tile visits)
// - many tile visits without slot pressure: moderate (every 16) so IDLE0 / TWDT still run
// - small frames: light (every 64) to avoid pointless overhead
#define MAP_RENDER_YIELD_MANY_VISITS  40   // >= this many stepped tile iterations → more yields
#define MAP_RENDER_FEATURE_YIELD_STRIDE 256  // extra yields inside huge per-tile feature lists

// Per-tier cache region descriptor
struct CacheTier {
  uint32_t slotSize;        // Bytes per slot in this tier (4KB-aligned)
  uint16_t slotCount;       // Number of slots in this tier
  uint16_t firstSlotIndex;  // Index of first slot in global slots[] array
  size_t   poolOffset;      // Byte offset from cachePool where this tier starts
};

// Per-slot cache entry
struct TileCacheSlot {
  int16_t  tileIdx;        // Which tile is cached here (-1 = empty)
  uint32_t dataSize;       // Actual tile payload bytes stored
  uint32_t lastAccessSeq;  // Monotonic counter for LRU eviction
  uint8_t  tierIdx;        // Which tier this slot belongs to
};

#if ENABLE_MAPS

// `gpstrack clear` when it cleared the track. The OLED map menu compares the
// reply with it to tell a cleared track from a reply that only reports state.
constexpr char kGpsTrackReplyCleared[] = "GPS track cleared";

// Loaded map state - v6 tiled architecture
struct LoadedMap {
  bool valid;
  HwMapHeader header;
  char filename[32];
  char filepath[128];       // Full path for reopening file
  size_t fileSize;         // Total file size
  
  // Name table (always in RAM - typically small)
  MapNameEntry* names;     // Array of names
  uint16_t nameCount;      // Number of names loaded
  
  // Tiling parameters (extracted from header.flags)
  uint8_t tileGridSize;    // e.g., 4 = 4x4 = 16 tiles
  float haloPct;           // Halo fraction (e.g., 0.10)
  uint8_t quantBits;       // Quantization bits of the stored points, 10..16 (header field + 10)
  
  // Tile directory (always in RAM - small: 6 bytes per tile)
  HwMapTileDirEntry* tileDir;  // Array of tile offsets/counts
  uint16_t tileCount;      // tileGridSize * tileGridSize
  
  // Precomputed tile geometry (for fast dequantization)
  int32_t tileW;           // Tile width in microdegrees
  int32_t tileH;           // Tile height in microdegrees
  int32_t haloW;           // Halo width in microdegrees
  int32_t haloH;           // Halo height in microdegrees
  
  // Persistent file handle (kept open for the lifetime of the loaded map)
  File mapFile;              // Read-only handle, closed in unloadMap()
  
  // Multi-tier slab cache (PSRAM pool divided into size-tiered slots)
  uint8_t* cachePool;       // Contiguous PSRAM pool
  size_t   cachePoolSize;   // Actual allocated pool size
  CacheTier tiers[MAP_CACHE_MAX_TIERS];  // Size tiers (smallest first)
  uint8_t  numTiers;        // Active tier count (1-4)
  uint16_t numSlots;        // Total slots across all tiers (length of slots[])
  uint32_t accessSeq;       // Monotonic access counter for LRU
  TileCacheSlot* slots;     // Array of slot metadata [numSlots]
  uint32_t cacheHits;       // Debug: total cache hits since load
  uint32_t cacheMisses;     // Debug: total cache misses since load
  uint32_t tilesDropped;    // Tiles that couldn't fit in any tier this frame
};

// =============================================================================
// Render Parameters (snapshot of all mutable state needed by renderMap)
// =============================================================================

struct MapRenderParams {
  float zoom;
  float rotation;
  uint16_t visibleLayers;
  uint8_t subtypeVisibility[65];  // Snapshot of per-subtype masks
};

// Build a MapRenderParams from current global state
MapRenderParams mapRenderParamsFromGlobals();

// =============================================================================
// Abstract Map Renderer Interface
// =============================================================================

class MapRenderer {
public:
  virtual ~MapRenderer() {}
  
  // Set the viewport dimensions
  virtual void setViewport(int width, int height) = 0;
  
  // Clear the display/canvas
  virtual void clear() = 0;
  
  // Draw a line segment with feature styling
  virtual void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, 
                        const MapFeatureStyle& style) = 0;
  
  // Draw GPS position marker at center
  virtual void drawPositionMarker(int16_t x, int16_t y) = 0;
  
  // Draw text overlay (region name, satellite count, etc.)
  virtual void drawOverlayText(int16_t x, int16_t y, const char* text, bool inverted = false) = 0;
  
  // Draw scrolling context bar at top (for location context)
  virtual void drawContextBar(const char* text, int scrollOffset = 0) = 0;
  
  // Commit rendering (for double-buffered displays)
  virtual void flush() = 0;
  
  // Get viewport dimensions
  int getWidth() const { return _width; }
  int getHeight() const { return _height; }
  
  // Get feature style for a given type (can be overridden per-renderer)
  virtual MapFeatureStyle getFeatureStyle(MapFeatureType type);
  
  // Subtype-level filtering (called after getFeatureStyle for fine-grained control)
  // Return false to skip rendering this specific type+subtype combination
  virtual bool shouldRenderFeature(uint8_t type, uint8_t subtype) { return true; }
  
protected:
  int _width = 128;
  int _height = 64;
};

// =============================================================================
// Map Core - Display-Agnostic Map Processing
// =============================================================================

class MapCore {
public:
  // Load a map file from filesystem. A file that is missing or not a map this
  // firmware reads leaves the loaded map in place; a load that fails later has
  // unloaded it. On false, `why` (when given) receives a few words on the reason.
  static bool loadMapFile(const char* path, const char** why = nullptr);
  
  // Unload current map
  static void unloadMap();
  
  // Check if position is within loaded map bounds
  static bool isPositionInMap(float lat, float lon);
  
  // Get list of available maps. `more` (when given) is set when the device
  // holds further maps that did not fit into `maxMaps`.
  static int getAvailableMaps(char maps[][96], int maxMaps, bool* more = nullptr);
  
  // Render map with explicit parameters (thread-safe — no global reads during render)
  static void renderMap(MapRenderer* renderer, float centerLat, float centerLon,
                        const MapRenderParams& params);
  
  // Get current map info
  static const LoadedMap& getCurrentMap() { return _currentMap; }
  static bool hasValidMap() { return _currentMap.valid; }
  
  // Name table access
  static const char* getName(uint16_t index);
  
  // Search names by prefix (case-insensitive) - for autocomplete
  static int searchNamesByPrefix(const char* prefix, const char** results, int maxResults);
  
  // Convert geo coordinates to screen coordinates (public for waypoint rendering)
  static void geoToScreen(int32_t lat, int32_t lon,
                          int32_t centerLat, int32_t centerLon,
                          int32_t scaleX, int32_t scaleY,
                          int viewWidth, int viewHeight,
                          int16_t& screenX, int16_t& screenY);
  
  // Streaming helpers - load tile data from cache or file
  static const uint8_t* loadTileData(uint16_t tileIdx, size_t* outSize = nullptr);
  
private:
  static LoadedMap _currentMap;
};

// =============================================================================
// Location Context System
// =============================================================================

// How often to update context (not every GPS update)
#define CONTEXT_UPDATE_INTERVAL_MS  5000   // 5 seconds
#define CONTEXT_UPDATE_MIN_DISTANCE 10.0f  // meters moved

// Location context result
struct LocationContext {
  char nearestRoad[64];      // Name of nearest road/street
  float roadDistanceM;       // Distance to nearest road in meters
  MapFeatureType roadType;   // Type of nearest road
  
  char nearestArea[64];      // Name of nearest area (park, water)
  float areaDistanceM;       // Distance to nearest area
  MapFeatureType areaType;   // Type of nearest area
  
  uint32_t lastUpdateMs;     // When context was last computed
  float lastLat, lastLon;    // Position when context was computed
  bool valid;                // Whether context is valid
};

// Location context manager
class LocationContextManager {
public:
  // Check if context needs updating based on time/distance
  static bool shouldUpdate(float lat, float lon);
  
  // Update context for current position (call only if shouldUpdate returns true)
  static void updateContext(float lat, float lon);
  
  // Get current context (may be stale - check lastUpdateMs)
  static const LocationContext& getContext() { return _context; }
  
  // Force context update on next check
  static void invalidate() { _context.valid = false; }
  
private:
  static LocationContext _context;
  
  // Calculate distance from point to line segment (returns meters)
  static float pointToSegmentDistance(float lat, float lon,
                                      int32_t lat1, int32_t lon1,
                                      int32_t lat2, int32_t lon2);
  
  // Haversine distance between two points (meters)
  static float haversineDistance(float lat1, float lon1, float lat2, float lon2);
};

// =============================================================================
// Concrete Renderer Implementations
// =============================================================================

// =============================================================================
// Offscreen Shade Renderer (for async background rendering)
// =============================================================================
// Renders into a caller-owned byte-per-pixel shade buffer: values 0..15,
// linear layout buffer[y * bufWidth + x], bufWidth * bufHeight bytes total.
// Pixel writes are max(existing, shade) — see MapFeatureStyle. Each sink
// converts at its own pack step: the OLED map task packs shade>0 into its
// 1-bit SSD1306 page back buffer, the G2 maps shades straight to 4-bpp BMP
// nibbles. Dash/dot pitch and the position marker scale by bufWidth/128 so
// higher-resolution targets (G2 288x144) keep the same visual proportions
// as the 128-wide OLED.

class OffscreenMapRenderer : public MapRenderer {
public:
  // buffer:      bufWidth * bufHeight shade bytes (one per pixel)
  // viewW/viewH: content viewport renderMap draws into (clip region)
  // offsetY:     first content row inside the buffer; rows
  //              [offsetY, offsetY + viewH) must fit within bufHeight
  OffscreenMapRenderer(uint8_t* buffer, int bufWidth, int bufHeight,
                       int viewW, int viewH, int offsetY = 0);

  void setViewport(int width, int height) override;
  void clear() override;
  void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                const MapFeatureStyle& style) override;
  void drawPositionMarker(int16_t x, int16_t y) override;
  void drawOverlayText(int16_t x, int16_t y, const char* text, bool inverted) override {}
  void drawContextBar(const char* text, int scrollOffset) override {}
  void flush() override {}

  MapFeatureStyle getFeatureStyle(MapFeatureType type) override;
  bool shouldRenderFeature(uint8_t type, uint8_t subtype) override;

  // When true (the G2 lens) water bodies and coastlines are surfaced as wireframe
  // outlines. Left false for the low-pixel 1-bit OLED, where those area outlines
  // just clutter. Road thickness + line styles apply to both sinks regardless;
  // only these area features are gated here.
  void setSurfaceAreas(bool v) { _surfaceAreas = v; }

private:
  uint8_t* _buffer;
  int16_t _bufW;
  int16_t _bufH;
  int16_t _offsetY;
  int16_t _scale;   // bufWidth / 128 (min 1): marker size + dash pitch multiplier
  bool    _surfaceAreas = false;  // true only for the G2 lens (see setSurfaceAreas)

  void drawPixel(int16_t x, int16_t y, uint8_t shade);
  bool clipLine(int16_t& x0, int16_t& y0, int16_t& x1, int16_t& y1);
  void bresenhamLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint8_t shade);
  void drawDashedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int dashLen, uint8_t shade);
  void drawDottedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int spacing, uint8_t shade);
};

#if ENABLE_OLED_DISPLAY
class Adafruit_SSD1306;

class OledMapRenderer : public MapRenderer {
public:
  OledMapRenderer(Adafruit_SSD1306* display);
  
  void setViewport(int width, int height) override;
  void clear() override;
  void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                const MapFeatureStyle& style) override;
  void drawPositionMarker(int16_t x, int16_t y) override;
  void drawOverlayText(int16_t x, int16_t y, const char* text, bool inverted) override;
  void drawContextBar(const char* text, int scrollOffset) override;
  void flush() override;
  
  // OLED-specific: wireframe-optimized styles
  MapFeatureStyle getFeatureStyle(MapFeatureType type) override;
  
  // OLED-specific: skip polygon features, allow linear subtypes (e.g. rivers)
  bool shouldRenderFeature(uint8_t type, uint8_t subtype) override;
  
private:
  Adafruit_SSD1306* _display;
  int16_t _offsetY;  // Y offset into display (content area start)
  
  // Clip line to content area (Cohen-Sutherland). Returns false if fully outside.
  bool clipToContent(int16_t& x0, int16_t& y0, int16_t& x1, int16_t& y1);
  
  // Draw dashed line for OLED
  void drawDashedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int dashLen);
  void drawDottedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int spacing);
};
#endif

// =============================================================================
// GPS Track System
// =============================================================================

#define MAX_TRACK_POINTS 10000  // Track point cap — buffer lives in PSRAM (ps_alloc PreferPsram, ~117 KB at 12 B/point)

struct GpsTrackPoint {
  float lat;
  float lon;
  unsigned long timestamp;  // milliseconds since boot (if available)
};

struct GpsTrackBounds {
  float minLat;
  float minLon;
  float maxLat;
  float maxLon;
  bool valid;
};

struct GpsTrackStats {
  float totalDistanceM;    // Total distance in meters (point-to-point)
  float durationSec;       // Duration from first to last point
  float avgSpeedMps;       // Average speed in m/s
  bool valid;
};

// GPS Track validation result
enum TrackValidation {
  TRACK_VALID,           // >90% points in map bounds
  TRACK_PARTIAL,         // 50-90% points in map bounds
  TRACK_OUT_OF_BOUNDS,   // <50% points in map bounds
  TRACK_NO_MAP_LOADED,   // No map to validate against
  TRACK_EMPTY            // No points in track
};

// A coherent value copy. No field borrows the manager's mutable storage.
struct GpsTrackStatus {
  int pointCount = 0;
  GpsTrackBounds bounds = {};
  GpsTrackStats stats = {};
  char filename[256] = {};
  bool live = false;
  uint32_t lastUpdateMs = 0;
  TrackValidation validation = TRACK_EMPTY;
  float coveragePercent = 0;
};

// Points are owned by this read and survive append, clear, or replacement.
// pointCount is the copied tail length; status.pointCount is the total length.
struct GpsTrackSnapshot {
  GpsTrackStatus status;
  std::unique_ptr<GpsTrackPoint, decltype(&free)> points{nullptr, &free};
  int pointCount = 0;
};

// GPS Track management
class GpsTrackManager {
public:
  // Publish a complete load and return that same track. Failed loads preserve
  // the previous track. UI callers can reject tracks outside the current map.
  static bool loadTrack(const char* filepath, String& errorMsg,
                        GpsTrackSnapshot& loaded, bool rejectOutOfBounds = false);
  // Status-only callers do not allocate an unused point copy.
  static bool loadTrack(const char* filepath, String& errorMsg,
                        GpsTrackStatus& loaded, bool rejectOutOfBounds = false);

  // Refuses during live recording or another lifecycle operation.
  static bool clearTrack();

  // Check if track is loaded
  static bool hasTrack();

  static GpsTrackStatus readStatus();
  // Copy the last maxPoints and their matching metadata. Failure empties out;
  // no owner lock is retained while callers render, send, or save the copy.
  static bool readSnapshot(GpsTrackSnapshot& out, int maxPoints = MAX_TRACK_POINTS);

  // Save one snapshot through a checked temporary file, then replace the destination.
  // Success publishes its filepath/count; failure leaves outPath unchanged and count zero.
  static bool saveTrack(char* outPath, size_t outPathSize, int* savedPointCount = nullptr);

  // Delete a track file
  static bool deleteTrackFile(const char* filepath);

  // Live tracking mode - append points in real-time
  static bool isLiveTracking();
  // Called by the authorized gpstrack command. Preserve boot preferences;
  // stop affects only the logger session started by this live recording.
  static const char* startLiveTracking();
  static const char* stopLiveTracking();
  static bool appendPoint(float lat, float lon);  // Returns true if point was added

  // Render track on map
  static void renderTrack(MapRenderer* renderer,
                          float centerLat, float centerLon,
                          int32_t scaleX, int32_t scaleY);

  // Get validation message
  static String getValidationMessage(TrackValidation result, float coverage);

private:
  static bool loadTrackImpl(const char* filepath, String& errorMsg,
                            GpsTrackStatus& loaded, GpsTrackSnapshot* snapshot,
                            bool rejectOutOfBounds);
  static GpsTrackPoint* _points;
  static int _pointCount;
  static GpsTrackBounds _bounds;
  static GpsTrackStats _stats;
  static char _filename[256];
  static bool _liveTracking;
  static uint32_t _liveLogSessionId;
  static uint32_t _lastUpdateMs;

  // These helpers require the private state lock; they never perform I/O.
  static bool isLiveTrackingLocked();
  static void clearTrackLocked();
  static GpsTrackStatus readStatusLocked(const GpsTrackBounds& mapBounds);

  // Copy the newest min(cap, count) points into a caller-owned buffer under
  // the state lock, without allocating. Returns the number copied.
  static int copyPoints(GpsTrackPoint* dst, int cap);

  static GpsTrackBounds calculateBounds(const GpsTrackPoint* points, int count);
  static GpsTrackStats calculateStats(const GpsTrackPoint* points, int count);

  // Haversine distance between two points (meters)
  static float haversineDistance(float lat1, float lon1, float lat2, float lon2);

  // Parse GPS coordinates from log line
  static bool parseGpsLine(const char* line, float& lat, float& lon);
};

// =============================================================================
// Waypoint System
// =============================================================================

#define MAX_WAYPOINTS 16
#define WAYPOINT_NAME_LEN 12
#define WAYPOINT_NOTES_LEN 256
#define MAX_WAYPOINT_FILES 4
#define WAYPOINT_FILE_PATH_LEN 64

struct Waypoint {
  float lat;
  float lon;
  char name[WAYPOINT_NAME_LEN];
  char notes[WAYPOINT_NOTES_LEN];
  bool active;  // false = empty slot
  char files[MAX_WAYPOINT_FILES][WAYPOINT_FILE_PATH_LEN];  // Attached file paths
  uint8_t fileCount;
};

// Waypoint management
class WaypointManager {
public:
  // Load/save waypoints from/to JSON file
  static bool loadWaypoints();
  static bool saveWaypoints();
  
  // addWaypoint result when the waypoints file could not be written (no map
  // loaded, its waypoint file unreadable, or the write refused/failed).
  static constexpr int kNotSaved = -2;

  // Add waypoint at position (uses first empty slot). Returns the slot index,
  // -1 when no slot is free, or kNotSaved when the write failed; a waypoint
  // that was not saved is removed again, so memory matches the file.
  static int addWaypoint(float lat, float lon, const char* name);
  static int addWaypoint(float lat, float lon, const char* name, const char* notes);

  // Outcome of a change to one waypoint. NotSaved: the waypoints file could
  // not be written (see kNotSaved); the change is then undone, so memory
  // matches the file.
  enum class Change : uint8_t { Ok, Invalid, NotSaved };
  // The command reply for Change::NotSaved.
  static constexpr char kReplyChangeNotSaved[] =
      "Error: Waypoint change not saved (no map loaded or write failed). Load the map and retry.";

  // Set notes for an existing waypoint
  static Change setNotes(int index, const char* notes);

  // Set name for an existing waypoint
  static Change setName(int index, const char* name);

  // File attachment management. Invalid: no such waypoint or file index, an
  // empty path, a full list, or a file that is already linked.
  static Change addFile(int waypointIndex, const char* filePath);
  static Change removeFile(int waypointIndex, int fileIndex);
  static int getFileCount(int waypointIndex);
  static const char* getFile(int waypointIndex, int fileIndex);
  static int findWaypointByName(const char* name);

  // Clear all waypoints. False when the write failed; the waypoints and the
  // navigation target are then kept.
  static bool clearAll();
  
  // Delete waypoint by index. False for an empty/invalid index, or when the
  // write failed (the waypoint and navigation target are then kept).
  static bool deleteWaypoint(int index);
  
  // Get waypoint by index
  static const Waypoint* getWaypoint(int index);
  
  // Get count of active waypoints
  static int getActiveCount();
  
  // Select waypoint as navigation target (-1 = none). The target is set in
  // memory either way; false when the waypoints file could not be written.
  static bool selectTarget(int index);
  static int getSelectedTarget() { return _selectedTarget; }
  
  // Calculate distance (meters) and bearing (degrees) from position to selected target
  static bool getDistanceBearing(float fromLat, float fromLon, 
                                  float& distanceM, float& bearingDeg);

  // Same, but look up waypoint by name (case-insensitive). Does not change selected target.
  static bool getDistanceBearingToName(const char* name, float fromLat, float fromLon,
                                       float& distanceM, float& bearingDeg);
  
  // Render waypoints on map
  static void renderWaypoints(MapRenderer* renderer, 
                               float centerLat, float centerLon,
                               int32_t scaleX, int32_t scaleY);
  
private:
  static Waypoint* _waypoints;
  static int _selectedTarget;  // -1 = none
  // How the load of the CURRENT map's waypoint file ended. saveWaypoints()
  // refuses unless it is savable (parsed cleanly, or legitimately ABSENT): a
  // failed load used to return with the PREVIOUS map's waypoints still live in
  // _waypoints, and the next mutation wrote them into THIS map's file.
  static ConfigLoad::Status _waypointsLoad;

  // Allocate the waypoint table on first map/waypoint use. Read-only paths
  // treat a null table as "no waypoints loaded".
  static bool ensureStorage();

  // Haversine distance/bearing to an active waypoint index
  static bool getDistanceBearingToIndex(int index, float fromLat, float fromLon,
                                        float& distanceM, float& bearingDeg);
};

// =============================================================================
// Global State & Functions
// =============================================================================

extern float gMapRotation;  // Rotation angle in degrees (0-360)

// Move the map center by accumulated screen-space steps using the dimensions
// and effective zoom of the surface that will render the result. The deltas use
// (0,-1)=N, (0,+1)=S, (+1,0)=E, (-1,0)=W. `frac` is the visible-axis fraction
// moved per step (0.10 = one-tenth of that axis). The shared projection helper
// keeps this geometry aligned with MapCore::renderMap.
void mapPanViewportSteps(int32_t stepsX, int32_t stepsY,
                         int viewportWidth, int viewportHeight,
                         float renderZoom, float frac = 0.10f);

// Command handlers
const char* cmd_map(const String& argsInput);
const char* cmd_mapload(const String& argsInput);
const char* cmd_mapunload(const String& argsInput);
const char* cmd_maplist(const String& argsInput);
const char* cmd_waypoint(const String& argsInput);
// The index in the reply of a completed `waypoint add` ("Added waypoint N: name",
// with or without the "OK: " stamp); -1 for any other reply.
int waypointAddedIndex(const char* reply);
const char* cmd_whereami(const String& argsInput);
const char* cmd_search(const String& argsInput);
const char* cmd_maporganize(const String& argsInput);

#else // !ENABLE_MAPS

// Stubs when maps are disabled — allows callers to compile without #if guards everywhere
class MapCore {
public:
  static bool hasValidMap() { return false; }
  static void unloadMap() {}
};

#endif // ENABLE_MAPS

#if ENABLE_MAPS
extern float gMapCenterLat;
extern float gMapCenterLon;
extern bool gMapCenterSet;
extern bool gMapManuallyPanned;
extern float gMapRotationVelocity;
extern float gMapVelocityLat;
extern float gMapVelocityLon;
extern float gMapZoom;
void mapsApplyPersistedSettings();
#endif

#endif // SYSTEM_MAPS_H
