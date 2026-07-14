#pragma once

// Status callback invoked at each NTP sync stage.
// Called from the NTP task — do not call LVGL directly.
using NtpStatusCb = void (*)(const char * msg);

// Waits for the persistent WiFi connection (see wifi_manager.h), then syncs
// the system clock via SNTP (pool.ntp.org). Blocks until synced or timed out.
// Clock is set to UTC; timezone conversion is in weather_display.
// Returns true if the clock was successfully synced.
bool ntpSyncTime(NtpStatusCb cb = nullptr);
