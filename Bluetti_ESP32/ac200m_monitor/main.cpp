#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <atomic>
#include <esp_mac.h>

#include "../DeviceType.h"
#include "../Device_AC200M.h"
#include "../utils.h"
#include "Telemetry.h"

namespace {
constexpr uint8_t stationId = 1;
constexpr uint8_t readRegisters = 0x03;
constexpr uint8_t firstRegister = 0x24;
constexpr uint8_t registerCount = 0x5C - firstRegister + 1;
constexpr size_t payloadSize = registerCount * 2;
constexpr size_t responseSize = 3 + payloadSize + 2;
constexpr unsigned long pollIntervalMs = 20000;
constexpr unsigned long replyTimeoutMs = 5000;
constexpr unsigned long retryDelayMs = 500;
constexpr unsigned long backoffMs = 4000;
constexpr unsigned maxRetries = 7;
constexpr int noAdvertisement = 128;  // Outside the signed byte range of BLE RSSI.

const NimBLEUUID bluettiService(uint16_t{0xff00});
const NimBLEUUID requestUuid(uint16_t{0xff02});
const NimBLEUUID responseUuid(uint16_t{0xff01});

struct Notification {
  size_t length;
  uint8_t data[responseSize];
};

QueueHandle_t notifications;
uint8_t stationMac[6];
NimBLEClient* client;
NimBLERemoteCharacteristic* requests;
unsigned long nextPoll;
unsigned long nextConnect;
unsigned failedAttempts;

// Only the loop task starts connections. NimBLE callbacks run on the host task.
class StationScanner : public NimBLEAdvertisedDeviceCallbacks {
 public:
  NimBLEAddress target;
  std::atomic<int> rssi{noAdvertisement};

  void onResult(NimBLEAdvertisedDevice* device) override {
    const auto address = device->getAddress();
    // NimBLE-Arduino 1.4.3's isConnectable() misses legacy ADV_IND (type 0).
    const auto type = device->getAdvType();
    if (address == target && address.getType() == target.getType() &&
        (type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND || type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND)) {
      rssi.store(device->getRSSI());
    }
  }
} station;

class LinkEvents : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient*) override {
    Serial.printf("[BLE] Disconnected uptime_ms=%lu\n", millis());
  }
} linkEvents;

bool configureLocalAddress(uint8_t (&address)[6]) {
  const uint8_t empty[6]{};
  if (esp_efuse_mac_get_default(address) == ESP_OK && memcmp(address, empty, sizeof(address)) != 0 &&
      (address[0] & 1) == 0) {
    return true;
  }

  // Keep a stable local address on boards with a missing factory MAC.
  Preferences settings;
  if (!settings.begin("ac200m", false)) {
    return false;
  }
  if (settings.getBytesLength("base-mac") != sizeof(address) ||
      settings.getBytes("base-mac", address, sizeof(address)) != sizeof(address) ||
      (address[0] & 3) != 2) {
    esp_fill_random(address, sizeof(address));
    address[0] = (address[0] & 0xfc) | 2;
    if (settings.putBytes("base-mac", address, sizeof(address)) != sizeof(address)) {
      return false;
    }
  }
  if (esp_base_mac_addr_set(address) != ESP_OK) {
    return false;
  }
  Serial.println("[BLE] Factory MAC unavailable; using a local address from NVS");
  return true;
}

void receiveNotification(NimBLERemoteCharacteristic*, uint8_t* data, size_t length, bool) {
  Notification notification{};
  if (length <= sizeof(notification.data)) {
    notification.length = length;
    memcpy(notification.data, data, length);
  }
  xQueueSend(notifications, &notification, 0);
}

bool selectStation() {
  #ifdef AC200M_BLE_ADDRESS
  station.target = NimBLEAddress(AC200M_BLE_ADDRESS, AC200M_BLE_ADDRESS_TYPE);
  return true;
  #else
  NimBLEScan* scanner = NimBLEDevice::getScan();
  NimBLEScanResults results = scanner->start(5, false);
  const int seen = results.getCount();
  int matches = 0;
  for (int i = 0; i < seen; ++i) {
    auto device = results.getDevice(i);
    const auto name = device.getName();
    if (name.compare(0, 6, "AC200M") != 0) {
      continue;
    }
    station.target = device.getAddress();
    ++matches;
    Serial.printf("[BLE] Found %s at %s (address type %u, advertisement type %u, RSSI %d dBm)\n",
                  name.c_str(), station.target.toString().c_str(), station.target.getType(),
                  device.getAdvType(), device.getRSSI());
  }
  scanner->clearResults();

  if (matches != 1) {
    Serial.printf("[BLE] Expected one AC200M, found %d among %d advertisements\n", matches, seen);
    return false;
  }
  return true;
  #endif
}

bool connectStation() {
  static bool selected = false;
  auto* scanner = NimBLEDevice::getScan();
  if (!selected) {
    if (!selectStation()) {
      return false;
    }
    scanner->setAdvertisedDeviceCallbacks(&station);
    selected = true;
  }

  station.rssi.store(noAdvertisement);
  if (!scanner->start(5, nullptr, false)) {
    Serial.println("[BLE] Scan failed");
    return false;
  }
  while (scanner->isScanning() && station.rssi.load() == noAdvertisement) {
    delay(1);
  }
  if (!scanner->stop() || station.rssi.load() == noAdvertisement) {
    Serial.println("[BLE] No connectable station advertisement");
    return false;
  }
#ifdef AC200M_BLE_TRIAL_INTERVALS
  // One trial per attempt. Units are 1.25 ms for connections and 0.625 ms for scanning.
  struct Trial { uint16_t minimum, maximum, scan; };
  static constexpr Trial trials[] = {
      {24, 40, 16}, {12, 12, 48}, {24, 24, 96}, {40, 40, 16},
      {16, 16, 32}, {32, 32, 80}, {60, 60, 48}, {24, 40, 160}};
  static_assert(sizeof(trials) / sizeof(trials[0]) == maxRetries + 1, "One trial per retry");
  const auto& trial = trials[failedAttempts];
  client->setConnectionParams(trial.minimum, trial.maximum, 0, 600, trial.scan, trial.scan);
#endif
  Serial.printf("[BLE] Connecting attempt=%u rssi=%d uptime_ms=%lu\n",
                failedAttempts + 1, station.rssi.load(), millis());
  if (!client->connect(station.target)) {
    Serial.printf("[BLE] Connection failed (NimBLE status %d)\n", client->getLastError());
    return false;
  }

  auto* service = client->getService(bluettiService);
  if (service == nullptr) {
    Serial.printf("[BLE] FF00 discovery failed status=%d connected=%d\n",
                  client->getLastError(), client->isConnected());
    client->disconnect();
    return false;
  }
  requests = service->getCharacteristic(requestUuid);
  auto* responses = service->getCharacteristic(responseUuid);
  if (requests == nullptr || !requests->canWrite() || responses == nullptr ||
      !responses->canNotify() || !responses->subscribe(true, receiveNotification, true)) {
    Serial.println("[BLE] Cannot set up the request and notification characteristics");
    client->disconnect();
    return false;
  }
  Serial.printf("[BLE] Connected MTU=%u uptime_ms=%lu\n", client->getMTU(), millis());
  return true;
}

bool readTelemetry(uint8_t (&response)[responseSize]) {
  xQueueReset(notifications);
  uint8_t request[] = {stationId, readRegisters, 0, firstRegister, 0, registerCount, 0, 0};
  const uint16_t crc = modbus_crc(request, 6);
  request[6] = crc & 0xff;
  request[7] = crc >> 8;
  if (!requests->writeValue(request, sizeof(request), true)) {
    return false;
  }

  const unsigned long started = millis();
  size_t used = 0;
  while (millis() - started < replyTimeoutMs) {
    Notification chunk;
    if (!client->isConnected()) {
      return false;
    }
    if (!xQueueReceive(notifications, &chunk, pdMS_TO_TICKS(100))) {
      continue;
    }
    if (chunk.length == 0 || chunk.length > sizeof(response) - used) {
      return false;
    }
    memcpy(response + used, chunk.data, chunk.length);
    used += chunk.length;
    if (used >= 3 &&
        (response[0] != stationId || response[1] != readRegisters || response[2] != payloadSize)) {
      Serial.printf("[BLE] Unexpected reply header %02x %02x %02x\n",
                    response[0], response[1], response[2]);
      return false;
    }
    if (used == sizeof(response)) {
      const uint16_t receivedCrc = response[used - 2] | (response[used - 1] << 8);
      if (modbus_crc(response, used - 2) != receivedCrc) {
        Serial.println("[BLE] CRC mismatch");
        return false;
      }
      return true;
    }
  }
  return false;
}

uint16_t fieldValue(const uint8_t* response, field_names name) {
  for (const auto& field : bluetti_device_state) {
    if (field.f_name == name && field.f_page == 0 && field.f_size == 1 &&
        field.f_offset >= firstRegister && field.f_offset < firstRegister + registerCount) {
      const size_t offset = 3 + 2 * (field.f_offset - firstRegister);
      return (response[offset] << 8) | response[offset + 1];
    }
  }
  return UINT16_MAX;
}

bool printTelemetry(const uint8_t* response) {
  const uint16_t soc = fieldValue(response, TOTAL_BATTERY_PERCENT);
  const uint16_t acOn = fieldValue(response, AC_OUTPUT_ON);
  const uint16_t dcOn = fieldValue(response, DC_OUTPUT_ON);
  if (soc > 100 || acOn > 1 || dcOn > 1) {
    Serial.printf("[BLE] Out-of-range status values (SOC=%u AC=%u DC=%u)\n", soc, acOn, dcOn);
    return false;
  }

  const Telemetry sample{
      millis(), soc, fieldValue(response, AC_INPUT_POWER), fieldValue(response, DC_INPUT_POWER),
      fieldValue(response, AC_OUTPUT_POWER), fieldValue(response, DC_OUTPUT_POWER),
      acOn != 0, dcOn != 0, fieldValue(response, INTERNAL_PACK_VOLTAGE),
  };
  Serial.printf(
      "[AC200M] uptime_ms=%lu soc_pct=%u ac_input_w=%u dc_input_w=%u "
      "ac_output_w=%u dc_output_w=%u ac_on=%u dc_on=%u pack_voltage_v=%.2f\n",
      sample.uptimeMs, sample.soc, sample.acInputWatts, sample.dcInputWatts,
      sample.acOutputWatts, sample.dcOutputWatts, sample.acOn, sample.dcOn,
      sample.packCentivolts / 100.0);
  handleTelemetry(sample, stationMac);
  return true;
}

void scheduleRetry() {
  if (++failedAttempts > maxRetries) {
    failedAttempts = 0;
    nextConnect = millis() + backoffMs;
  } else {
    nextConnect = millis() + retryDelayMs;
  }
}
}  // namespace

void setup() {
  Serial.begin(115200);
  Serial.println("[AC200M] Read-only BLE monitor");
  if (!configureLocalAddress(stationMac)) {
    Serial.println("[BLE] Could not initialize a valid local address");
    return;
  }
  NimBLEDevice::init("");
#ifdef AC200M_BLE_HIGH_POWER
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_DEFAULT);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_SCAN);
  Serial.printf("[BLE] TX default=%d scan=%d dBm\n",
                NimBLEDevice::getPower(ESP_BLE_PWR_TYPE_DEFAULT),
                NimBLEDevice::getPower(ESP_BLE_PWR_TYPE_SCAN));
#endif
  NimBLEDevice::setMTU(185);
  auto* scanner = NimBLEDevice::getScan();
  scanner->setActiveScan(false);
  scanner->setInterval(10);
  scanner->setWindow(10);
  client = NimBLEDevice::createClient();
  notifications = xQueueCreate(8, sizeof(Notification));
  if (client == nullptr || notifications == nullptr) {
    Serial.println("[AC200M] Could not allocate BLE client or notification queue");
    return;
  }
  client->setClientCallbacks(&linkEvents, false);
  client->setConnectTimeout(7);
}

void loop() {
  if (client == nullptr || notifications == nullptr) {
    delay(1000);
    return;
  }
  if (!client->isConnected()) {
    requests = nullptr;
    if (static_cast<int32_t>(millis() - nextConnect) < 0) {
      delay(20);
      return;
    }
    if (!connectStation()) {
      requests = nullptr;
      scheduleRetry();
      return;
    }
    nextPoll = millis();
  }
  if (requests == nullptr || static_cast<int32_t>(millis() - nextPoll) < 0) {
    delay(20);
    return;
  }

  nextPoll = millis() + pollIntervalMs;
  uint8_t response[responseSize];
  if (readTelemetry(response) && printTelemetry(response)) {
    failedAttempts = 0;
    nextConnect = millis();
  } else {
    Serial.printf("[BLE] No valid telemetry reply uptime_ms=%lu\n", millis());
    requests = nullptr;
    client->disconnect();
    scheduleRetry();
  }
}
