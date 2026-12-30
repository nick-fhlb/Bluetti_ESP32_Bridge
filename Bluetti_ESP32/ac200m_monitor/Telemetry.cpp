#include "Telemetry.h"

#ifdef AC200M_HTTPS_ENABLED
#include "ac200m_https_config.h"

#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <time.h>

namespace {
constexpr uint32_t wifiRetryMs = 15000;
constexpr uint32_t requestTimeoutMs = 5000;
constexpr uint32_t maxSampleAgeMs = 30000;
constexpr time_t earliestSyncTime = 1704067200;  // 2024-01-01 UTC
QueueHandle_t queue;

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

  WiFiClientSecure tls;
  tls.setCACert(telemetryRootCa);
  tls.setHandshakeTimeout(requestTimeoutMs / 1000);
  HTTPClient http;
  if (strncmp(telemetryUrl, "https://", 8) != 0 || !http.begin(tls, telemetryUrl)) {
    return -1;
  }
  http.setConnectTimeout(requestTimeoutMs);
  http.setTimeout(requestTimeoutMs);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  http.setUserAgent("BluettiESP32/1.0");
  http.addHeader("Authorization", String("Bearer ") + telemetryWriteToken);
  http.addHeader("Content-Type", "application/json");
  const int status = http.POST(reinterpret_cast<uint8_t*>(body), size);
  http.end();
  return status;
}

void uploadTask(void*) {
  WiFi.persistent(false);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    Serial.printf("[WiFi] Disconnect reason=%u\n", info.wifi_sta_disconnected.reason);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (!WiFi.mode(WIFI_STA)) {
    Serial.println("[WiFi] Could not start station mode");
    vTaskDelete(nullptr);
    return;
  }
  // Pace retries so continuous Wi-Fi scans do not crowd out BLE on the same radio.
  WiFi.setAutoReconnect(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  const int networks = WiFi.scanNetworks();
  int bestRssi = -127;
  int channel = 0;
  for (int i = 0; i < networks; ++i) {
    if (WiFi.SSID(i) == telemetryWifiSsid && WiFi.RSSI(i) > bestRssi) {
      bestRssi = WiFi.RSSI(i);
      channel = WiFi.channel(i);
    }
  }
  WiFi.scanDelete();
  Serial.printf("[WiFi] Scan networks=%d target_channel=%d target_rssi=%d dBm\n",
                networks, channel, bestRssi);
  WiFi.begin(telemetryWifiSsid, telemetryWifiPassword);
  Serial.println("[WiFi] Connecting");

  bool connected = false;
  unsigned long lastWifiAttempt = millis();
  while (true) {
    Telemetry sample;
    if (WiFi.status() != WL_CONNECTED) {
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
        Serial.println("[WiFi] Connected; synchronizing clock");
        configTime(0, 0, "time.cloudflare.com", "pool.ntp.org");
        connected = true;
      }
      if (time(nullptr) >= earliestSyncTime &&
          xQueueReceive(queue, &sample, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (millis() - sample.uptimeMs <= maxSampleAgeMs) {
          const int status = upload(sample);
          Serial.printf("[HTTPS] sample_ms=%lu status=%d\n", sample.uptimeMs, status);
        }
        continue;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}
}  // namespace
#endif

void startTelemetryUpload() {
#ifdef AC200M_HTTPS_ENABLED
  queue = xQueueCreate(1, sizeof(Telemetry));
  if (queue == nullptr || xTaskCreate(uploadTask, "telemetry", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("[HTTPS] Could not start upload task");
    if (queue != nullptr) {
      vQueueDelete(queue);
      queue = nullptr;
    }
  }
#endif
}

void queueTelemetry(const Telemetry& sample) {
#ifdef AC200M_HTTPS_ENABLED
  if (queue != nullptr) {
    xQueueOverwrite(queue, &sample);
  }
#else
  (void)sample;
#endif
}
