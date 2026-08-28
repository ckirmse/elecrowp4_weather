#include <math.h>
#include <stdio.h>
#include <string.h>

#include "weather_report.h"
#include "log_util.h"

#include "esp_http_client.h"
#include "lwip/ip4_addr.h"
#include "mdns.h"

static const char * TAG = "Report";

#define HTTP_TIMEOUT_MS 5000
#define MDNS_QUERY_TIMEOUT_MS 3000

static const char * REPORT_URL_FMT =
    "http://mario.local/weather/report.php?temperature=%.1f&humidity=%d&pressure=%d";

// Last IP the report host resolved to. If an mdns query fails (e.g. multicast
// gets wedged after a WiFi reconnect), we keep reporting to this address.
static esp_ip4_addr_t s_cached_ip;
static bool s_cached_ip_valid;

// Extract the host between "://" and the next '/', ':', or end of string.
static bool parse_url_host(const char * url, char * host, size_t host_len) {
    const char * start = strstr(url, "://");
    if (start == nullptr) {
        return false;
    }
    start += 3;
    size_t n = strcspn(start, "/:");
    if (n == 0 || n >= host_len) {
        return false;
    }
    memcpy(host, start, n);
    host[n] = '\0';
    return true;
}

// Resolve a ".local" host via the mdns component's active querier — lwIP's
// built-in one-shot mDNS path inside getaddrinfo() is unreliable (it can go
// permanently deaf to multicast after a WiFi reconnect). Falls back to the
// last known IP if the query fails.
static bool resolve_local_host(const char * host, esp_ip4_addr_t * addr) {
    char name[64];
    snprintf(name, sizeof(name), "%s", host);
    size_t len = strlen(name);
    name[len - strlen(".local")] = '\0';

    esp_err_t err = mdns_query_a(name, MDNS_QUERY_TIMEOUT_MS, addr);
    if (err == ESP_OK) {
        if (!s_cached_ip_valid || s_cached_ip.addr != addr->addr) {
            lprintf(TAG, "%s resolved to " IPSTR, host, IP2STR(addr));
        }
        s_cached_ip = *addr;
        s_cached_ip_valid = true;
        return true;
    }
    if (s_cached_ip_valid) {
        eprintf(TAG, "mdns query for %s failed (%s), using cached " IPSTR,
            host, esp_err_to_name(err), IP2STR(&s_cached_ip));
        *addr = s_cached_ip;
        return true;
    }
    eprintf(TAG, "mdns query for %s failed (%s), no cached IP", host, esp_err_to_name(err));
    return false;
}

const char * weatherReportHost() {
    static char host[64];
    if (host[0] == '\0' && !parse_url_host(REPORT_URL_FMT, host, sizeof(host))) {
        host[0] = '\0';
    }
    return host;
}

bool weatherReportSend(const ReportData & data, char * err_buf, size_t err_len) {
    char url[160];
    snprintf(url, sizeof(url), REPORT_URL_FMT,
        data.outdoor_temp_f, data.outdoor_humidity,
        (int)roundf(data.indoor_pressure_hpa));

    char host[64];
    if (!parse_url_host(url, host, sizeof(host))) {
        eprintf(TAG, "Bad report URL: %s", url);
        snprintf(err_buf, err_len, "report: bad URL");
        return false;
    }

    // For ".local" hosts, resolve ourselves and substitute the numeric IP so
    // esp-tls never depends on getaddrinfo()'s mDNS path; keep the original
    // host in a Host: header so server vhosts still match.
    char final_url[192];
    bool is_local = strlen(host) > strlen(".local") &&
        strcmp(host + strlen(host) - strlen(".local"), ".local") == 0;
    if (is_local) {
        esp_ip4_addr_t addr;
        if (!resolve_local_host(host, &addr)) {
            snprintf(err_buf, err_len, "report: mdns fail");
            return false;
        }
        const char * rest = strstr(url, host) + strlen(host);
        char ip_str[16];
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&addr));
        snprintf(final_url, sizeof(final_url), "http://%s%s", ip_str, rest);
    } else {
        snprintf(final_url, sizeof(final_url), "%s", url);
    }

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = final_url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = HTTP_TIMEOUT_MS;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        eprintf(TAG, "esp_http_client_init failed");
        snprintf(err_buf, err_len, "report: init failed");
        return false;
    }
    if (is_local) {
        esp_http_client_set_header(client, "Host", host);
    }

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        eprintf(TAG, "Report failed: %s (%s)", esp_err_to_name(err), final_url);
        snprintf(err_buf, err_len, "report: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        // Deliberately keep the cached IP: every attempt re-queries mdns first
        // and overwrites the cache on success, so a changed server address is
        // still picked up — but clearing it here made "no cached IP" permanent
        // whenever mdns was the thing that had broken.
        return false;
    }

    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (status < 200 || status > 299) {
        eprintf(TAG, "Report rejected: HTTP %d (%s)", status, final_url);
        snprintf(err_buf, err_len, "report: HTTP %d", status);
        return false;
    }

    lprintf(TAG, "Reported: %s -> HTTP %d", final_url, status);
    return true;
}
