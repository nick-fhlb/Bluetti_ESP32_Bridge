#pragma once

#include <Arduino.h>

struct Telemetry {
  unsigned long uptimeMs;
  uint16_t soc;
  uint16_t acInputWatts;
  uint16_t dcInputWatts;
  uint16_t acOutputWatts;
  uint16_t dcOutputWatts;
  bool acOn;
  bool dcOn;
  uint16_t packCentivolts;
};

void startTelemetryUpload();
void queueTelemetry(const Telemetry& sample);
