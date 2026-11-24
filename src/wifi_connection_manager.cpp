#include "wifi_connection_manager.h"

#include <ESP8266WiFi.h>
extern "C" {
#include <user_interface.h>
}

#include "defaults.h"
#include "log.h"

namespace {

constexpr uint32_t kStationConnectTimeoutMs = 15000;  // Station join attempt before falling back to AP.
constexpr uint16_t kStationConnectPollMs = 250;       // Status poll interval during a join.
constexpr uint32_t kApClientIpTimeoutMs = 10000;     // Wait for a new AP client to be leased an IP.
constexpr uint32_t kApAddressTimeoutMs = 5000;       // Bounded wait for softAPIP() after softAP().
constexpr uint32_t kStationRetryIntervalMs = 5UL * 60UL * 1000UL;  // Idle-AP scan period for the home network.

WiFiEventHandler apStationConnectedHandler;     // Keeps the SDK subscription alive.
WiFiEventHandler apStationDisconnectedHandler;  // Keeps the SDK subscription alive.
WifiConnectionManager* activeManager = nullptr;  // Target of the static SDK event callbacks.

bool isSecureNetwork(uint8_t encryptionType) {
  return encryptionType != ENC_TYPE_NONE;
}

void onApStationConnected(const WiFiEventSoftAPModeStationConnected& event) {
  // I2C (used by LOG_PRINTF via logCurrentTime) is unsafe in WiFi event
  // callbacks - defer to tick() which runs from loop().
  if (activeManager) {
    activeManager->onApClientConnected(event.mac);
  }
}

void onApStationDisconnected(const WiFiEventSoftAPModeStationDisconnected& event) {
  // Same deferral rule as onApStationConnected.
  if (activeManager) {
    activeManager->onApClientDisconnected(event.mac);
  }
}

void formatMac(const uint8_t mac[6], char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

}  // namespace

// -----------------------------------------------------------------------------
// WifiConnectionManager
// -----------------------------------------------------------------------------

void WifiConnectionManager::begin(const WifiConfig& config) {
  activeManager = this;
  m_config = config;
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  // Resolve before the station attempt, not inside startAccessPoint(): status()
  // reports the AP name in station mode too, and every consumer must see the
  // same value this manager would actually advertise.
  m_apSsid = resolveApSsid();

  if (!m_config.staSsid.isEmpty() &&
      tryStationConnect(m_config.staSsid, m_config.staPassword)) {
    m_mode = WifiMode::kStation;
    LOG_PRINTF("STA \"%s\" connected  IP: %s",
               m_config.staSsid.c_str(),
               WiFi.localIP().toString().c_str());
    return;
  }

  startAccessPoint();
}

void WifiConnectionManager::onApClientConnected(const uint8_t* mac) {
  memcpy(m_apClientMac, mac, 6);
  m_apClientLookupStartedMs = millis();
  m_apClientConnectedPending = true;
}

void WifiConnectionManager::onApClientDisconnected(const uint8_t* mac) {
  memcpy(m_apDisconnectedMac, mac, 6);
  m_apClientDisconnectedPending = true;
}

void WifiConnectionManager::tick() {
  retryStationIfDue();

  if (m_apClientDisconnectedPending) {
    m_apClientDisconnectedPending = false;
    char mac[18];
    formatMac(m_apDisconnectedMac, mac);
    // The station is already gone from the SDK's list, so its IP can only
    // come from the mapping remembered at connect time.
    if ((memcmp(m_apDisconnectedMac, m_lastClientMac, sizeof(m_lastClientMac)) == 0) &&
        m_lastClientIp.isSet()) {
      LOG_PRINTF("AP client disconnected  IP: %s  MAC: %s",
                 m_lastClientIp.toString().c_str(), mac);
    } else {
      LOG_PRINTF("AP client disconnected  MAC: %s", mac);
    }
  }

  if (!m_apClientConnectedPending) return;

  station_info* station = wifi_softap_get_station_info();
  for (station_info* current = station; current != nullptr;
       current = STAILQ_NEXT(current, next)) {
    if (memcmp(current->bssid, m_apClientMac, sizeof(m_apClientMac)) != 0) continue;
    const IPAddress ip(current->ip);
    if (ip != IPAddress(0, 0, 0, 0)) {
      LOG_PRINTF("AP client connected  IP: %s", ip.toString().c_str());
      memcpy(m_lastClientMac, m_apClientMac, sizeof(m_lastClientMac));
      m_lastClientIp = ip;
      m_apClientConnectedPending = false;
    }
    break;
  }
  wifi_softap_free_station_info();

  if (m_apClientConnectedPending &&
      (static_cast<uint32_t>(millis() - m_apClientLookupStartedMs) >=
       kApClientIpTimeoutMs)) {
    LOG_PRINTLN("AP client connected but no IP address was assigned");
    m_apClientConnectedPending = false;
  }
}

WifiRuntimeStatus WifiConnectionManager::status() const {
  WifiRuntimeStatus runtime;
  runtime.mode = m_mode;
  runtime.connected = WiFi.status() == WL_CONNECTED;
  runtime.ssid = runtime.connected ? WiFi.SSID() : String();
  runtime.ip = runtime.connected ? WiFi.localIP().toString() : String();
  runtime.apSsid = m_apSsid;
  runtime.apIp = WiFi.softAPIP().toString();
  return runtime;
}

// Asynchronous: a blocking scan inside the request stalled it while the radio
// hopped channels, dropping the AP client mid-request. The page polls until
// "scanning" disappears. Shares scan state with retryStationIfDue(), which
// only runs while no client is connected.
void WifiConnectionManager::scanNetworks(JsonDocument& doc) {
  int8_t count = WiFi.scanComplete();
  if (count == WIFI_SCAN_FAILED) {  // No scan running and no unread results.
    WiFi.scanNetworks(true);
    count = WIFI_SCAN_RUNNING;
  }
  if (count == WIFI_SCAN_RUNNING) {
    doc["scanning"] = true;
    return;
  }

  JsonArray networks = doc["networks"].to<JsonArray>();
  for (int i = 0; i < count; ++i) {
    JsonObject network = networks.add<JsonObject>();
    network["ssid"] = WiFi.SSID(i);
    network["rssi"] = WiFi.RSSI(i);
    network["secure"] = isSecureNetwork(WiFi.encryptionType(i));
  }
  WiFi.scanDelete();  // The next request starts a fresh scan.
}

bool WifiConnectionManager::connectAndSave(ConfigManager& configManager,
                                           const String& ssid,
                                           const String& password) {
  if (ssid.isEmpty()) {
    return false;
  }

  WifiConfig next = configManager.wifiConfig();
  next.staSsid = ssid;
  next.staPassword = password;
  if (!configManager.saveWifiConfig(next)) {
    LOG_PRINTLN("WiFi connect save failed: complete config write failed");
    return false;
  }
  m_config = next;
  return true;
}

// An empty configured SSID means "use the name a bare ESP8266 would pick":
// ESP_ plus the last three bytes of the soft-AP MAC. Persisting the sentinel
// rather than the resolved name is what lets the user clear the field on
// /wifi to return to it.
String WifiConnectionManager::resolveApSsid() const {
  if (!m_config.apSsid.isEmpty()) {
    return m_config.apSsid;
  }
  uint8_t mac[6] = {};
  WiFi.softAPmacAddress(mac);
  char derived[12];
  snprintf(derived, sizeof(derived), "ESP_%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(derived);
}

// After a power cut the clock often boots before the router and falls back to
// AP. While no one uses the AP, scan in the background every few minutes and
// reboot into station mode once the home network is back on the air.
// shortcut: a hidden home SSID never shows in scans, so it needs a manual reboot.
void WifiConnectionManager::retryStationIfDue() {
  // A join that failed for any other reason (e.g. a wrong password) would fail
  // again after the reboot, turning the retry into a reboot loop.
  if ((m_mode != WifiMode::kAccessPoint) || !m_stationRetryAllowed) return;
  if (WiFi.softAPgetStationNum() > 0) {  // Never disturb a connected client.
    m_apIdleSinceMs = millis();
    return;
  }

  const int8_t result = WiFi.scanComplete();
  if (result == WIFI_SCAN_RUNNING) return;
  if (result >= 0) {
    for (int8_t i = 0; i < result; ++i) {
      if (WiFi.SSID(i) == m_config.staSsid) {
        LOG_PRINTF("STA \"%s\" is back - rebooting to connect", m_config.staSsid.c_str());
        ESP.restart();
      }
    }
    WiFi.scanDelete();
    m_apIdleSinceMs = millis();
    return;
  }

  if (millis() - m_apIdleSinceMs < kStationRetryIntervalMs) return;
  m_apIdleSinceMs = millis();  // A scan that fails to start retries next interval.
  WiFi.scanNetworks(true);
}

bool WifiConnectionManager::tryStationConnect(const String& ssid, const String& password) {
  LOG_PRINTF("Connecting to STA \"%s\"...", ssid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());

  const uint32_t deadline = millis() + kStationConnectTimeoutMs;
  while ((WiFi.status() != WL_CONNECTED) && (millis() < deadline)) {
    delay(kStationConnectPollMs);
    yield();
  }

  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  const wl_status_t failure = WiFi.status();
  LOG_PRINTF("STA connect failed, status=%d", static_cast<int>(failure));
  m_stationRetryAllowed = (failure == WL_NO_SSID_AVAIL);
  WiFi.disconnect();
  return false;
}

// softAP() defaults to channel 1, the most crowded 2.4 GHz channel. With the
// AP on channel 1 (2026-07-13), a page load showed loss in every phase --
// conn:1023 (one SYN retransmit) and dl:4612 for a ~2 KB body -- so survey
// the air once and start the AP on the quietest primary channel. The logged
// scores double as RF-environment evidence.
uint8_t WifiConnectionManager::pickLeastCongestedChannel() {
  const uint8_t candidates[] = {1, 6, 11};
  int32_t scores[3] = {0, 0, 0};
  const int count = WiFi.scanNetworks();
  if (count <= 0) {
    return 1;
  }
  for (int i = 0; i < count; ++i) {
    const int32_t channel = WiFi.channel(i);
    int32_t rssi = WiFi.RSSI(i);
    if (rssi < -100) rssi = -100;
    for (size_t c = 0; c < 3; ++c) {
      // A 20 MHz transmission bleeds into channels within +/-4; stronger
      // neighbors contribute more congestion.
      if (abs(channel - candidates[c]) <= 4) {
        scores[c] += 100 + rssi;
      }
    }
  }
  WiFi.scanDelete();
  size_t best = 0;
  for (size_t c = 1; c < 3; ++c) {
    if (scores[c] < scores[best]) best = c;
  }
  LOG_PRINTF("AP channel survey (%d networks): ch1=%ld ch6=%ld ch11=%ld -> channel %u",
             count,
             static_cast<long>(scores[0]),
             static_cast<long>(scores[1]),
             static_cast<long>(scores[2]),
             candidates[best]);
  return candidates[best];
}

void WifiConnectionManager::startAccessPoint() {
  m_mode = WifiMode::kAccessPoint;
  m_apIdleSinceMs = millis();
  const uint8_t channel = pickLeastCongestedChannel();
  // AP_STA from the start: scans need STA, and switching AP -> AP_STA -> AP per
  // scan can restart the AP and drop the phone that asked for the scan.
  WiFi.mode(WIFI_AP_STA);
  // Confirmed on stock settings (2026-07-13): transfers to a power-save
  // client stall mid-body (TRUNCATED wrote 906 of 1236 bytes, healthy heap).
  // The ESP8266's 11n softAP path is the known-bad case when buffering for
  // dozing clients; forcing 802.11g avoids it. Reintroduce further tweaks
  // one at a time, only against observed evidence.
  WiFi.setPhyMode(WIFI_PHY_MODE_11G);
  // Keep the default 100 TU beacon interval: 50 TU was tried against the
  // power-save Android client (2026-07-13) and produced frequent TRUNCATED
  // transfers instead of helping.
  if (!WiFi.softAP(m_apSsid.c_str(), m_config.apPassword.c_str(), channel)) {
    // With no station credentials the AP is the only way back into the device,
    // so a rejected credential pair must not leave it dark. sanitizeWifiConfig
    // should have prevented this; retry on the compiled defaults regardless.
    LOG_PRINTF("softAP rejected \"%s\" - retrying with default credentials",
               m_apSsid.c_str());
    const WifiConfig defaults = defaultWifiConfig();
    m_config.apSsid = defaults.apSsid;
    m_config.apPassword = defaults.apPassword;
    m_apSsid = resolveApSsid();
    if (!WiFi.softAP(m_apSsid.c_str(), m_config.apPassword.c_str(), channel)) {
      LOG_PRINTLN("softAP failed on default credentials - no access point is running");
      return;
    }
  }
  // Full power (20.5 dBm) draws supply-drooping TX spikes over USB; long
  // frames (multi-segment page bodies) are the first casualties, and supply
  // sag varies run to run -- matching the observed inconsistency between
  // otherwise-identical test sessions (2026-07-13).
  WiFi.setOutputPower(17.0f);

  // Bounded: softAP() can report success while the DHCP server never comes up,
  // and an open-ended wait here would hang the device before the web server
  // ever starts.
  const uint32_t deadline = millis() + kApAddressTimeoutMs;
  while ((WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) && (millis() < deadline)) {
    delay(10);
    yield();
  }
  if (WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
    LOG_PRINTF("AP \"%s\" started but never received an IP address", m_apSsid.c_str());
  } else {
    LOG_PRINTF("AP \"%s\" started  IP: %s",
               m_apSsid.c_str(),
               WiFi.softAPIP().toString().c_str());
  }

  apStationConnectedHandler =
      WiFi.onSoftAPModeStationConnected(onApStationConnected);
  apStationDisconnectedHandler =
      WiFi.onSoftAPModeStationDisconnected(onApStationDisconnected);
}
