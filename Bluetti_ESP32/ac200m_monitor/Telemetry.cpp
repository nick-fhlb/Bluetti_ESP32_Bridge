#include "Telemetry.h"

#if defined(AC200M_WIFI_ENABLED) && defined(AC200M_HTTPS_ENABLED)
#error "Choose either Wi-Fi diagnostics or HTTPS telemetry"
#endif

#if defined(AC200M_WIFI_ENABLED) || defined(AC200M_HTTPS_ENABLED)
#include <WiFi.h>
#include <esp_wifi.h>

#ifdef AC200M_WIFI_ENABLED
#include "ac200m_wifi_config.h"
#else
#include "ac200m_https_config.h"

#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#endif

namespace {
constexpr uint32_t wifiRetryMs = 15000;
uint8_t configuredStationMac[6];
#ifdef AC200M_HTTPS_ENABLED
constexpr uint32_t requestTimeoutMs = 5000;
constexpr uint32_t probeRetryMs = 30000;
constexpr uint32_t maxSampleAgeMs = 30000;
constexpr time_t earliestSyncTime = 1704067200;  // 2024-01-01 UTC
QueueHandle_t queue;
#endif

bool validMac(const uint8_t (&mac)[6]) {
  const uint8_t zero[6]{};
  return (mac[0] & 1) == 0 && memcmp(mac, zero, sizeof(mac)) != 0;
}

bool configureWifiMac() {
  uint8_t active[6]{};
  if (esp_wifi_get_mac(WIFI_IF_STA, active) == ESP_OK && validMac(active)) {
    return true;
  }
  // Wi-Fi initialization may clear the base MAC when the factory MAC is missing.
  const esp_err_t stopped = esp_wifi_stop();
  if (stopped != ESP_OK) {
    Serial.printf("[WiFi] Stopping station interface failed (%s)\n", esp_err_to_name(stopped));
    return false;
  }
  const esp_err_t assigned = esp_wifi_set_mac(WIFI_IF_STA, configuredStationMac);
  const esp_err_t restarted = esp_wifi_start();
  if (assigned != ESP_OK || restarted != ESP_OK) {
    Serial.printf("[WiFi] Assigning local MAC failed (%s, %s)\n",
                  esp_err_to_name(assigned), esp_err_to_name(restarted));
    return false;
  }
  if (esp_wifi_get_mac(WIFI_IF_STA, active) != ESP_OK ||
      memcmp(configuredStationMac, active, sizeof(active)) != 0) {
    Serial.println("[WiFi] Driver discarded the station MAC during startup");
    return false;
  }
  Serial.println("[WiFi] Assigned local address to station interface");
  return true;
}

#ifdef AC200M_HTTPS_ENABLED
int request(uint8_t* body = nullptr, size_t size = 0) {
  WiFiClientSecure tls;
  const char* protocols[] = {"http/1.1", nullptr};
  tls.setCACert(telemetryRootCa);
  tls.setAlpnProtocols(protocols);
  tls.setHandshakeTimeout(12);
  HTTPClient http;
  if (strncmp(telemetryUrl, "https://", 8) != 0 || !http.begin(tls, telemetryUrl)) {
    return -1;
  }
  http.setConnectTimeout(requestTimeoutMs);
  http.setTimeout(requestTimeoutMs);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  http.setUserAgent("BluettiESP32/1.0");
  http.addHeader("Authorization", String("Bearer ") + telemetryWriteToken);
  if (body != nullptr) {
    http.addHeader("Content-Type", "application/json");
  }
  const int status = http.sendRequest(body == nullptr ? "HEAD" : "POST", body, size);
  http.end();
  return status;
}

int upload(const Telemetry& sample) {
  char body[288];
  const int size = snprintf(
      body, sizeof(body),
      "{\"uptime_ms\":%lu,\"soc_pct\":%u,\"ac_input_w\":%u,\"dc_input_w\":%u,"
      "\"ac_output_w\":%u,\"dc_output_w\":%u,\"ac_on\":%s,\"dc_on\":%s,"
      "\"pack_centivolts\":%u}",
      sample.uptimeMs, sample.soc, sample.acInputWatts, sample.dcInputWatts,
      sample.acOutputWatts, sample.dcOutputWatts, sample.acOn ? "true" : "false",
      sample.dcOn ? "true" : "false", sample.packCentivolts);
  if (size < 0 || static_cast<size_t>(size) >= sizeof(body)) {
    return -1;
  }
  return request(reinterpret_cast<uint8_t*>(body), size);
}
#endif

bool wifiReady() {
  return WiFi.status() == WL_CONNECTED && static_cast<uint32_t>(WiFi.localIP()) != 0;
}

void networkTask(void*) {
  WiFi.persistent(false);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    Serial.printf("[WiFi] Disconnect reason=%u uptime_ms=%lu\n",
                  info.wifi_sta_disconnected.reason, millis());
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t) {
    Serial.printf("[WiFi] Lost IP uptime_ms=%lu\n", millis());
  }, ARDUINO_EVENT_WIFI_STA_LOST_IP);
  while (!WiFi.mode(WIFI_STA) || !configureWifiMac()) {
    Serial.println("[WiFi] Station initialization failed, retrying");
    WiFi.mode(WIFI_OFF);
    vTaskDelay(pdMS_TO_TICKS(wifiRetryMs));
  }
  // Pace retries so continuous Wi-Fi scans do not crowd out BLE on the same radio.
  WiFi.setAutoReconnect(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.begin(telemetryWifiSsid, telemetryWifiPassword);
  Serial.println("[WiFi] Connecting");

  bool connected = false;
#ifdef AC200M_HTTPS_ENABLED
  bool probePending = false;
  unsigned long nextProbe = 0;
#endif
  unsigned long lastWifiAttempt = millis();
  while (true) {
    if (!wifiReady()) {
      if (connected) {
        Serial.println("[WiFi] Connection lost");
        connected = false;
      }
      if (millis() - lastWifiAttempt >= wifiRetryMs) {
        Serial.printf("[WiFi] Retrying; status=%d\n", WiFi.status());
        WiFi.reconnect();
        lastWifiAttempt = millis();
      }
    } else {
      if (!connected) {
        Serial.printf("[WiFi] IP ready uptime_ms=%lu rssi=%d\n", millis(), WiFi.RSSI());
        connected = true;
#ifdef AC200M_HTTPS_ENABLED
        configTime(0, 0, "time.cloudflare.com", "pool.ntp.org");
        probePending = true;
        nextProbe = millis();
#endif
      }
#ifdef AC200M_HTTPS_ENABLED
      Telemetry sample;
      const bool clockReady = time(nullptr) >= earliestSyncTime;
      if (clockReady && probePending && static_cast<int32_t>(millis() - nextProbe) >= 0) {
        const int status = request();
        Serial.printf("[HTTPS] Connectivity check status=%d\n", status);
        probePending = status < 200 || status >= 300;
        nextProbe = millis() + probeRetryMs;
      }
      if (clockReady &&
          xQueueReceive(queue, &sample, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (millis() - sample.uptimeMs <= maxSampleAgeMs) {
          const int status = upload(sample);
          Serial.printf("[HTTPS] sample_ms=%lu status=%d\n", sample.uptimeMs, status);
        }
        continue;
      }
#endif
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}
bool startNetwork(const uint8_t (&stationMac)[6]) {
  memcpy(configuredStationMac, stationMac, sizeof(configuredStationMac));
#ifdef AC200M_HTTPS_ENABLED
  queue = xQueueCreate(1, sizeof(Telemetry));
  if (queue == nullptr) {
    Serial.println("[HTTPS] Could not allocate telemetry queue");
    return false;
  }
#endif
  Serial.printf("[WiFi] Starting after valid BLE sample uptime_ms=%lu\n", millis());
  if (xTaskCreate(networkTask, "telemetry", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("[WiFi] Could not start network task");
#ifdef AC200M_HTTPS_ENABLED
    vQueueDelete(queue);
    queue = nullptr;
#endif
    return false;
  }
  return true;
}
}  // namespace
#endif

void handleTelemetry(const Telemetry& sample, const uint8_t (&stationMac)[6]) {
#if defined(AC200M_WIFI_ENABLED) || defined(AC200M_HTTPS_ENABLED)
  // Only the BLE polling task calls this, once per validated response.
  static bool started = false;
  if (!started) {
    started = startNetwork(stationMac);
    if (!started) {
      return;
    }
  }
#ifdef AC200M_WIFI_ENABLED
  const bool ready = wifiReady();
  Serial.printf("[WiFi] sample_ms=%lu ready=%d rssi=%d\n", sample.uptimeMs, ready,
                ready ? WiFi.RSSI() : 0);
#else
  xQueueOverwrite(queue, &sample);
#endif
#else
  (void)sample;
  (void)stationMac;
#endif
}
