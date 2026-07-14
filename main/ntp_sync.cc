#include <time.h>

#include "ntp_sync.h"
#include "log_util.h"
#include "wifi_manager.h"

#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"

static const char * TAG = "NtpSync";

#define WIFI_WAIT_TIMEOUT_MS 15000
#define SNTP_TIMEOUT_MS 10000

bool ntpSyncTime(NtpStatusCb cb) {
    if (!wifiManagerWaitConnected(WIFI_WAIT_TIMEOUT_MS)) {
        eprintf(TAG, "WiFi not connected — time will not be set");
        if (cb) {
            cb("WiFi not connected");
        }
        return false;
    }

    lprintf(TAG, "Connected; starting SNTP sync...");
    if (cb) {
        cb("Getting time...");
    }
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp_cfg));

    bool synced = false;
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(SNTP_TIMEOUT_MS)) == ESP_OK) {
        time_t now;
        struct tm t;
        time(&now);
        gmtime_r(&now, &t);
        lprintf(TAG, "Synced: %04d-%02d-%02d %02d:%02d:%02d UTC",
            t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
            t.tm_hour, t.tm_min, t.tm_sec);
        if (cb) {
            cb("Time synced");
        }
        synced = true;
    } else {
        eprintf(TAG, "SNTP sync timed out");
        if (cb) {
            cb("Time sync failed");
        }
    }

    esp_netif_sntp_deinit();
    return synced;
}
