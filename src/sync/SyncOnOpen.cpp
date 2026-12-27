#include <Arduino.h>
#include <CrossPointPosition.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <ProgressComparison.h>
#include <ProgressMapper.h>
#include <TrustedTime.h>
#include <WiFi.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "SyncEngine.h"
#include "WifiCredentialStore.h"
#include "activities/RenderLock.h"
#include "activities/reader/EpubReaderUtils.h"
#include "components/UITheme.h"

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

std::vector<WifiCredential> pickOpenNetworks() {
  const int16_t found = WiFi.scanNetworks(false, false, false, OPEN_SYNC_SCAN_MS_PER_CHANNEL);
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  std::vector<std::pair<int32_t, WifiCredential>> inRange;
  for (int16_t i = 0; i < found; i++) {
    auto cred = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (!cred) continue;
    const int32_t rssi = cred->ssid == last ? INT32_MAX : WiFi.RSSI(i);
    const auto same = std::find_if(inRange.begin(), inRange.end(),
                                   [&](const auto& entry) { return entry.second.ssid == cred->ssid; });
    if (same == inRange.end()) {
      inRange.emplace_back(rssi, std::move(*cred));
    } else if (rssi > same->first) {
      same->first = rssi;
    }
  }
  WiFi.scanDelete();

  std::vector<WifiCredential> picked;
  for (size_t i = 0; i < inRange.size() && i < 2; i++) {
    const auto best = std::max_element(inRange.begin(), inRange.end(),
                                       [](const auto& a, const auto& b) { return a.first < b.first; });
    picked.push_back(std::move(best->second));
    best->first = INT32_MIN;
  }
  return picked;
}

bool joinWifiForOpen() {
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  const std::vector<WifiCredential> networks = pickOpenNetworks();
  if (networks.empty()) {
    LOG_INF("SYNC", "Sync on open skipped: no saved network in range");
    return false;
  }

  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  for (const WifiCredential& network : networks) {
    LOG_INF("SYNC", "Sync on open: joining %s", network.ssid.c_str());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    const unsigned long joinDeadline = millis() + OPEN_SYNC_JOIN_TIMEOUT_MS;
    while (WiFi.status() != WL_CONNECTED && static_cast<long>(joinDeadline - millis()) > 0) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) return true;
    LOG_INF("SYNC", "Sync on open: join of %s timed out (status %d)", network.ssid.c_str(),
            static_cast<int>(WiFi.status()));
  }
  return false;
}

void tearDownOpenWifi() {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}

bool loadLocalOpenPosition(const std::shared_ptr<Epub>& epub, CrossPointPosition& localPos, float& localPercentage) {
  bool progressLoaded = false;
  int spineIndex = 0;
  int pageNumber = 0;
  int totalPages = 0;
  std::optional<uint32_t> visibleOffset;

  HalFile f;
  if (Storage.openFileForRead("SYNC", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[10];
    const int dataSize = f.read(data, sizeof(data));
    if (dataSize == 4 || dataSize == 6 || dataSize == 10) {
      spineIndex = data[0] + (data[1] << 8);
      pageNumber = data[2] + (data[3] << 8);
      if (pageNumber == UINT16_MAX) pageNumber = 0;
      progressLoaded = spineIndex >= 0 && spineIndex < epub->getSpineItemsCount();
    }
    if (progressLoaded && (dataSize == 6 || dataSize == 10)) {
      totalPages = data[4] + (data[5] << 8);
    }
    if (progressLoaded && dataSize == 10) {
      visibleOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                      (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
    }
  }

  if (!progressLoaded) {
    localPos = {0, 0, 0};
    localPercentage = 0.0f;
    return false;
  }

  localPos = {spineIndex, pageNumber, totalPages};
  localPos.hasResolvedSpineIndex = true;
  localPos.hasMappedPage = totalPages > 0;
  if (visibleOffset.has_value()) {
    localPos.visibleTextOffset = *visibleOffset;
    localPos.hasVisibleTextOffset = true;
  }
  const float intra =
      (totalPages > 1) ? std::clamp(static_cast<float>(pageNumber) / static_cast<float>(totalPages - 1), 0.0f, 1.0f)
                       : 0.0f;
  localPercentage = epub->calculateProgress(spineIndex, intra);
  return true;
}

CrossPointPosition mapRemoteOpenProgress(const std::shared_ptr<Epub>& epub, GfxRenderer& renderer,
                                         const KOReaderProgress& progress, const int currentSpineIndex,
                                         const int totalPagesInCurrentSpine) {
  const SavedProgressPosition koPos = {progress.progress, progress.percentage};
  CrossPointPosition mapped =
      ProgressMapper::toCrossPoint(epub, koPos, renderer, currentSpineIndex, totalPagesInCurrentSpine);
  if (!mapped.hasVisibleTextOffset && progress.position.has_value()) {
    const bool sameXPath = progress.position->xpath == progress.progress;
    if (const auto richMapped = ProgressMapper::fromRichPosition(epub, *progress.position, renderer, sameXPath)) {
      mapped = *richMapped;
    }
  }
  return mapped;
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

  uint16_t battery = 0;
  if (powerManager.readBatteryPercentage(battery) && battery < OPEN_SYNC_MIN_BATTERY_PCT) {
    LOG_INF("SYNC", "Sync on open skipped: battery %u%% is below %u%%", battery, OPEN_SYNC_MIN_BATTERY_PCT);
    return outcome;
  }

  WIFI_STORE.loadFromFile();
  if (WIFI_STORE.getCredentialCount() == 0) {
    LOG_INF("SYNC", "Sync on open skipped: no saved Wi-Fi networks");
    return outcome;
  }

  HalPowerManager::Lock powerLock;
  if (launchReason == ReaderLaunchReason::UserOpen) {
    GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    outcome.popupShown = true;
  }

  if (!joinWifiForOpen()) {
    openSyncSession.startWifiCooldown(millis());
    tearDownOpenWifi();
    return outcome;
  }

  outcome.networkUsed = true;
  openSyncSession.wifiRetryAfterMs = 0;
  WiFi.setSleep(false);
  trustedtime::startSync();

  Pull remote;
  {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
#endif
    remote = pull(bookPath, true);
  }
  tearDownOpenWifi();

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
    remotePos = mapRemoteOpenProgress(epub, renderer, remote.remote, hintSpine, hintTotalPages);
    if (remote.alternate.has_value()) {
      const CrossPointPosition alternatePos =
          mapRemoteOpenProgress(epub, renderer, *remote.alternate, hintSpine, hintTotalPages);
      if (selectRemoteRecord(remotePos, remote.remote.percentage, alternatePos, remote.alternate->percentage) ==
          RemoteRecordChoice::Alternate) {
        remote.remote = std::move(*remote.alternate);
        remotePos = alternatePos;
      }
    }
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
