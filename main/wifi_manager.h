#pragma once

#include <stdint.h>

// Status callback invoked at each WiFi lifecycle stage.
// Called from the ESP-IDF event-loop task — do not call LVGL directly.
using WifiStatusCb = void (*)(const char * msg);

// Starts the WiFi station (persistent: auto-reconnects with backoff on
// disconnect) and mDNS. No-op if no SSID is configured. Returns immediately;
// connection completes asynchronously.
void wifiManagerInit(WifiStatusCb cb = nullptr);

bool wifiManagerIsConnected();

// Blocks until connected or timeout. Returns true if connected.
bool wifiManagerWaitConnected(uint32_t timeout_ms);
