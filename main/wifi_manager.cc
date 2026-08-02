#include <string.h>

#include "wifi_manager.h"
#include "log_util.h"

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/ip4_addr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "mdns.h"
#include "nvs_flash.h"

static const char * TAG = "WifiMgr";

#define CONNECTED_BIT BIT0
#define WIFI_BACKOFF_MAX_SEC 30
#define WIFI_WATCHDOG_PERIOD_SEC 60

static EventGroupHandle_t s_wifi_events;
static WifiStatusCb s_status_cb;
static volatile bool s_connected;
static int s_backoff_sec = 1;
static esp_timer_handle_t s_reconnect_timer;
static esp_timer_handle_t s_watchdog_timer;
static bool s_mdns_started;

// Restart mdns so multicast group membership is re-established — after a WiFi
// reconnect the radio's multicast filter state can be lost, leaving the device
// deaf to mDNS responses.
static void restart_mdns() {
    mdns_free();
    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("weatherstation"));
    lprintf(TAG, "mdns restarted");
}

// Overlapping arm attempts are normal (e.g. a failed connect attempt fires
// another disconnect event); the timer may already be running.
static void arm_reconnect_timer() {
    esp_err_t err = esp_timer_start_once(
        s_reconnect_timer, (uint64_t)s_backoff_sec * 1'000'000);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
    s_backoff_sec *= 2;
    if (s_backoff_sec > WIFI_BACKOFF_MAX_SEC) {
        s_backoff_sec = WIFI_BACKOFF_MAX_SEC;
    }
}

static void reconnect_timer_cb(void *) {
    lprintf(TAG, "Reconnecting...");
    // esp_wifi_connect() is an RPC to the C6 companion; if it fails outright
    // no DISCONNECTED event will ever fire, so rearm the timer ourselves or
    // the reconnect chain dies permanently.
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        eprintf(TAG, "esp_wifi_connect failed (%s), retrying in %d s",
            esp_err_to_name(err), s_backoff_sec);
        arm_reconnect_timer();
    }
}

// Safety net for any reconnect dead-end the event chain doesn't cover: if we
// are disconnected and no retry is pending, force a fresh connect cycle.
static void watchdog_timer_cb(void *) {
    if (s_connected || esp_timer_is_active(s_reconnect_timer)) {
        return;
    }
    eprintf(TAG, "Watchdog: reconnect chain dead, kicking");
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        eprintf(TAG, "Watchdog: esp_wifi_disconnect failed (%s)", esp_err_to_name(err));
    }
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        eprintf(TAG, "Watchdog: esp_wifi_connect failed (%s)", esp_err_to_name(err));
    }
}

static void on_event(void * arg, esp_event_base_t base, int32_t id, void * data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        lprintf(TAG, "WiFi STA started, connecting...");
        if (s_status_cb) {
            s_status_cb("Connecting to WiFi...");
        }
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            eprintf(TAG, "esp_wifi_connect failed (%s), retrying in %d s",
                esp_err_to_name(err), s_backoff_sec);
            arm_reconnect_timer();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t * e = (wifi_event_sta_disconnected_t *)data;
        s_connected = false;
        xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
        lprintf(TAG, "Disconnected (reason %d), retrying in %d s", e->reason, s_backoff_sec);
        if (s_status_cb) {
            s_status_cb("WiFi disconnected, retrying...");
        }
        arm_reconnect_timer();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t * e = (ip_event_got_ip_t *)data;
        lprintf(TAG, "Got IP: " IPSTR, IP2STR(&e->ip_info.ip));
        if (s_status_cb) {
            char buf[48];
            snprintf(buf, sizeof(buf), "IP address: " IPSTR, IP2STR(&e->ip_info.ip));
            s_status_cb(buf);
        }
        s_backoff_sec = 1;
        s_connected = true;
        xEventGroupSetBits(s_wifi_events, CONNECTED_BIT);
        if (s_mdns_started) {
            restart_mdns();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        lprintf(TAG, "Lost IP");
        s_connected = false;
        xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
        // Still associated but no IP: no DISCONNECTED event will follow, so
        // force one to drive the normal reconnect path. If this fails the
        // watchdog will pick it up.
        esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK) {
            eprintf(TAG, "esp_wifi_disconnect failed (%s)", esp_err_to_name(err));
        }
    }
}

void wifiManagerInit(WifiStatusCb cb) {
    s_status_cb = cb;

    if (strlen(CONFIG_WIFI_SSID) == 0) {
        lprintf(TAG, "No SSID configured — WiFi disabled");
        if (s_status_cb) {
            s_status_cb("No WiFi configured");
        }
        return;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    s_wifi_events = xEventGroupCreate();

    esp_timer_create_args_t timer_args = {};
    timer_args.callback = reconnect_timer_cb;
    timer_args.name = "wifi_reconnect";
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    esp_timer_create_args_t watchdog_args = {};
    watchdog_args.callback = watchdog_timer_cb;
    watchdog_args.name = "wifi_watchdog";
    ESP_ERROR_CHECK(esp_timer_create(&watchdog_args, &s_watchdog_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(
        s_watchdog_timer, (uint64_t)WIFI_WATCHDOG_PERIOD_SEC * 1'000'000));

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL));

    wifi_config_t wcfg = {};
    snprintf((char *)wcfg.sta.ssid, sizeof(wcfg.sta.ssid), "%s", CONFIG_WIFI_SSID);
    snprintf((char *)wcfg.sta.password, sizeof(wcfg.sta.password), "%s", CONFIG_WIFI_PASSWORD);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Minimum modem power save: wake every DTIM beacon, which is when the AP
    // sends buffered multicast — MAX_MODEM sleeps through those and drops the
    // mDNS responses .local resolution depends on.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));

    lprintf(TAG, "Connecting to \"%s\"...", CONFIG_WIFI_SSID);

    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("weatherstation"));
    s_mdns_started = true;
}

bool wifiManagerIsConnected() {
    return s_connected;
}

bool wifiManagerWaitConnected(uint32_t timeout_ms) {
    if (s_wifi_events == nullptr) {
        return false;
    }
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, CONNECTED_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (bits & CONNECTED_BIT) != 0;
}
