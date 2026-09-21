#include <string.h>

#include "wifi_manager.h"
#include "log_util.h"

#include "esp_event.h"
#include "esp_hosted.h"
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
// How long a fresh association may sit without an IP before it is torn down.
#define WIFI_DHCP_GRACE_SEC 45
#define HOSTED_HEARTBEAT_PERIOD_SEC 30
// 5 missed heartbeats = the C6 (or the SDIO link) is dead. Observed failure
// mode: an SDIO bus error ("PKT_LEN reg all-ones") after which esp_hosted
// drops every read forever without raising TRANSPORT_FAILURE — heartbeat
// starvation is the only host-visible symptom.
#define C6_HEARTBEAT_TIMEOUT_SEC (5 * HOSTED_HEARTBEAT_PERIOD_SEC)
#define C6_RECOVERY_CHECK_PERIOD_SEC 15

static EventGroupHandle_t s_wifi_events;
static WifiStatusCb s_status_cb;
static volatile bool s_connected;
// esp_timer_get_time() at WIFI_EVENT_STA_CONNECTED; 0 = not associated.
static volatile int64_t s_associated_us;
static int s_backoff_sec = 1;
static esp_timer_handle_t s_reconnect_timer;
static esp_timer_handle_t s_watchdog_timer;
static volatile uint32_t s_heartbeat_count;
static volatile int64_t s_heartbeat_last_us;
static volatile bool s_recovering;

// NOTE: mdns is initialised once and never freed. It re-enables its own
// multicast PCB on IP_EVENT_STA_GOT_IP from its own task; freeing/re-initing it
// from the event task raced report_task's blocking mdns_query_a() (deleted
// semaphore → hang) and could leave the PCB silently disabled forever.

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
    // A watchdog kick can associate while a backoff retry is still pending;
    // connecting again would disturb the DHCP exchange in progress.
    if (s_associated_us != 0) {
        return;
    }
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
    if (s_connected || s_recovering || esp_timer_is_active(s_reconnect_timer)) {
        return;
    }
    // Associated and waiting for DHCP is not a dead chain: disconnecting here
    // killed fresh associations mid-DHCP (seen as "Disconnected (reason 8)").
    int64_t associated_us = s_associated_us;
    if (associated_us != 0) {
        int64_t age_us = esp_timer_get_time() - associated_us;
        if (age_us < (int64_t)WIFI_DHCP_GRACE_SEC * 1'000'000) {
            return;
        }
        eprintf(TAG, "Watchdog: associated %lld s with no IP, disconnecting",
            (long long)(age_us / 1'000'000));
        // The resulting DISCONNECTED event drives the normal reconnect path.
        esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK) {
            eprintf(TAG, "Watchdog: esp_wifi_disconnect failed (%s)", esp_err_to_name(err));
        }
        return;
    }
    // esp_hosted forwards STA_CONNECTED only while its private netif_started /
    // netif_connected flags agree with reality; after a C6 reset they may not,
    // and then the C6 associates ("Station mode: Connected") but the event is
    // swallowed, the netif is never brought up and DHCP never runs. A stop/start
    // cycle makes the C6 emit STA_STOP + STA_START, which resyncs those flags.
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        eprintf(TAG, "Watchdog: C6 associated but STA_CONNECTED never delivered, restarting WiFi");
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK) {
            eprintf(TAG, "Watchdog: esp_wifi_stop failed (%s)", esp_err_to_name(err));
        }
        err = esp_wifi_start();
        if (err != ESP_OK) {
            eprintf(TAG, "Watchdog: esp_wifi_start failed (%s)", esp_err_to_name(err));
        }
        return;
    }
    eprintf(TAG, "Watchdog: reconnect chain dead, kicking");
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        eprintf(TAG, "Watchdog: esp_wifi_connect failed (%s)", esp_err_to_name(err));
    }
}

// esp_hosted posts these on the default loop. A hard SDIO transport failure is
// followed by esp_hosted itself rebooting the host
// (CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE), so these are log-only;
// silent failures (heartbeat starvation) are handled by c6_recovery_task.
static void on_hosted_event(int32_t id, void * data) {
    switch (id) {
        case ESP_HOSTED_EVENT_CP_HEARTBEAT:
            if (s_heartbeat_last_us == 0) {
                lprintf(TAG, "C6 heartbeat active");
            }
            s_heartbeat_count = ((esp_hosted_event_heartbeat_t *)data)->heartbeat;
            s_heartbeat_last_us = esp_timer_get_time();
            break;
        case ESP_HOSTED_EVENT_CP_INIT:
            lprintf(TAG, "C6 co-processor init (reason %d)",
                (int)((esp_hosted_event_init_t *)data)->reason);
            break;
        case ESP_HOSTED_EVENT_TRANSPORT_UP:
            lprintf(TAG, "C6 transport up");
            break;
        case ESP_HOSTED_EVENT_TRANSPORT_DOWN:
            eprintf(TAG, "C6 transport down");
            break;
        case ESP_HOSTED_EVENT_TRANSPORT_FAILURE:
            eprintf(TAG, "C6 transport FAILURE");
            break;
        default:
            lprintf(TAG, "hosted event %d", (int)id);
            break;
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
        s_associated_us = 0;
        xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
        lprintf(TAG, "Disconnected (reason %d), retrying in %d s", e->reason, s_backoff_sec);
        if (s_status_cb) {
            s_status_cb("WiFi disconnected, retrying...");
        }
        // During C6 recovery the bring-up reconnects by itself.
        if (!s_recovering) {
            arm_reconnect_timer();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        lprintf(TAG, "Associated, waiting for IP");
        s_associated_us = esp_timer_get_time();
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
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        lprintf(TAG, "Lost IP");
        s_connected = false;
        xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
        // esp_netif's IP-lost timer runs from the ORIGINAL link loss, so this
        // can land right after a fresh association whose DHCP is in progress.
        // Do not disconnect here; the watchdog tears down an association that
        // stays without an IP past WIFI_DHCP_GRACE_SEC.
    } else if (base == ESP_HOSTED_EVENT) {
        on_hosted_event(id, data);
    } else if (base == WIFI_EVENT || base == IP_EVENT) {
        // Rare events we don't act on (STA_CONNECTED, BEACON_TIMEOUT, channel
        // changes, ...) — logged because they are exactly the clues needed when
        // reconstructing a network failure from the on-screen log hours later.
        lprintf(TAG, "%s event %d", base == WIFI_EVENT ? "WiFi" : "IP", (int)id);
    }
}

// Full STA bring-up: everything that must be redone after the C6 is reset.
// Tolerates failure (logs and returns) so the recovery task can retry.
static esp_err_t wifi_start_sta() {
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        eprintf(TAG, "esp_wifi_init failed (%s)", esp_err_to_name(err));
        return err;
    }

    wifi_config_t wcfg = {};
    snprintf((char *)wcfg.sta.ssid, sizeof(wcfg.sta.ssid), "%s", CONFIG_WIFI_SSID);
    snprintf((char *)wcfg.sta.password, sizeof(wcfg.sta.password), "%s", CONFIG_WIFI_PASSWORD);

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        eprintf(TAG, "WiFi STA start failed (%s)", esp_err_to_name(err));
        return err;
    }

    // Minimum modem power save: wake every DTIM beacon, which is when the AP
    // sends buffered multicast — MAX_MODEM sleeps through those and drops the
    // mDNS responses .local resolution depends on.
    err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (err != ESP_OK) {
        eprintf(TAG, "esp_wifi_set_ps failed (%s)", esp_err_to_name(err));
    }

    // Periodic C6 heartbeat: proves the SDIO link and co-processor are alive
    // independently of WiFi traffic (reported by the net_health probe, and
    // watched by c6_recovery_task).
    err = esp_hosted_configure_heartbeat(true, HOSTED_HEARTBEAT_PERIOD_SEC);
    if (err != ESP_OK) {
        eprintf(TAG, "esp_hosted_configure_heartbeat failed (%s)", esp_err_to_name(err));
    }
    return ESP_OK;
}

// Watches the C6 heartbeat and, when it goes stale, hard-resets the C6 (via
// its reset GPIO, done inside esp_hosted_connect_to_slave because
// SLAVE_RESET_ON_EVERY_HOST_BOOTUP is set) and reinitializes the transport
// and WiFi from scratch. This covers the SDIO wedge where esp_hosted drops
// all RX forever without raising any TRANSPORT_ event, and also a C6 that
// silently rebooted on its own (its heartbeat config is lost on reboot).
static void c6_recovery_task(void *) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(C6_RECOVERY_CHECK_PERIOD_SEC * 1000));
        if (s_heartbeat_last_us == 0) {
            continue;
        }
        int64_t age_us = esp_timer_get_time() - s_heartbeat_last_us;
        if (age_us < (int64_t)C6_HEARTBEAT_TIMEOUT_SEC * 1'000'000) {
            continue;
        }

        eprintf(TAG, "C6 heartbeat stale (%lld s): resetting C6, reinitializing transport",
            (long long)(age_us / 1'000'000));
        s_recovering = true;
        s_connected = false;
        s_associated_us = 0;
        xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
        esp_timer_stop(s_reconnect_timer);

        // RPCs into a (likely dead) C6: expected to fail, attempted anyway so
        // host-side WiFi state is torn down cleanly if the link is half-alive.
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK) {
            lprintf(TAG, "recovery: esp_wifi_stop: %s", esp_err_to_name(err));
            // A dead C6 never sends STA_DISCONNECTED / STA_STOP, so the station
            // netif stays up — and esp_hosted swallows the post-reset STA_START
            // (and then every STA_CONNECTED) while it is. Deliver both ourselves;
            // the disconnect is what makes mdns drop and later rejoin its
            // multicast socket across the netif restart.
            wifi_event_sta_disconnected_t disc;
            memset(&disc, 0, sizeof(disc));
            disc.reason = WIFI_REASON_UNSPECIFIED;
            ESP_ERROR_CHECK(esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                &disc, sizeof(disc), portMAX_DELAY));
            ESP_ERROR_CHECK(esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL, 0, portMAX_DELAY));
        }
        err = esp_wifi_deinit();
        if (err != ESP_OK) {
            lprintf(TAG, "recovery: esp_wifi_deinit: %s", esp_err_to_name(err));
        }

        esp_hosted_deinit();
        esp_hosted_init();
        int rc = esp_hosted_connect_to_slave();
        if (rc != ESP_OK) {
            eprintf(TAG, "recovery: esp_hosted_connect_to_slave failed (%d)", rc);
        }

        err = wifi_start_sta();
        if (err != ESP_OK) {
            eprintf(TAG, "recovery: WiFi bring-up failed (%s), will retry", esp_err_to_name(err));
        }

        // Restart the staleness window: if the C6 is still dead, this fires
        // again in C6_HEARTBEAT_TIMEOUT_SEC.
        s_heartbeat_last_us = esp_timer_get_time();
        s_backoff_sec = 1;
        s_recovering = false;
        lprintf(TAG, "recovery: C6 reinit complete");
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

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        ESP_HOSTED_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL));

    ESP_ERROR_CHECK(wifi_start_sta());

    xTaskCreate(c6_recovery_task, "C6Recover", 6 * 1024, nullptr, 3, nullptr);

    lprintf(TAG, "Connecting to \"%s\"...", CONFIG_WIFI_SSID);

    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("weatherstation"));
}

bool wifiManagerIsConnected() {
    return s_connected;
}

void wifiManagerHeartbeat(uint32_t * count, int64_t * last_us) {
    *count = s_heartbeat_count;
    *last_us = s_heartbeat_last_us;
}

bool wifiManagerWaitConnected(uint32_t timeout_ms) {
    if (s_wifi_events == nullptr) {
        return false;
    }
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, CONNECTED_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (bits & CONNECTED_BIT) != 0;
}
