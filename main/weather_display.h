#pragma once

#include <stddef.h>
#include <time.h>

#include "lvgl.h"
#include "display.h"
#include "weather_state.h"

class WeatherDisplay {
public:
    WeatherDisplay();
    ~WeatherDisplay() = default;

    void init(Display & display);
    void render(const WeatherState & state);
    void showStatus(const char * msg);
    void showRadioError(const char * msg);
    void setReportError(const char * msg);  // nullptr clears

    // Log view: full-screen scrollable log text, toggled by touch.
    // text passed to setLogText must stay valid until the next call.
    void showLogView();
    void showMainView();
    bool logViewActive() const { return m_log_active; }
    void setLogText(const char * text);
    // False while the user is reading history (scrolled up or paged back):
    // new text would shift the lines under them.
    bool logViewWantsRefresh() const;
    // Paging through log history: bytes before the newest data at which the
    // displayed window ends (0 = live tail). The UI loop clamps it to what the
    // ring actually holds.
    size_t logViewBackOffset() const { return m_log_back_offset; }
    // Filtered view hides the periodic sensor lines; its paging step is the
    // ring span the last filtered window covered.
    bool logViewFiltered() const { return m_log_filtered; }
    void setLogPageStep(size_t step_bytes) { m_log_page_step_bytes = step_bytes; }
    void clampLogBackOffset(size_t max_offset);

private:
    lv_obj_t * m_screen;

    // Log view screen
    lv_obj_t * m_log_screen = nullptr;
    lv_obj_t * m_log_container = nullptr;
    lv_obj_t * m_log_label = nullptr;
    lv_obj_t * m_log_page_label = nullptr;
    bool m_log_active = false;
    size_t m_log_back_offset = 0;
    bool m_log_filtered = false;
    size_t m_log_page_step_bytes = 0;
    lv_obj_t * m_log_filter_label = nullptr;
    enum class LogScroll { None, Top, Bottom };
    LogScroll m_log_scroll_request = LogScroll::None;

    void pageLog(bool older);
    void updateLogPageLabel();

    // Display-off state: a black screen with the backlight cut; any touch wakes.
    Display * m_display = nullptr;
    lv_obj_t * m_off_screen = nullptr;
    void displayOff();
    void displayOn();

    // Right column: outdoor temperature and humidity
    lv_obj_t * m_outdoor_temp_int_label;
    lv_obj_t * m_outdoor_temp_unit_label;
    lv_obj_t * m_outdoor_temp_c_label;
    lv_obj_t * m_outdoor_humidity_label;

    // Left column: date, time, indoor temperature, pressure, indoor humidity
    lv_obj_t * m_indoor_temp_label;
    lv_obj_t * m_indoor_humidity_label;
    lv_obj_t * m_pressure_label;
    lv_obj_t * m_date_label;
    lv_obj_t * m_gas_label;
    lv_obj_t * m_gas_zone_label;

    // Status bar (bottom of screen)
    lv_obj_t * m_status_label;
    lv_obj_t * m_stale_label;

    bool m_is_stale = false;
    char m_stale_text[32] = {};
    bool m_report_err_active = false;
    char m_report_err[64] = {};

    lv_style_t m_style_big;
    lv_style_t m_style_value;
    lv_style_t m_style_date;
    lv_style_t m_style_medium;
    lv_style_t m_style_small;
    lv_style_t m_style_dark_bg;

    void checkStaleness(const WeatherState & state);
    void updateBottomRightLabel();
};
