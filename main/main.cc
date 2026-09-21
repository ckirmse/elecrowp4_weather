#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "lvgl.h"

#include "acurite.h"
#include "bme680.h"
#include "cc1101.h"
#include "display.h"
#include "log_ring.h"
#include "log_util.h"
#include "net_health.h"
#include "ntp_sync.h"
#include "signal_capture.h"
#include "touch_input.h"
#include "weather_display.h"
#include "weather_report.h"
#include "weather_state.h"
#include "wifi_manager.h"

static const char * TAG = "Main";

// ─── Logging helpers ─────────────────────────────────────────────────────────

// Wall-clock HH:MM:SS (local time) once NTP has set the clock, so a failure
// found in the on-screen log hours later can be placed in time. Uptime ms is
// kept alongside for correlating with the serial monitor.
static void log_prefix(char * buf, size_t len) {
    time_t now = time(nullptr);
    if (now > 1'600'000'000) {
        struct tm t;
        localtime_r(&now, &t);
        snprintf(buf, len, "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
    } else {
        snprintf(buf, len, "--:--:--");
    }
}

static void log_writev(esp_log_level_t level, const char * color, const char * letter,
        const char * tag, const char * fmt, va_list args) {
    char clock[16];
    log_prefix(clock, sizeof(clock));
    char full_fmt[256];
    snprintf(full_fmt, sizeof(full_fmt),
        "%s%s %s (%" PRIu32 ") %s: %s" LOG_RESET_COLOR "\n",
        color, letter, clock, esp_log_timestamp(), tag, fmt);
    esp_log_writev(level, tag, full_fmt, args);
}

void lprintf(const char * tag, const char * fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_writev(ESP_LOG_INFO, LOG_COLOR_I, "I", tag, fmt, args);
    va_end(args);
}

void eprintf(const char * tag, const char * fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_writev(ESP_LOG_ERROR, LOG_COLOR_E, "E", tag, fmt, args);
    va_end(args);
}

// ─── Shared state ────────────────────────────────────────────────────────────

static WeatherState s_state;
static SemaphoreHandle_t s_state_mutex;
static TaskHandle_t s_ui_task_handle;

// Sensor objects — initialized in run_task (radio/CC1101) or bme_task (BME680)
// before the respective task starts accessing them.
static Cc1101 s_radio;
static SignalCapture s_capture;
static AcuriteDecoder s_decoder;
static Bme680 s_bme;

// I2C bus shared by the BME680 and the GT911 touch controller.
static constexpr gpio_num_t I2C_SDA_PIN = GPIO_NUM_45;
static constexpr gpio_num_t I2C_SCL_PIN = GPIO_NUM_46;
static i2c_master_bus_handle_t s_i2c_bus;

// ─── NTP status callback: called from the ESP event-loop task ────────────────
// Writes into s_status_buf and sets s_status_dirty; the UI loop applies it.
// Both message buffers below are guarded by s_state_mutex.

static char s_status_buf[64];
static bool s_status_dirty;

static void on_ntp_status(const char * msg) {
    if (s_state_mutex == nullptr) {
        return;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    strncpy(s_status_buf, msg, sizeof(s_status_buf) - 1);
    s_status_buf[sizeof(s_status_buf) - 1] = '\0';
    s_status_dirty = true;
    xSemaphoreGive(s_state_mutex);
}

// ─── Report error plumbing: report_task writes, UI loop applies ──────────────

static char s_report_err_buf[64];
static bool s_report_err_dirty;
static bool s_report_err_active;

// ─── Clock timer: notifies UI task every second ───────────────────────────────

static void clock_timer_cb(void *) {
    xTaskNotify(s_ui_task_handle, 0, eNoAction);
}

// ─── Radio task: signal capture + AcuRite decode ─────────────────────────────

static void radio_task(void *) {
    // int64_t last_diag_us = 0;
    // int edge_count = 0;

    while (true) {
        // Temporary RF diagnostics: ambient RSSI, radio state, raw edge rate.
        // int64_t now_us = esp_timer_get_time();
        // if (now_us - last_diag_us > 10 * 1000000LL) {
        //     last_diag_us = now_us;
        //     int rssi = s_radio.readRssi();
        //     uint8_t marcstate = s_radio.readReg(CC1101_REG_MARCSTATE | 0xC0);
        //     lprintf(TAG, "RF diag | RSSI: %d dBm  MARCSTATE: 0x%02X  edges last 10s: %d",
        //         rssi, marcstate, edge_count);
        //     edge_count = 0;
        // }

        PulseEvent ev;
        if (s_capture.getEvent(&ev, 1000)) {
            // edge_count++;
            AcuriteReading reading;
            if (s_decoder.processEvent(ev, &reading)) {
                int rssi_dbm = s_radio.readRssi();
                lprintf(TAG,
                    "AcuRite | ID: %04X  Ch: %c  Bat: %s  "
                    "Temp: %.1f F / %.1f C  Humidity: %d%%  Signal: %d dBm",
                    reading.sensor_id, reading.channel,
                    reading.battery_ok ? "OK" : "LOW",
                    reading.temp_f, reading.temp_c,
                    reading.humidity, rssi_dbm);

                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_state.outdoor_valid = true;
                s_state.outdoor_temp_f = reading.temp_f;
                s_state.outdoor_temp_c = reading.temp_c;
                s_state.outdoor_humidity = reading.humidity;
                s_state.outdoor_sensor_id = reading.sensor_id;
                s_state.outdoor_channel = reading.channel;
                s_state.outdoor_battery_ok = reading.battery_ok;
                s_state.outdoor_rssi_dbm = rssi_dbm;
                s_state.outdoor_captured_us = esp_timer_get_time();
                xSemaphoreGive(s_state_mutex);

                xTaskNotify(s_ui_task_handle, 0, eNoAction);
            }
        }
    }
}

// ─── BME680 task: indoor sensor, reads every 10 s ─────────────────────────────

static void bme_task(void *) {
    s_bme.init(s_i2c_bus);

    while (true) {
        if (!s_bme.isInitialized()) {
            lprintf(TAG, "BME680 not initialized, retrying...");
            s_bme.init(s_i2c_bus);
        }
        if (s_bme.isInitialized()) {
            Bme680Reading r;
            if (s_bme.read(&r)) {
                float temp_f = r.temp_c * 9.0f / 5.0f + 32.0f;
                lprintf(TAG, "BME680 | Temp: %.1f F / %.1f C  Humidity: %.1f%%  Pressure: %.1f hPa  Gas: %.0f ohm",
                    temp_f, r.temp_c, r.humidity_pct, r.pressure_hpa, r.gas_resistance_ohm);

                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_state.indoor_valid = true;
                s_state.indoor_temp_c = r.temp_c;
                s_state.indoor_temp_f = temp_f;
                s_state.indoor_humidity_pct = r.humidity_pct;
                s_state.indoor_pressure_hpa = r.pressure_hpa;
                s_state.indoor_gas_resistance_ohm = r.gas_resistance_ohm;
                xSemaphoreGive(s_state_mutex);

                xTaskNotify(s_ui_task_handle, 0, eNoAction);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

// ─── Report task: HTTP GET to mario.local, self-paced ────────────────────────
// Runs on its own timer so a failure retries (with backoff) even if the RF
// sensor goes quiet — the error badge always self-clears once the server is
// reachable again.

static constexpr int REPORT_PERIOD_SEC = 60;
static constexpr int REPORT_RETRY_MIN_SEC = 15;
static constexpr int REPORT_MAX_AGE_SEC = 30 * 60;

static void publish_report_status(bool ok, const char * err_buf) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!ok) {
        strncpy(s_report_err_buf, err_buf, sizeof(s_report_err_buf) - 1);
        s_report_err_buf[sizeof(s_report_err_buf) - 1] = '\0';
    }
    s_report_err_active = !ok;
    s_report_err_dirty = true;
    xSemaphoreGive(s_state_mutex);
    xTaskNotify(s_ui_task_handle, 0, eNoAction);
}

static void report_task(void *) {
    int64_t last_success_min = -1;
    int delay_sec = REPORT_PERIOD_SEC;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(delay_sec * 1000));

        WeatherState snapshot;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        snapshot = s_state;
        xSemaphoreGive(s_state_mutex);

        // Nothing to report yet (or the clock is untrustworthy): stay quiet.
        if (!snapshot.ntp_synced || !snapshot.indoor_valid || !snapshot.outdoor_valid) {
            delay_sec = REPORT_PERIOD_SEC;
            continue;
        }

        // Don't report outdoor data that's been stale for a long time; the
        // staleness badge tells that story.
        int64_t age_sec = (esp_timer_get_time() - snapshot.outdoor_captured_us) / 1'000'000LL;
        if (age_sec > REPORT_MAX_AGE_SEC) {
            delay_sec = REPORT_PERIOD_SEC;
            continue;
        }

        // At most one successful report per wall-clock minute.
        int64_t min_now = (int64_t)time(nullptr) / 60;
        if (min_now == last_success_min) {
            delay_sec = REPORT_PERIOD_SEC;
            continue;
        }

        bool ok = false;
        char err_buf[sizeof(s_report_err_buf)];
        if (!wifiManagerIsConnected()) {
            eprintf(TAG, "Report skipped: WiFi not connected");
            snprintf(err_buf, sizeof(err_buf), "report: no WiFi");
        } else {
            ReportData data;
            memset(&data, 0, sizeof(data));
            data.outdoor_temp_f = snapshot.outdoor_temp_f;
            data.outdoor_humidity = snapshot.outdoor_humidity;
            data.indoor_pressure_hpa = snapshot.indoor_pressure_hpa;
            ok = weatherReportSend(data, err_buf, sizeof(err_buf));
            netHealthReportResult(ok);
        }

        if (ok) {
            last_success_min = min_now;
            delay_sec = REPORT_PERIOD_SEC;
        } else {
            // Retry failures faster, backing off up to the normal period.
            delay_sec = (delay_sec == REPORT_PERIOD_SEC)
                ? REPORT_RETRY_MIN_SEC
                : (delay_sec * 2 < REPORT_PERIOD_SEC ? delay_sec * 2 : REPORT_PERIOD_SEC);
        }
        publish_report_status(ok, err_buf);
    }
}

// ─── NTP retry task: retries once per minute until the clock is synced ───────

static void ntp_sync_task(void * /* arg */) {
    bool synced = false;
    while (true) {
        lprintf(TAG, "%s NTP sync", synced ? "Daily" : "Initial/retry");
        synced = ntpSyncTime(on_ntp_status);
        if (synced) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_state.ntp_synced = true;
            xSemaphoreGive(s_state_mutex);
            xTaskNotify(s_ui_task_handle, 0, eNoAction);
        }
        uint32_t delay_ms = synced ? 24u * 60u * 60u * 1000u : 60u * 1000u;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

// ─── UI task (run_task) ───────────────────────────────────────────────────────

static void run_task(void * arg) {
    s_ui_task_handle = xTaskGetCurrentTaskHandle();
    s_state_mutex = xSemaphoreCreateMutex();

    // Capture all log output into PSRAM for the on-screen log view.
    logRingInit();
    lprintf(TAG, "Boot: reset reason %d, built " __DATE__ " " __TIME__, (int)esp_reset_reason());

    // DFS only; light sleep would stop MIPI-DSI scan-out on this always-on display.
    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = 360;
    pm_config.min_freq_mhz = 40;
    pm_config.light_sleep_enable = false;
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
    lprintf(TAG, "Power management enabled: DFS 40-360 MHz");

    Display display;
    display.init();

    WeatherDisplay weather_display;
    weather_display.init(display);

    // Shared I2C bus for BME680 + GT911 touch.
    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port = I2C_NUM_0;
    bus_cfg.sda_io_num = I2C_SDA_PIN;
    bus_cfg.scl_io_num = I2C_SCL_PIN;
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&bus_cfg, &s_i2c_bus) != ESP_OK) {
        eprintf(TAG, "i2c_new_master_bus failed");
        s_i2c_bus = nullptr;
    }

    if (s_i2c_bus != nullptr) {
        touchInputInit(s_i2c_bus);
    }

    // Initial render with all "--" values before tasks start.
    s_status_dirty = false;
    lv_tick_inc(50);
    lv_timer_handler();
    display.setBacklight(true);

    // Init CC1101 radio before starting radio_task.
    s_radio.init();
    s_capture.init(CC1101_PIN_GDO0);
    lprintf(TAG, "GDO0 (GPIO %d) level at startup: %d  (0=idle/no signal, 1=signal or floating)",
        (int)CC1101_PIN_GDO0, gpio_get_level(CC1101_PIN_GDO0));
    s_radio.startRx();

    if (!s_radio.isDetected()) {
        weather_display.showRadioError("CC1101 SPI error - check wiring");
    }

    // Start sensor tasks.
    xTaskCreate(radio_task, "Radio", 2 * 8192, nullptr, 5, nullptr);
    xTaskCreate(bme_task, "BME", 2 * 8192, nullptr, 2, nullptr);
    if (strlen(CONFIG_WIFI_SSID) > 0) {
        wifiManagerInit(on_ntp_status);
        xTaskCreate(ntp_sync_task, "NtpSync", 4 * 8192, nullptr, 1, nullptr);
        xTaskCreate(report_task, "Report", 4 * 8192, nullptr, 1, nullptr);
        netHealthInit();
    }

    // 1-second clock timer.
    esp_timer_handle_t clock_timer;
    esp_timer_create_args_t clock_args = {};
    clock_args.callback = clock_timer_cb;
    clock_args.name = "clock";
    ESP_ERROR_CHECK(esp_timer_create(&clock_args, &clock_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(clock_timer, 1'000'000));

    lprintf(TAG, "Entering UI loop");

    // Text buffer handed to the log view label (lv_label_set_text_static).
    constexpr size_t LOG_TEXT_CAP = 32 * 1024 + 1;
    char * log_text = (char *)heap_caps_malloc(LOG_TEXT_CAP, MALLOC_CAP_SPIRAM);

    int64_t last_tick_us = esp_timer_get_time();
    int64_t last_log_refresh_us = 0;
    size_t last_log_offset = 0;
    bool last_log_filtered = false;

    while (true) {
        uint32_t notif_val = 0;
        BaseType_t was_notified = xTaskNotifyWait(0, 0xFFFFFFFF, &notif_val, pdMS_TO_TICKS(50));

        int64_t now = esp_timer_get_time();
        uint32_t elapsed_ms = (uint32_t)((now - last_tick_us) / 1000);
        if (elapsed_ms > 0) {
            lv_tick_inc(elapsed_ms);
            last_tick_us = now;
        }

        char status_copy[sizeof(s_status_buf)];
        bool status_dirty = false;
        char report_err_copy[sizeof(s_report_err_buf)];
        bool report_err_dirty = false;
        bool report_err_active = false;
        WeatherState snapshot;

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (s_status_dirty) {
            s_status_dirty = false;
            status_dirty = true;
            memcpy(status_copy, s_status_buf, sizeof(status_copy));
        }
        if (s_report_err_dirty) {
            s_report_err_dirty = false;
            report_err_dirty = true;
            report_err_active = s_report_err_active;
            memcpy(report_err_copy, s_report_err_buf, sizeof(report_err_copy));
        }
        if (was_notified) {
            snapshot = s_state;
        }
        xSemaphoreGive(s_state_mutex);

        if (status_dirty) {
            weather_display.showStatus(status_copy);
        }
        if (report_err_dirty) {
            weather_display.setReportError(report_err_active ? report_err_copy : nullptr);
        }
        if (was_notified) {
            weather_display.render(snapshot);
        }

        // Refresh the log view once per second while it's following the newest
        // line, or at once when the user pages through history. While the user
        // is scrolled back the text is frozen so it doesn't move under them.
        if (log_text != nullptr && weather_display.logViewActive()) {
            size_t stored = logRingStoredBytes();
            size_t max_offset = stored > LOG_TEXT_CAP - 1 ? stored - (LOG_TEXT_CAP - 1) : 0;
            weather_display.clampLogBackOffset(max_offset);
            size_t offset = weather_display.logViewBackOffset();
            bool due = now - last_log_refresh_us >= 1'000'000LL;
            bool filtered = weather_display.logViewFiltered();
            if (offset != last_log_offset || filtered != last_log_filtered ||
                (due && weather_display.logViewWantsRefresh())) {
                last_log_refresh_us = now;
                last_log_offset = offset;
                last_log_filtered = filtered;
                if (filtered) {
                    size_t raw_span = 0;
                    logRingSnapshotFilteredAt(log_text, LOG_TEXT_CAP, offset, &raw_span);
                    // Overlap consecutive pages by a quarter, like the unfiltered view.
                    weather_display.setLogPageStep(raw_span - raw_span / 4);
                } else {
                    logRingSnapshotAt(log_text, LOG_TEXT_CAP, offset);
                }
                weather_display.setLogText(log_text);
            }
        }

        lv_timer_handler();
    }
}

// ─── Entry point ─────────────────────────────────────────────────────────────

extern "C" void app_main(void) {
    xTaskCreatePinnedToCore(
        run_task,
        "Run",
        3 * 8192,
        NULL,
        1,
        NULL,
        1);
}
