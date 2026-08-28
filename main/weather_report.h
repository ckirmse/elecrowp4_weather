#pragma once

#include <stddef.h>

struct ReportData {
    float outdoor_temp_f;
    int outdoor_humidity;
    float indoor_pressure_hpa;
};

// HTTP GETs the report to mario.local. Blocks for up to the HTTP timeout.
// Returns true on a 2xx response; on failure fills err_buf with a short
// message suitable for the display.
bool weatherReportSend(const ReportData & data, char * err_buf, size_t err_len);

// Host name from the report URL (e.g. "mario.local"); empty string if unparsable.
const char * weatherReportHost();
