#include <math.h>
#include <stdio.h>
#include <string.h>

#include "weather_report.h"
#include "log_util.h"

#include "esp_http_client.h"

static const char * TAG = "Report";

#define HTTP_TIMEOUT_MS 5000

static const char * REPORT_URL_FMT =
    "http://mario.local/weather/report.php?temperature=%.1f&humidity=%d&pressure=%d";

bool weatherReportSend(const ReportData & data, char * err_buf, size_t err_len) {
    char url[160];
    snprintf(url, sizeof(url), REPORT_URL_FMT,
        data.outdoor_temp_f, data.outdoor_humidity,
        (int)roundf(data.indoor_pressure_hpa));

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = HTTP_TIMEOUT_MS;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        eprintf(TAG, "esp_http_client_init failed");
        snprintf(err_buf, err_len, "report: init failed");
        return false;
    }

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        eprintf(TAG, "Report failed: %s (%s)", esp_err_to_name(err), url);
        snprintf(err_buf, err_len, "report: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (status < 200 || status > 299) {
        eprintf(TAG, "Report rejected: HTTP %d (%s)", status, url);
        snprintf(err_buf, err_len, "report: HTTP %d", status);
        return false;
    }

    lprintf(TAG, "Reported: %s -> HTTP %d", url, status);
    return true;
}
