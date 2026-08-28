#include <string.h>

#include "net_health.h"
#include "log_util.h"
#include "weather_report.h"
#include "wifi_manager.h"

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "lwip/netdb.h"
#include "mdns.h"
#include "ping/ping_sock.h"

static const char * TAG = "NetHealth";

#define NET_HEALTH_PERIOD_SEC 60
#define NET_HEALTH_DEGRADED_LOG_SEC 600
#define NET_HEALTH_HEALTHY_LOG_SEC 3600
#define PING_COUNT 3
#define PING_INTERVAL_MS 500
#define PING_TIMEOUT_MS 1000
#define MDNS_PROBE_TIMEOUT_MS 2000
#define DNS_PROBE_HOST "pool.ntp.org"

static TaskHandle_t s_task;
// Latest application result: -1 = none yet, 0 = failed, 1 = ok.
static volatile int s_app_result = -1;
static bool s_degraded;
static int64_t s_last_log_us;
static int64_t s_degraded_since_us;

static void on_ping_end(esp_ping_handle_t, void * args) {
    xSemaphoreGive((SemaphoreHandle_t)args);
}

// Returns replies received, or -1 if the ping session could not be created.
static int ping_gateway(esp_ip4_addr_t gw) {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done == nullptr) {
        return -1;
    }
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = PING_COUNT;
    cfg.interval_ms = PING_INTERVAL_MS;
    cfg.timeout_ms = PING_TIMEOUT_MS;
    ip_addr_set_ip4_u32(&cfg.target_addr, gw.addr);

    esp_ping_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_ping_end = on_ping_end;
    cbs.cb_args = done;

    esp_ping_handle_t hdl;
    esp_err_t err = esp_ping_new_session(&cfg, &cbs, &hdl);
    if (err != ESP_OK) {
        eprintf(TAG, "esp_ping_new_session failed (%s)", esp_err_to_name(err));
        vSemaphoreDelete(done);
        return -1;
    }
    esp_ping_start(hdl);
    uint32_t wait_ms = PING_COUNT * (PING_INTERVAL_MS + PING_TIMEOUT_MS) + 2000;
    if (xSemaphoreTake(done, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
        esp_ping_stop(hdl);
        vTaskDelay(pdMS_TO_TICKS(PING_TIMEOUT_MS + 100));
    }
    uint32_t replies = 0;
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &replies, sizeof(replies));
    esp_ping_delete_session(hdl);
    vSemaphoreDelete(done);
    return (int)replies;
}

static bool probe_dns(int * elapsed_ms) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo * res = nullptr;
    int64_t t0 = esp_timer_get_time();
    int rc = getaddrinfo(DNS_PROBE_HOST, nullptr, &hints, &res);
    *elapsed_ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (res != nullptr) {
        freeaddrinfo(res);
    }
    return rc == 0;
}

// Resolves the report host via mdns if it is a .local name. Returns false on
// failure; sets *skipped if the host isn't a .local name.
static bool probe_mdns(char * name, size_t name_len, int * elapsed_ms, bool * skipped) {
    const char * host = weatherReportHost();
    size_t len = strlen(host);
    size_t suffix_len = strlen(".local");
    *skipped = len <= suffix_len || strcmp(host + len - suffix_len, ".local") != 0;
    if (*skipped) {
        return false;
    }
    snprintf(name, name_len, "%.*s", (int)(len - suffix_len), host);
    esp_ip4_addr_t addr;
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = mdns_query_a(name, MDNS_PROBE_TIMEOUT_MS, &addr);
    *elapsed_ms = (int)((esp_timer_get_time() - t0) / 1000);
    return err == ESP_OK;
}

static void log_probe(bool degraded, int ping_replies, int app_result) {
    // WiFi association
    char wifi[40];
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(wifi, sizeof(wifi), "rssi=%d ch=%d", ap.rssi, ap.primary);
    } else {
        snprintf(wifi, sizeof(wifi), "no-ap-info");
    }

    // IP layer
    char ip[96];
    esp_netif_t * netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    esp_netif_dns_info_t dns;
    esp_netif_dhcp_status_t dhcp = ESP_NETIF_DHCP_INIT;
    memset(&info, 0, sizeof(info));
    memset(&dns, 0, sizeof(dns));
    if (netif != nullptr) {
        esp_netif_get_ip_info(netif, &info);
        esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
        esp_netif_dhcpc_get_status(netif, &dhcp);
    }
    static const char * dhcp_names[] = {"init", "started", "stopped"};
    snprintf(ip, sizeof(ip), "ip=" IPSTR " gw=" IPSTR " dns=" IPSTR " dhcp=%s",
        IP2STR(&info.ip), IP2STR(&info.gw), IP2STR(&dns.ip.u_addr.ip4),
        dhcp < 3 ? dhcp_names[dhcp] : "?");

    // Name resolution
    int dns_ms = 0;
    bool dns_ok = probe_dns(&dns_ms);
    char mdns_name[64] = "";
    int mdns_ms = 0;
    bool mdns_skipped = false;
    bool mdns_ok = probe_mdns(mdns_name, sizeof(mdns_name), &mdns_ms, &mdns_skipped);
    char mdns[96];
    if (mdns_skipped) {
        snprintf(mdns, sizeof(mdns), "mdns n/a");
    } else {
        snprintf(mdns, sizeof(mdns), "mdns %s %s %dms", mdns_name, mdns_ok ? "ok" : "FAIL", mdns_ms);
    }

    // C6 co-processor heartbeat
    uint32_t hb_count = 0;
    int64_t hb_last_us = 0;
    wifiManagerHeartbeat(&hb_count, &hb_last_us);
    char hb[40];
    if (hb_last_us == 0) {
        snprintf(hb, sizeof(hb), "hb none");
    } else {
        snprintf(hb, sizeof(hb), "hb %lu age %llds", (unsigned long)hb_count,
            (long long)((esp_timer_get_time() - hb_last_us) / 1'000'000));
    }

    const char * app = app_result < 0 ? "none" : (app_result ? "ok" : "FAIL");
    char line[400];
    snprintf(line, sizeof(line),
        "NET %s: app %s | wifi %s | %s | ping gw %d/%d | dns %s %dms | %s | %s | heap %u/%u/%u",
        degraded ? "DEGRADED" : "healthy", app, wifi, ip,
        ping_replies, PING_COUNT, dns_ok ? "ok" : "FAIL", dns_ms, mdns, hb,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (degraded) {
        eprintf(TAG, "%s", line);
    } else {
        lprintf(TAG, "%s", line);
    }
}

static void net_health_task(void *) {
    while (true) {
        xTaskNotifyWait(0, 0xFFFFFFFF, nullptr, pdMS_TO_TICKS(NET_HEALTH_PERIOD_SEC * 1000));

        if (!wifiManagerIsConnected()) {
            // Disconnected state is fully logged by WifiMgr; nothing to probe.
            continue;
        }

        esp_netif_t * netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info;
        memset(&info, 0, sizeof(info));
        int ping_replies = -1;
        if (netif != nullptr && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.gw.addr != 0) {
            ping_replies = ping_gateway(info.gw);
        }

        int app_result = s_app_result;
        bool degraded = (ping_replies <= 0) || (app_result == 0);
        int64_t now = esp_timer_get_time();

        bool transition = degraded != s_degraded;
        int64_t log_period_us = (degraded ? NET_HEALTH_DEGRADED_LOG_SEC : NET_HEALTH_HEALTHY_LOG_SEC) * 1'000'000LL;
        bool periodic = s_last_log_us == 0 || now - s_last_log_us >= log_period_us;
        if (!transition && !periodic) {
            continue;
        }

        if (transition) {
            if (degraded) {
                s_degraded_since_us = now;
                eprintf(TAG, "NET: healthy -> DEGRADED (ping %d/%d, app %s)",
                    ping_replies, PING_COUNT,
                    app_result < 0 ? "none" : (app_result ? "ok" : "FAIL"));
            } else {
                lprintf(TAG, "NET: DEGRADED -> healthy after %lld s",
                    (long long)((now - s_degraded_since_us) / 1'000'000));
            }
            s_degraded = degraded;
        }
        log_probe(degraded, ping_replies, app_result);
        s_last_log_us = now;
    }
}

void netHealthInit() {
    xTaskCreate(net_health_task, "NetHealth", 6 * 1024, nullptr, 1, &s_task);
}

void netHealthReportResult(bool ok) {
    int prev = s_app_result;
    s_app_result = ok ? 1 : 0;
    // Wake the monitor immediately on a change so the probe is captured at the
    // moment of failure/recovery, not up to a minute later.
    if (s_task != nullptr && prev != s_app_result) {
        xTaskNotify(s_task, 0, eNoAction);
    }
}
