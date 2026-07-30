#pragma once

#include "driver/i2c_master.h"

// GT911 capacitive touch on the shared I2C bus (same bus as the BME680).
// Registers an LVGL pointer indev. Returns false if the controller is not
// detected; the UI simply runs without touch in that case.
bool touchInputInit(i2c_master_bus_handle_t bus);
