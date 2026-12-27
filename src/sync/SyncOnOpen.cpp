#include <Arduino.h>
#include <CrossPointPosition.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <ProgressComparison.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "SyncEngine.h"
#include "activities/RenderLock.h"
#include "activities/reader/EpubReaderUtils.h"
#include "activities/reader/ProgressFile.h"

namespace {
constexpr uint8_t OPEN_SYNC_MIN_BATTERY_PCT = 5;
constexpr uint16_t OPEN_SYNC_SCAN_MS_PER_CHANNEL = 120;
constexpr unsigned long OPEN_SYNC_JOIN_TIMEOUT_MS = 6000;
constexpr unsigned long OPEN_SYNC_RETRY_COOLDOWN_MS = 5UL * 60 * 1000;
constexpr size_t OPEN_SYNC_MAX_TRACKED_BOOKS = 16;

struct OpenSyncSession {
  std::vector<std::string> syncedPaths;
  unsigned long wifiRetryAfterMs = 0;

  bool hasSynced(const std::string& path) const {
    return std::find(syncedPaths.begin(), syncedPaths.end(), path) != syncedPaths.end();
  }

  void markSynced(const std::string& path) {
    if (hasSynced(path)) return;
    if (syncedPaths.size() >= OPEN_SYNC_MAX_TRACKED_BOOKS) {
      syncedPaths.erase(syncedPaths.begin());
    }
    syncedPaths.push_back(path);
  }

  bool inWifiCooldown(const unsigned long now) const {
    return wifiRetryAfterMs != 0 && static_cast<long>(wifiRetryAfterMs - now) > 0;
  }

  void startWifiCooldown(const unsigned long now) {
    const unsigned long deadline = now + OPEN_SYNC_RETRY_COOLDOWN_MS;
    wifiRetryAfterMs = deadline != 0 ? deadline : 1;
  }
};

OpenSyncSession openSyncSession;

bool loadLocalOpenPosition(const std::shared_ptr<Epub>& epub, CrossPointPosition& localPos, float& localPercentage) {
  ProgressFile::SavedProgress saved;
  if (!ProgressFile::read(epub->getCachePath(), saved) || saved.spineIndex < 0 ||
      saved.spineIndex >= epub->getSpineItemsCount()) {
    localPos = {0, 0, 0};
    localPercentage = 0.0f;
    return false;
  }

  localPos = {saved.spineIndex, saved.pageNumber, saved.totalPages};
  localPos.hasResolvedSpineIndex = true;
  localPos.hasMappedPage = saved.totalPages > 0;
  if (saved.visibleTextOffset.has_value()) {
    localPos.visibleTextOffset = *saved.visibleTextOffset;
    localPos.hasVisibleTextOffset = true;
  }
  const float intra =
      (saved.totalPages > 1)
          ? std::clamp(static_cast<float>(saved.pageNumber) / static_cast<float>(saved.totalPages - 1), 0.0f, 1.0f)
          : 0.0f;
  localPercentage = epub->calculateProgress(saved.spineIndex, intra);
  return true;
}
}  // namespace

syncEngine::OpenSyncOutcome syncEngine::syncOnOpen(const std::string& bookPath, GfxRenderer& renderer,
                                                   const ReaderLaunchReason launchReason) {
  OpenSyncOutcome outcome{};
  if (launchReason == ReaderLaunchReason::InternalReload || !KOREADER_STORE.getSyncOnOpen() ||
      !KOREADER_STORE.hasCredentials() || !FsHelpers::hasEpubExtension(bookPath) ||
      openSyncSession.hasSynced(bookPath) || openSyncSession.inWifiCooldown(millis())) {
    return outcome;
  }

  HalPowerManager::Lock powerLock;
  const AutoWifiResult wifi = joinSavedWifi(renderer, {OPEN_SYNC_MIN_BATTERY_PCT, OPEN_SYNC_SCAN_MS_PER_CHANNEL,
                                                     OPEN_SYNC_JOIN_TIMEOUT_MS, true,
                                                     launchReason == ReaderLaunchReason::UserOpen});
  outcome.popupShown = wifi.popupShown;
  if (!wifi.connected) {
    if (wifi.attempted) openSyncSession.startWifiCooldown(millis());
    return outcome;
  }

  outcome.networkUsed = true;
  openSyncSession.wifiRetryAfterMs = 0;

  Pull remote;
  {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
#endif
    remote = pull(bookPath, true);
  }
  disconnectWifi();

  if (!remote.documentHash.empty() && remote.extensionsSynced &&
      (remote.result == KOReaderSyncClient::OK || remote.result == KOReaderSyncClient::NOT_FOUND)) {
    openSyncSession.markSynced(bookPath);
  }

  if (remote.result != KOReaderSyncClient::OK || remote.documentHash.empty() || !remote.extensionsSynced) {
    return outcome;
  }

  auto epub = std::make_shared<Epub>(bookPath, "/.crosspoint");
  epub->setupCacheDir();
  if (!epub->load(false, true)) {
    LOG_ERR("SYNC", "Sync on open: could not load the book");
    return outcome;
  }

  CrossPointPosition localPos{};
  float localPercentage = 0.0f;
  const bool progressLoaded = loadLocalOpenPosition(epub, localPos, localPercentage);
  const int hintSpine = progressLoaded ? localPos.spineIndex : -1;
  const int hintTotalPages = progressLoaded ? localPos.totalPages : 0;

  CrossPointPosition remotePos;
  {
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
    remotePos = resolveRemotePosition(epub, renderer, remote.remote, remote.alternate, hintSpine, hintTotalPages);
  }

  if (compareProgress(localPos, localPercentage, remotePos, remote.remote.percentage) ==
      ProgressComparison::RemoteAhead) {
    std::optional<uint32_t> offset;
    if (remotePos.hasVisibleTextOffset) offset = remotePos.visibleTextOffset;
    outcome.progressUpdated =
        EpubReaderUtils::saveProgress(*epub, remotePos.spineIndex, remotePos.pageNumber, 0, offset);
  }

  return outcome;
}
