#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch_gt911.h"
#include "lvgl.h"

#include "log_util.h"
#include "touch_input.h"

static const char * TAG = "TouchInput";

static constexpr gpio_num_t TOUCH_RST_PIN = GPIO_NUM_40;
static constexpr gpio_num_t TOUCH_INT_PIN = GPIO_NUM_42;
static constexpr int TOUCH_H_RES = 1024;
static constexpr int TOUCH_V_RES = 600;

static esp_lcd_touch_handle_t s_touch;

static void touch_read_cb(lv_indev_t * /* indev */, lv_indev_data_t * data) {
    esp_lcd_touch_read_data(s_touch);

    uint16_t x = 0;
    uint16_t y = 0;
    uint8_t count = 0;
    bool pressed = esp_lcd_touch_get_coordinates(s_touch, &x, &y, nullptr, &count, 1);
    if (pressed && count > 0) {
        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

bool touchInputInit(i2c_master_bus_handle_t bus) {
    // Equivalent to ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG(); spelled out because the
    // macro's partial initializer trips -Werror=missing-field-initializers.
    esp_lcd_panel_io_i2c_config_t io_cfg = {};
    io_cfg.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    io_cfg.scl_speed_hz = 400000;
    io_cfg.control_phase_bytes = 1;
    io_cfg.dc_bit_offset = 0;
    io_cfg.lcd_cmd_bits = 16;
    io_cfg.flags.disable_control_phase = 1;

    esp_lcd_panel_io_handle_t io = nullptr;
    esp_err_t err = esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io);
    if (err != ESP_OK) {
        eprintf(TAG, "GT911 panel IO init failed: %s", esp_err_to_name(err));
        return false;
    }

    esp_lcd_touch_config_t touch_cfg = {};
    touch_cfg.x_max = TOUCH_H_RES;
    touch_cfg.y_max = TOUCH_V_RES;
    touch_cfg.rst_gpio_num = TOUCH_RST_PIN;
    touch_cfg.int_gpio_num = TOUCH_INT_PIN;

    err = esp_lcd_touch_new_i2c_gt911(io, &touch_cfg, &s_touch);
    if (err != ESP_OK) {
        eprintf(TAG, "GT911 init failed: %s", esp_err_to_name(err));
        esp_lcd_panel_io_del(io);
        return false;
    }

    lv_indev_t * indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touch_read_cb);

    lprintf(TAG, "GT911 touch initialized (INT=%d RST=%d)", (int)TOUCH_INT_PIN, (int)TOUCH_RST_PIN);
    return true;
}
