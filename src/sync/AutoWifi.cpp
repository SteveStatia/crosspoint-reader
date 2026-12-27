#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <I18n.h>
#include <Logging.h>
#include <TrustedTime.h>
#include <WiFi.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "SyncEngine.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"

namespace {
std::vector<WifiCredential> pickNetworks(const syncEngine::AutoWifiOptions& options) {
  std::vector<WifiCredential> picked;
  if (!options.alwaysScan && WIFI_STORE.getCredentialCount() <= 1) {
    if (auto only = WIFI_STORE.getCredentialAt(0)) picked.push_back(std::move(*only));
    return picked;
  }

  const int16_t found = WiFi.scanNetworks(false, false, false, options.scanMsPerChannel);
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  std::vector<std::pair<int32_t, WifiCredential>> inRange;
  for (int16_t i = 0; i < found; i++) {
    auto cred = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (!cred) continue;
    // ESP32 scan returns one entry per BSSID.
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

  for (size_t i = 0; i < inRange.size() && i < 2; i++) {
    const auto best = std::max_element(inRange.begin(), inRange.end(),
                                       [](const auto& a, const auto& b) { return a.first < b.first; });
    picked.push_back(std::move(best->second));
    best->first = INT32_MIN;
  }
  return picked;
}
}  // namespace

syncEngine::AutoWifiResult syncEngine::joinSavedWifi(GfxRenderer& renderer, const AutoWifiOptions& options) {
  AutoWifiResult result;
  if (WiFi.status() == WL_CONNECTED) {
    result.connected = true;
    return result;
  }

  uint16_t battery = 0;
  if (!powerManager.readBatteryPercentage(battery)) {
    LOG_INF("WIFI", "Battery level unreadable; joining WiFi anyway");
  } else if (battery < options.minBatteryPct) {
    LOG_INF("WIFI", "Auto WiFi skipped: battery %u%% is below %u%%", battery, options.minBatteryPct);
    return result;
  }

  WIFI_STORE.loadFromFile();
  if (WIFI_STORE.getCredentialCount() == 0) {
    LOG_INF("WIFI", "Auto WiFi skipped: no saved Wi-Fi networks");
    return result;
  }

  if (options.showPopup) {
    GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    result.popupShown = true;
  }

  result.attempted = true;
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  const std::vector<WifiCredential> networks = pickNetworks(options);
  if (networks.empty()) {
    LOG_INF("WIFI", "Auto WiFi skipped: no saved network in range");
    disconnectWifi();
    return result;
  }

  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  for (const WifiCredential& network : networks) {
    LOG_INF("WIFI", "Joining %s", network.ssid.c_str());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    const unsigned long joinDeadline = millis() + options.joinTimeoutMs;
    while (WiFi.status() != WL_CONNECTED && static_cast<long>(joinDeadline - millis()) > 0) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) {
      WiFi.setSleep(false);
      trustedtime::startSync();
      result.connected = true;
      return result;
    }
    LOG_INF("WIFI", "Join of %s timed out (status %d)", network.ssid.c_str(), static_cast<int>(WiFi.status()));
  }

  disconnectWifi();
  return result;
}

void syncEngine::disconnectWifi() {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}
