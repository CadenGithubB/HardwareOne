#include "System_ImageManager.h"
#include "System_Clock.h"   // Clock::isValidEpoch — one epoch-validity vocabulary
#include "System_Events.h"  // systemEventPost — event register producer
#include "System_Settings.h"
#include "System_Debug.h"
#include "System_DebugJson.h"  // serializeJsonListToDebugBuffer
#include "System_Utils.h"
#include "System_Command.h"
#include "System_AuthIdentity.h"  // currentAuthContext — imagedelete removes as its caller
#include "System_MemUtil.h"  // PSRAM_JSON_DOC
#include <ArduinoJson.h>
#include "System_ESPNow.h"
#include "System_Mutex.h"
#include "System_VFS.h"
#include "System_Filesystem.h"  // filesystemReady

#include <esp_heap_caps.h>
#include <stdint.h>
#include <time.h>
#include "System_CommandRegistry.h"

#include "System_Camera_DVP.h"

// Global instance
ImageManager gImageManager;

// ============================================================================
// ImageManager Implementation
// ============================================================================

ImageManager::ImageManager()
  : littleFsAvailable(false), imageCounter(0) {
}

ImageManager::~ImageManager() {
}

bool ImageManager::init() {
  littleFsAvailable = filesystemReady;
  lfsStaleSwept = false;  // a fresh mount gets one stale-temporary sweep

  if (littleFsAvailable) {
    ensureCaptureFolder(IMAGE_STORAGE_LITTLEFS);
    INFO_STORAGEF("[ImageManager] LittleFS available");
  }
  
  // Report the boot card; SD availability is asked of VFS per operation.
  const bool sd = initSd();

  return littleFsAvailable || sd;
}

bool ImageManager::initSd() {
  // VFS owns the SD mount; this only reports it. The capture folder is made,
  // and swept once per mount, when a save first prepares it.
  if (VFS::isSdAvailable()) {
    uint64_t totalBytes, usedBytes, freeBytes;
    if (VFS::getStats(VFS::SDCARD, totalBytes, usedBytes, freeBytes)) {
      INFO_STORAGEF("[ImageManager] SD card available via VFS, size: %lluMB", totalBytes / (1024 * 1024));
    } else {
      INFO_STORAGEF("[ImageManager] SD card available via VFS");
    }
    return true;
  } else {
    DEBUG_STORAGEF("[ImageManager] SD card not available (VFS mount failed)");
    return false;
  }
}

bool ImageManager::isSdAvailable() const { return VFS::isSdAvailable(); }

bool ImageManager::tierAvailable(bool isSd) const {
  return isSd ? VFS::isSdAvailable() : littleFsAvailable;
}

String ImageManager::getMountPrefix(ImageStorageLocation location) {
  switch (location) {
    case IMAGE_STORAGE_SD:
      return "/sd";
    case IMAGE_STORAGE_LITTLEFS:
    default:
      return "";  // LittleFS is root
  }
}

String ImageManager::getCaptureFolder(ImageStorageLocation location) {
  String prefix = getMountPrefix(location);
  String folder = gSettings.cameraCaptureFolder;
  if (folder.length() == 0) folder = "/photos";
  if (!folder.startsWith("/")) folder = "/" + folder;
  return prefix + folder;
}

const char* ImageManager::captureFolderRejectReason(const String& folder) {
  // Mirror getCaptureFolder()'s leading-slash repair so "sd/x" and "/sd/x"
  // are judged the same way.
  const char* text = folder.c_str();
  if (*text == '/') ++text;
  if (strncmp(text, "sd", 2) == 0 && (text[2] == '\0' || text[2] == '/')) {
    return "Error: cameraCaptureFolder is a folder inside the chosen tier and must not start with /sd; "
           "use cameraStorageLocation to pick the tier";
  }
  if (folder.indexOf("..") >= 0) {
    return "Error: cameraCaptureFolder must not contain '..'";
  }
  return nullptr;
}


bool ImageManager::ensureCaptureFolder(ImageStorageLocation location) {
  const bool isSd = location == IMAGE_STORAGE_SD;
  if (!tierAvailable(isSd)) return false;

  String folder = getCaptureFolder(location);
  const char* storageName = isSd ? "SD" : "LittleFS";
  // trusted: confined to the configured capture folder of this tier.
  AuthContext sys = VFS::systemAuth(folder.c_str(), isSd ? "imgmgr.ensure_capture_folder.sd"
                                                        : "imgmgr.ensure_capture_folder");
  FsLockGuard guard("ImageManager.ensureCaptureFolder");
  if (!VFS::existsGuarded(folder, sys)) {
    if (!VFS::mkdirGuarded(folder, sys)) {
      ERROR_STORAGEF("[ImageManager] Failed to create folder on %s: %s", storageName, folder.c_str());
      return false;
    }
    INFO_STORAGEF("[ImageManager] Created folder on %s: %s", storageName, folder.c_str());
  }
  // Lazily, once per tier per mount, under the same lock: reclaim the
  // `.jpg.tmp` a reset mid-save leaves behind, which listings skip and
  // retention never sees. A card mounted after boot, or remounted, carries a
  // new VFS mount generation and gets its own sweep.
  if (isSd) {
    const uint32_t mount = VFS::sdMountGeneration();
    if (sdSweptGeneration != mount) {
      sdSweptGeneration = mount;
      sweepStaleTemporaries(location, folder);
    }
  } else if (!lfsStaleSwept) {
    lfsStaleSwept = true;
    sweepStaleTemporaries(location, folder);
  }
  return true;
}

// Only this owner writes `<image>.jpg.tmp` names, and it holds the filesystem
// lock while it does, so under the caller's lock every such entry is stale.
// Entries are collected first; the directory is closed before anything is
// removed. The same walk raises imageCounter past the highest counter name in
// the folder, so a no-clock photo after a reboot does not reuse a name.
void ImageManager::sweepStaleTemporaries(ImageStorageLocation location, const String& folder) {
  const bool isSd = location == IMAGE_STORAGE_SD;
  const AuthContext sys = VFS::systemAuth(folder.c_str(), isSd ? "imgmgr.sweep_stale.sd" : "imgmgr.sweep_stale");
  File dir = VFS::openGuarded(folder, "r", sys);
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return;
  }
  std::vector<String> stale;
  VFS::DirectoryReader reader(dir, folder);
  VFS::DirectoryEntry entry;
  while (reader.next(entry)) {
    if (entry.isFolder || entry.isVirtual) continue;
    if (entry.name.endsWith(".jpg.tmp") || entry.name.endsWith(".jpeg.tmp")) stale.push_back(entry.path);
    const long counter = counterOfPhotoName(entry.name);
    if (counter >= imageCounter) imageCounter = (int)counter + 1;
  }
  dir.close();
  unsigned removed = 0;
  for (const String& path : stale) {
    if (VFS::removeGuarded(path, sys)) ++removed;
    else WARN_STORAGEF("[ImageManager] Could not remove stale photo temporary %s", path.c_str());
  }
  if (removed) {
    INFO_STORAGEF("[ImageManager] Removed %u stale photo temporar%s on %s", removed,
                  removed == 1 ? "y" : "ies", isSd ? "SD" : "LittleFS");
  }
}

String ImageManager::generateFilename() {
  // Generate filename with timestamp if available, otherwise use counter
  char filename[64];
  time_t now = time(nullptr);
  
  if (Clock::isValidEpoch(now)) {  // was a hand-rolled year-2024 threshold
    struct tm tmLocal;
    localtime_r(&now, &tmLocal);
    snprintf(filename, sizeof(filename), "img_%04d%02d%02d_%02d%02d%02d.jpg",
             tmLocal.tm_year + 1900, tmLocal.tm_mon + 1, tmLocal.tm_mday,
             tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
  } else {
    // No valid time, use counter
    snprintf(filename, sizeof(filename), "img_%06d.jpg", imageCounter++);
  }
  
  return String(filename);
}

String ImageManager::captureAndSave(ImageStorageLocation location, ImageSaveReport* report) {
  if (report) *report = ImageSaveReport();
#if ENABLE_CAMERA_SENSOR
  if (!gCameraRunning) {
    ERROR_CAMERAF("[ImageManager] Camera not enabled");
    if (report) report->capture = ImageSaveFailure::CameraOff;
    return "";
  }
  
  size_t len = 0;
  uint8_t* data = captureFrame(&len);
  if (!data || len == 0) {
    ERROR_CAMERAF("[ImageManager] Failed to capture frame");
    if (report) report->capture = ImageSaveFailure::NoFrame;
    return "";
  }
  
  String result = saveImage(data, len, location, report);
  free(data);
  
  return result;
#else
  ERROR_CAMERAF("[ImageManager] Camera not compiled in");
  if (report) report->capture = ImageSaveFailure::NoCamera;
  return "";
#endif
}

// Free space a photo never eats into: the shared LittleFS reserve (FILE-3).
#define MIN_FREE_SPACE_BYTES (VFS::logReserveBytes())

String ImageManager::saveImage(const uint8_t* data, size_t len, ImageStorageLocation location,
                               ImageSaveReport* report) {
  ImageSaveReport unread;
  ImageSaveReport& outcome = report ? *report : unread;
  outcome = ImageSaveReport();
  if (!data || len == 0 || len > SIZE_MAX - MIN_FREE_SPACE_BYTES) {
    outcome.capture = ImageSaveFailure::NoFrame;
    return "";
  }

  const size_t requiredSpace = len + MIN_FREE_SPACE_BYTES;
  const String filename = generateFilename();
  auto saveTo = [&](ImageStorageLocation target) -> String {
    const bool isSd = target == IMAGE_STORAGE_SD;
    const char* storageName = isSd ? "SD" : "LittleFS";
    // Notes why this tier got no copy.
    auto refused = [&](ImageSaveFailure why) -> String {
      (isSd ? outcome.sd : outcome.internal) = why;
      return "";
    };
    if (!tierAvailable(isSd)) {
      ERROR_STORAGEF("[ImageManager] %s not available", storageName);
      return refused(ImageSaveFailure::TierUnavailable);
    }

    String path = getCaptureFolder(target);
    if (!path.concat("/") || !path.concat(filename)) return refused(ImageSaveFailure::WriteFailed);
    String normalizedPath;
    const VFS::StorageType storage = isSd ? VFS::SDCARD : VFS::INTERNAL;
    if (!normalizeFsPath(path, normalizedPath) || VFS::getStorageType(normalizedPath) != storage) {
      ERROR_STORAGEF("[ImageManager] Invalid capture path for %s: %s (cameraCaptureFolder=\"%s\" must be a "
                     "folder inside the tier cameraStorageLocation selects)",
                     storageName, path.c_str(), gSettings.cameraCaptureFolder.c_str());
      return refused(ImageSaveFailure::FolderOutsideTier);
    }
    path = normalizedPath;
    String temporary = path;
    if (temporary.length() != path.length() || !temporary.concat(".tmp")) return refused(ImageSaveFailure::WriteFailed);
    // trusted: the file and its ".tmp" sibling sit in this tier's capture folder.
    AuthContext sys = VFS::systemAuth(getCaptureFolder(target).c_str(),
                                      isSd ? "imgmgr.save_sd" : "imgmgr.save_image_lfs");
    FsLockGuard guard("ImageManager.saveImage");
    uint64_t total = 0, used = 0, free = 0;
    if (!VFS::getStats(storage, total, used, free)) {
      ERROR_STORAGEF("[ImageManager] %s storage statistics unavailable", storageName);
      return refused(ImageSaveFailure::WriteFailed);
    }
    if (free < requiredSpace) {
      ERROR_STORAGEF("[ImageManager] %s low on space: %llu free, need %u",
                     storageName, (unsigned long long)free, (unsigned)requiredSpace);
      return refused(ImageSaveFailure::LowSpace);
    }
    if (!ensureCaptureFolder(target)) return refused(ImageSaveFailure::WriteFailed);
    // Never replace a photo: the counter restarts with each boot and a
    // timestamp name lasts one second. A name taken as a photo, or as a
    // temporary left by a failed cleanup, moves this copy to <name>_1.jpg ..
    // <name>_99.jpg. The probe and the publish run under this one lock.
    static constexpr unsigned kMaxNameSuffix = 99;
    for (unsigned suffix = 1; VFS::existsGuarded(path, sys) || VFS::existsGuarded(temporary, sys); ++suffix) {
      if (suffix > kMaxNameSuffix || !normalizedPath.endsWith(".jpg")) {
        ERROR_STORAGEF("[ImageManager] No free photo name on %s for %s", storageName, filename.c_str());
        return refused(ImageSaveFailure::WriteFailed);
      }
      const int stem = (int)normalizedPath.length() - 4;  // normalizedPath keeps the unsuffixed name
      char tail[12];
      snprintf(tail, sizeof(tail), "_%u.jpg", suffix);
      String candidate = normalizedPath.substring(0, stem);
      if ((int)candidate.length() != stem || !candidate.concat(tail)) return refused(ImageSaveFailure::WriteFailed);
      String candidateTemporary = candidate;
      if (candidateTemporary.length() != candidate.length() || !candidateTemporary.concat(".tmp")) {
        return refused(ImageSaveFailure::WriteFailed);
      }
      path = candidate;
      temporary = candidateTemporary;
    }

    File f = VFS::openGuarded(temporary, "w", sys, /*create=*/true);
    if (!f || f.isDirectory()) return refused(ImageSaveFailure::WriteFailed);
    const size_t written = f.write(data, len);
    f.flush();
    // Match checked text saves: Arduino exposes no flush/close result, so
    // require every available completion signal before publishing success.
    const bool complete = written == len && !f.getWriteError() && f.size() == len;
    f.close();
    if (!isSd && written) VFS::noteLittleFsBytesWritten(written);
    if (!complete || !VFS::replaceFileGuarded(temporary, path, sys)) {
      if (!complete) {
        ERROR_STORAGEF("[ImageManager] Incomplete image write: %s (%u/%u bytes)",
                       temporary.c_str(), (unsigned)written, (unsigned)len);
      } else {
        ERROR_STORAGEF("[ImageManager] Failed to replace image: %s", path.c_str());
      }
      if (isSd) VFS::noteSdWriteFailure("image save");
      // This attempt owns only its temporary.
      if (!VFS::removeGuarded(temporary, sys)) {
        ERROR_STORAGEF("[ImageManager] Failed to remove temporary image: %s", temporary.c_str());
      }
      return refused(ImageSaveFailure::WriteFailed);
    }
    INFO_STORAGEF("[ImageManager] Saved to %s: %s (%u bytes)", storageName, path.c_str(), (unsigned)len);
    return path;
  };

  String internalPath;
  String sdPath;
  if (location != IMAGE_STORAGE_SD) internalPath = saveTo(IMAGE_STORAGE_LITTLEFS);
  if (location == IMAGE_STORAGE_SD || location == IMAGE_STORAGE_BOTH) sdPath = saveTo(IMAGE_STORAGE_SD);
  const String& fullPath = internalPath.length() ? internalPath : sdPath;
  if (fullPath.length() == 0) {
    ERROR_STORAGEF("[ImageManager] Failed to save image: %s", filename.c_str());
    return "";
  }

  // Emit one event after both attempts have closed their files and released
  // their guards. BOTH reports its internal path.
  // The final name: a tier that found the generated one taken wrote a suffix.
  const String savedName = fullPath.substring(fullPath.lastIndexOf('/') + 1);
  systemEventPost(SYSEVT_PHOTO_SAVED, savedName.c_str(), fullPath.c_str());
  // Rotate each tier that got a copy; BOTH writes two.
  if (internalPath.length()) enforceMaxImages(IMAGE_STORAGE_LITTLEFS);
  if (sdPath.length()) enforceMaxImages(IMAGE_STORAGE_SD);
  return fullPath;
}

std::vector<ImageInfo> ImageManager::listImages(ImageStorageLocation location) {
  std::vector<ImageInfo> images;
  const bool isSd = location == IMAGE_STORAGE_SD;
  if (!tierAvailable(isSd)) return images;

  String folder = getCaptureFolder(location);
  FsLockGuard guard("ImageManager.listImages");
  File dir = VFS::openGuarded(folder, "r",
                            VFS::systemAuth(folder.c_str(), isSd ? "imgmgr.list_sd" : "imgmgr.list_images"));
  if (!dir || !dir.isDirectory()) return images;

  // SD modification times determine retention order. LittleFS retains its
  // filename-based ordering and does not need the extra timestamp stat.
  VFS::DirectoryReader reader(dir, folder, /*includeModifiedTime=*/isSd);
  VFS::DirectoryEntry entry;
  while (reader.next(entry)) {
    if (entry.isFolder ||
        !(entry.name.endsWith(".jpg") || entry.name.endsWith(".jpeg"))) continue;
    ImageInfo info;
    info.filename = entry.name;
    info.fullPath = entry.path;
    info.size = entry.size;
    info.timestamp = isSd ? entry.modifiedAt : 0;
    info.location = isSd ? IMAGE_STORAGE_SD : IMAGE_STORAGE_LITTLEFS;
    info.isOnSd = isSd;
    images.push_back(info);
  }
  dir.close();
  return images;
}

int ImageManager::getImageCount(ImageStorageLocation location) {
  return listImages(location).size();
}

bool ImageManager::managedImagePath(const String& path, String& normalizedPath,
                                    bool& isSd) {
  if (!normalizeFsPath(path, normalizedPath)) {
    WARN_STORAGEF("[ImageManager] Rejected invalid image path: %s", path.c_str());
    return false;
  }

  isSd = VFS::getStorageType(normalizedPath) == VFS::SDCARD;
  const ImageStorageLocation location =
      isSd ? IMAGE_STORAGE_SD : IMAGE_STORAGE_LITTLEFS;
  String normalizedRoot;
  if (!normalizeFsPath(getCaptureFolder(location), normalizedRoot)) {
    ERROR_STORAGEF("[ImageManager] Invalid configured capture folder");
    return false;
  }
  const bool underCaptureRoot =
      normalizedRoot == "/"
          ? normalizedPath.length() > 1 && normalizedPath[0] == '/'
          : normalizedPath.length() > normalizedRoot.length() &&
                normalizedPath.startsWith(normalizedRoot) &&
                normalizedPath[normalizedRoot.length()] == '/';
  if (!underCaptureRoot ||
      !(normalizedPath.endsWith(".jpg") || normalizedPath.endsWith(".jpeg"))) {
    WARN_STORAGEF("[ImageManager] Rejected path outside managed JPEG folder: %s",
                  normalizedPath.c_str());
    return false;
  }
  return true;
}

uint8_t* ImageManager::getImage(const String& path, size_t* outLen) {
  if (outLen) *outLen = 0;

  String normalizedPath;
  bool isSd = false;
  if (!managedImagePath(path, normalizedPath, isSd)) return nullptr;

  File f;
  size_t len = 0;
  {
    FsLockGuard guard("ImageManager.getImage.open");
    if (!tierAvailable(isSd)) return nullptr;
    f = VFS::openGuarded(normalizedPath, "r",
                         VFS::systemAuth(getCaptureFolder(isSd ? IMAGE_STORAGE_SD : IMAGE_STORAGE_LITTLEFS).c_str(),
                                         "imgmgr.get_image"));
    if (f) len = f.size();
  }
  if (!f) return nullptr;

  if (len < 2) {
    WARN_STORAGEF("[ImageManager] Rejected image length %u for %s",
                  (unsigned)len, normalizedPath.c_str());
    FsLockGuard guard("ImageManager.getImage.close_invalid_length");
    f.close();
    return nullptr;
  }

  const uint32_t imageCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  if (len > heap_caps_get_largest_free_block(imageCaps)) {
    WARN_STORAGEF("[ImageManager] No contiguous PSRAM block for %u-byte image",
                  (unsigned)len);
    FsLockGuard guard("ImageManager.getImage.close_no_psram_block");
    f.close();
    return nullptr;
  }

  uint8_t* buf = (uint8_t*)ps_alloc(len, AllocPref::RequirePsram,
                                    "image.manager.jpeg");
  if (!buf) {
    FsLockGuard guard("ImageManager.getImage.close_psram_oom");
    f.close();
    return nullptr;
  }

  size_t bytesRead = 0;
  {
    FsLockGuard guard("ImageManager.getImage.read");
    bytesRead = f.read(buf, len);
    f.close();
  }

  if (bytesRead != len || buf[0] != 0xFF || buf[1] != 0xD8) {
    WARN_STORAGEF("[ImageManager] Invalid/short JPEG read: got=%u expected=%u path=%s",
                  (unsigned)bytesRead, (unsigned)len, normalizedPath.c_str());
    ps_free(buf);
    return nullptr;
  }

  if (outLen) *outLen = len;
  return buf;
}

bool ImageManager::deleteImage(const String& path, const AuthContext& ctx, const char** why) {
  auto refused = [&](const char* reply) {
    if (why) *why = reply;
    return false;
  };
  String normalizedPath;
  bool isSd = false;
  if (!managedImagePath(path, normalizedPath, isSd)) {
    // images lists bare file names under a Folder line; the path is both.
    return refused("Error: Not a photo in the capture folder. Give the full path: the folder that images "
                   "(or images sd) shows, then a file name from its list.");
  }
  if (!tierAvailable(isSd)) {
    return refused(isSd ? "Error: SD card not available. Run sdmount and retry."
                        : "Error: Internal storage not available. Check it with fsusage.");
  }

  FsLockGuard guard("ImageManager.deleteImage");
  if (VFS::removeGuarded(normalizedPath, ctx)) return true;
  return refused("Error: Photo not found or delete not permitted. Check the full path: the folder that images "
                 "(or images sd) shows, then a file name from its list.");
}

bool ImageManager::deleteOldestImages(int count, ImageStorageLocation location) {
  std::vector<ImageInfo> images = listImages(location);
  if (images.empty() || count <= 0) return true;
  
  // Sort by timestamp (oldest first) - for SD
  // For LittleFS, sort by filename which should be chronological
  std::sort(images.begin(), images.end(), [](const ImageInfo& a, const ImageInfo& b) {
    if (a.timestamp != 0 && b.timestamp != 0) {
      return a.timestamp < b.timestamp;
    }
    return a.filename < b.filename;
  });
  
  // trusted: retention removes only paths listImages produced inside the
  // capture folder, so no caller identity exists to confine it further.
  const AuthContext retention = VFS::systemAuth(
      getCaptureFolder(location).c_str(),
      location == IMAGE_STORAGE_SD ? "imgmgr.delete.sd" : "imgmgr.delete_image");
  int deleted = 0;
  for (int i = 0; i < count && i < (int)images.size(); i++) {
    if (deleteImage(images[i].fullPath, retention)) {
      deleted++;
      INFO_STORAGEF("[ImageManager] Deleted old image: %s", images[i].fullPath.c_str());
    }
  }
  
  return deleted > 0;
}

bool ImageManager::enforceMaxImages(ImageStorageLocation location) {
  int maxImages = gSettings.cameraMaxStoredImages;
  if (maxImages <= 0) return true;  // Unlimited
  
  int currentCount = getImageCount(location);
  if (currentCount > maxImages) {
    int toDelete = currentCount - maxImages;
    return deleteOldestImages(toDelete, location);
  }
  
  return true;
}

StorageStats ImageManager::getStorageStats(ImageStorageLocation location) {
  StorageStats stats = {0, 0, 0, 0, false};
  const bool isSd = location == IMAGE_STORAGE_SD;
  if (!tierAvailable(isSd)) return stats;

  uint64_t total = 0, used = 0, free = 0;
  if (!VFS::getStats(isSd ? VFS::SDCARD : VFS::INTERNAL, total, used, free)) return stats;
  stats.totalBytes = total;
  stats.usedBytes = used;
  stats.freeBytes = free;
  stats.imageCount = getImageCount(isSd ? IMAGE_STORAGE_SD : IMAGE_STORAGE_LITTLEFS);
  stats.available = true;
  return stats;
}

// ============================================================================
// CLI Commands
// ============================================================================

const char* cmd_capture(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  ImageStorageLocation location = (ImageStorageLocation)gSettings.cameraStorageLocation;

  // One optional tier token; without it cameraStorageLocation decides.
  CommandArgs a(argsInput);
  if (a.has(1)) return "Error: unexpected argument — usage: capture [littlefs|lfs|sd|both]";
  if (a.has(0)) {
    const String& tier = a.arg(0);
    if (tier.equalsIgnoreCase("sd")) {
      location = IMAGE_STORAGE_SD;
    } else if (tier.equalsIgnoreCase("littlefs") || tier.equalsIgnoreCase("lfs")) {
      location = IMAGE_STORAGE_LITTLEFS;
    } else if (tier.equalsIgnoreCase("both")) {
      location = IMAGE_STORAGE_BOTH;
    } else {
      return "Error: unknown storage — usage: capture [littlefs|lfs|sd|both]";
    }
  }

  ImageSaveReport report;
  String result = gImageManager.captureAndSave(location, &report);
  
  if (result.length() > 0) {
    EXT_RAM_BSS_ATTR static char buf[192];
    const char* tier = nullptr;
    const char* reason = nullptr;
    if (report.missingCopy(tier, reason)) {
      snprintf(buf, sizeof(buf), "Captured: %s (%s copy not saved: %s)", result.c_str(), tier, reason);
    } else {
      snprintf(buf, sizeof(buf), "Captured: %s", result.c_str());
    }
    return buf;
  }
  return report.failureReply();
}

const char* cmd_images(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  // An optional tier (littlefs|lfs|sd) and an optional json, in either order.
  ImageStorageLocation location = IMAGE_STORAGE_LITTLEFS;
  bool wantJson = false, tierGiven = false;
  CommandArgs a(argsInput);
  for (int i = 0; i < a.count(); ++i) {
    const String& token = a.arg(i);
    if (!wantJson && token.equalsIgnoreCase("json")) {
      wantJson = true;
    } else if (!tierGiven && token.equalsIgnoreCase("sd")) {
      location = IMAGE_STORAGE_SD;
      tierGiven = true;
    } else if (!tierGiven && (token.equalsIgnoreCase("littlefs") || token.equalsIgnoreCase("lfs"))) {
      tierGiven = true;
    } else {
      return "Error: unexpected argument — usage: images [littlefs|lfs|sd] [json]";
    }
  }

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();
  int pos = 0;
  
  // Get storage stats
  StorageStats stats = gImageManager.getStorageStats(location);
  const char* locName = (location == IMAGE_STORAGE_SD) ? "SD" : "LittleFS";

  if (wantJson) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    doc["location"] = locName;
    doc["available"] = stats.available;
    JsonArray arr;
    if (stats.available) {
      doc["usedBytes"]  = (unsigned long long)stats.usedBytes;
      doc["totalBytes"] = (unsigned long long)stats.totalBytes;
      doc["imageCount"] = stats.imageCount;
      arr = doc["images"].to<JsonArray>();
      for (const auto& img : gImageManager.listImages(location)) {
        JsonObject o = arr.add<JsonObject>();
        o["filename"] = img.filename;
        o["size"]     = (unsigned long)img.size;
      }
    }
    // More photos than the buffer holds: the last-listed entries are dropped
    // and the reply says "truncated"; imageCount still gives the total.
    const char* reply = serializeJsonListToDebugBuffer(doc, arr);
    return reply ? reply : kCommandReplyOutOfMemory;
  }

  if (!stats.available) {
    snprintf(buf, 1024, "Error: %s not available", locName);
    return buf;
  }
  
  pos += snprintf(buf + pos, 1024 - pos, "=== Images on %s ===\n", locName);
  // The list below holds bare file names; imagedelete and imagesend take this folder plus a name.
  pos += snprintf(buf + pos, 1024 - pos, "Folder: %s\n", gImageManager.getCaptureFolder(location).c_str());
  pos += snprintf(buf + pos, 1024 - pos, "Storage: %llu/%llu KB (%d images)\n\n",
                  (unsigned long long)(stats.usedBytes / 1024),
                  (unsigned long long)(stats.totalBytes / 1024),
                  stats.imageCount);
  
  std::vector<ImageInfo> images = gImageManager.listImages(location);
  
  if (images.empty()) {
    pos += snprintf(buf + pos, 1024 - pos, "(no images)\n");
    if (location == IMAGE_STORAGE_SD) {
      pos += snprintf(buf + pos, 1024 - pos, "Hint: to take a photo, run 'capture sd'; for internal storage, run 'images'\n");
    } else {
      pos += snprintf(buf + pos, 1024 - pos, "Hint: to take a photo, run 'capture'; for SD-card photos, run 'images sd'\n");
    }
  } else {
    for (const auto& img : images) {
      pos += snprintf(buf + pos, 1024 - pos, "  %s (%lu bytes)\n",
                      img.filename.c_str(), (unsigned long)img.size);
      if (pos >= 900) {
        const int left = (int)(images.size() - (&img - &images[0])) - 1;
        if (left > 0) pos += snprintf(buf + pos, 1024 - pos, "  ... (%d more)\n", left);
        break;
      }
    }
  }
  
  return buf;
}

const char* cmd_imagedelete(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedToken(a, 0, path);
  if (qerr) return qerr;
  if (a.has(1)) return "Error: unexpected argument — usage: imagedelete \"<path>\"";

  const char* why = nullptr;
  if (gImageManager.deleteImage(path, currentAuthContext(), &why)) {
    // A user delete: status polls show the internal capacity reading at any
    // age, so mark it stale for one fresh re-read. Not in deleteImage itself,
    // which retention also calls on every capture that rotates old photos.
    if (VFS::getStorageType(path) != VFS::SDCARD) VFS::invalidateStatsSnapshot(VFS::INTERNAL);
    return "Image deleted";
  }
  return why ? why : "Error: Photo not deleted. Check the full path: the folder that images (or images sd) shows, "
                     "then a file name from its list.";
}

const char* cmd_imagesend(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  // Parse: <device> "<path>" or <device> <target-user> <target-pass> "<path>"
  // (no implicit "send most recent"). Like espnowsendfile: without a login only
  // the bond partner takes the photo; the login (an account on the receiver)
  // lets any mesh device take it, up to 1 MB per sender.
#define IMAGESEND_USAGE \
  "imagesend <device> \"<path>\" | imagesend <device> <target-user> <target-pass> \"<path>\""

  CommandArgs a(argsInput);
  const bool withLogin = a.has(3);
  if (!a.has(1) || (a.has(2) && !withLogin)) {
    return "Error: invalid arguments — Usage: " IMAGESEND_USAGE;
  }

  String device = a.arg(0);
  String recvUser = withLogin ? a.arg(1) : String();
  String recvPassword = withLogin ? a.arg(2) : String();
  String path;
  const char* qerr = requireQuotedToken(a, withLogin ? 3 : 1, path);
  if (qerr) return qerr;
  if (a.has(4)) return "Error: unexpected argument — usage: " IMAGESEND_USAGE;
#undef IMAGESEND_USAGE

#if ENABLE_ESPNOW
  // Without a running ESP-NOW no device resolves.
  if (!gEspNow || !gEspNow->initialized) return "Error: ESP-NOW not initialized. Run 'openespnow' first.";
#else
  // No openespnow in this build either, so the reply does not name it.
  return "Error: imagesend needs ESP-NOW, which is not in this firmware build. "
         "Build the firmware with ESP-NOW to send photos to another device.";
#endif

  uint8_t mac[6];
  if (!resolveDeviceNameOrMac(device, mac)) {
    EXT_RAM_BSS_ATTR static char errBuf[160];
    snprintf(errBuf, sizeof(errBuf), "Error: Device '%s' not found. Use 'espnowdevices' to see paired devices.",
             device.c_str());
    return errBuf;
  }
  // Only a saved photo is sent, by its normalized path; espnowsendfile is the
  // command for any other file.
  String photoPath;
  bool photoOnSd = false;
  if (!gImageManager.managedImagePath(path, photoPath, photoOnSd)) {
    return "Error: Not a photo in the capture folder (the folder that images or images sd shows). "
           "Send any other file with espnowsendfile.";
  }
  if (!VFS::existsGuarded(photoPath, currentAuthContext())) return kFileReplyMissingOrDenied;
  
  // The receiver's answer decides the reply (1.0 step 7): Stored, Unknown or
  // an error with the reason.
  // With a login the receiver refuses a push over 1 MB (or one that takes this
  // device's inbox there past 1 MB) as too_large; without one (nullptr) only
  // the bond partner takes it, up to the 4 MB stream limit.
  const FileSendOutcome out = sendFileToMacResult(mac, photoPath, kEspNowFileKindFile,
                                                  withLogin ? recvUser.c_str() : nullptr,
                                                  withLogin ? recvPassword.c_str() : nullptr);
  if (out.result == FileSendResult::Stored) {
    EXT_RAM_BSS_ATTR static char buf[160];
    snprintf(buf, sizeof(buf), "Stored %s on %s (%lu bytes)", path.c_str(), device.c_str(),
             (unsigned long)out.bytesStored);
    cliHint("the image is in the peer's /espnow/received/ inbox");
    return buf;
  }
  if (out.result == FileSendResult::NoSession) {
    // Nothing was sent: the encrypted session is still being opened.
    EXT_RAM_BSS_ATTR static char noSessionBuf[160];
    snprintf(noSessionBuf, sizeof(noSessionBuf), ESPNOW_NO_SESSION_REPLY_FMT, device.c_str());
    return noSessionBuf;
  }
  EXT_RAM_BSS_ATTR static char failBuf[200];
  if (out.result == FileSendResult::Unknown) {
    snprintf(failBuf, sizeof(failBuf),
             "Unknown: the image went to %s, but it did not confirm within 10 s that it is stored. "
             "Check its /espnow/received/ inbox.", device.c_str());
    return failBuf;
  }
  snprintf(failBuf, sizeof(failBuf), "Error: the image was not stored on %s: %s.", device.c_str(),
           out.why && out.why[0] ? out.why : "failed");
  return failBuf;
}

// Command registration
// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
extern const CommandEntry imageCommands[] = {
  {"capture", "Capture and save image: capture [littlefs|lfs|sd|both]", false, cmd_capture, "Usage: capture [littlefs|lfs|sd|both]"},
  {"images", "List saved images: images [littlefs|lfs|sd] [json]", false, cmd_images, "Usage: images [littlefs|lfs|sd] [json]"},
  {"imagedelete", "Delete image: imagedelete \"<path>\"", true, cmd_imagedelete, "Usage: imagedelete \"<path>\""},
  {"imagesend", "Send image via ESP-NOW: imagesend <device> \"<path>\" (bond partner only) or imagesend <device> <target-user> <target-pass> \"<path>\" (an account ON THE RECEIVER; any mesh device) (waits for the receiver's answer: Stored, Error or Unknown)", true, cmd_imagesend, "Usage: imagesend <device> \"<path>\"\n       imagesend <device> <target-user> <target-pass> \"<path>\"\n       Without a login only the bond partner takes the photo (up to 4 MB). With one, the receiver checks it (any account but a guest) and refuses a photo over 1 MB, or one that would take this device's inbox there over 1 MB, as too_large.\n       Blocks until the receiver answers; a stored image is in the peer's /espnow/received/ inbox. An error names why it was not stored; Unknown means no answer came (check the inbox)."},
};

extern const size_t imageCommandsCount = sizeof(imageCommands) / sizeof(imageCommands[0]);
