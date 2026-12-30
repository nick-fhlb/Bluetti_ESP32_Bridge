#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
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

const NimBLEUUID bluettiService("0000ff00-0000-1000-8000-00805f9b34fb");
const NimBLEUUID requestUuid("0000ff02-0000-1000-8000-00805f9b34fb");
const NimBLEUUID responseUuid("0000ff01-0000-1000-8000-00805f9b34fb");

struct Notification {
  size_t length;
  uint8_t data[responseSize];
};

QueueHandle_t notifications;
NimBLEClient* client;
NimBLERemoteCharacteristic* requests;
unsigned long nextPoll;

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

bool findStation(NimBLEAddress& address) {
  #ifdef AC200M_BLE_ADDRESS
  address = NimBLEAddress(AC200M_BLE_ADDRESS, AC200M_BLE_ADDRESS_TYPE);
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
    address = device.getAddress();
    ++matches;
    Serial.printf("[BLE] Found %s at %s (address type %u, advertisement type %u, RSSI %d dBm)\n",
                  name.c_str(), address.toString().c_str(), address.getType(),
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
  NimBLEAddress address;
  if (!findStation(address)) {
    return false;
  }
  Serial.printf("[BLE] Connecting to %s\n", address.toString().c_str());
  if (!client->connect(address)) {
    Serial.printf("[BLE] Connection failed (NimBLE status %d)\n", client->getLastError());
    return false;
  }

  auto* service = client->getService(bluettiService);
  if (service == nullptr) {
    Serial.println("[BLE] BLUETTI service FF00 missing");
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
  Serial.printf("[BLE] Connected to %s, MTU %u\n", address.toString().c_str(), client->getMTU());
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
      return modbus_crc(response, used - 2) == receivedCrc;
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

void printTelemetry(const uint8_t* response) {
  const uint16_t soc = fieldValue(response, TOTAL_BATTERY_PERCENT);
  const uint16_t acOn = fieldValue(response, AC_OUTPUT_ON);
  const uint16_t dcOn = fieldValue(response, DC_OUTPUT_ON);
  if (soc > 100 || acOn > 1 || dcOn > 1) {
    Serial.printf("[BLE] Out-of-range status values (SOC=%u AC=%u DC=%u)\n", soc, acOn, dcOn);
    return;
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
  queueTelemetry(sample);
}
}  // namespace

void setup() {
  Serial.begin(115200);
  Serial.println("[AC200M] Read-only BLE monitor");
  uint8_t address[6]{};
  if (!configureLocalAddress(address)) {
    Serial.println("[BLE] Could not initialize a valid local address");
    return;
  }
  startTelemetryUpload(address);
#ifdef AC200M_HTTPS_ENABLED
  // Initialize Wi-Fi first, then restore the base MAC before starting BLE.
  delay(10000);
  esp_base_mac_addr_set(address);
#endif
  NimBLEDevice::init("");
  NimBLEDevice::setMTU(185);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
  auto* scanner = NimBLEDevice::getScan();
  scanner->setActiveScan(true);
  scanner->setInterval(100);
  scanner->setWindow(90);
  client = NimBLEDevice::createClient();
  notifications = xQueueCreate(8, sizeof(Notification));
  if (client == nullptr || notifications == nullptr) {
    Serial.println("[AC200M] Could not allocate BLE client or notification queue");
    return;
  }
  client->setConnectTimeout(15);
}

void loop() {
  if (client == nullptr || notifications == nullptr ||
      static_cast<int32_t>(millis() - nextPoll) < 0) {
    delay(100);
    return;
  }
  nextPoll = millis() + pollIntervalMs;
  if (!client->isConnected() && !connectStation()) {
    nextPoll = millis() + 3000;
    return;
  }

  uint8_t response[responseSize];
  if (readTelemetry(response)) {
    printTelemetry(response);
  } else {
    Serial.println("[BLE] No valid telemetry reply; reconnecting on the next poll");
    client->disconnect();
  }
}
