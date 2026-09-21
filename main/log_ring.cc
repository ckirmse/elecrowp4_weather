#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "log_ring.h"

// 1 MB of PSRAM holds a couple of days of normal logging, so a failure that
// isn't noticed for 12+ hours is still fully visible in the on-screen view.
static constexpr size_t LOG_RING_SIZE_BYTES = 1024 * 1024;

static char * s_buf;
static size_t s_head;
static bool s_wrapped;
static SemaphoreHandle_t s_mutex;
static vprintf_like_t s_orig_vprintf;

// Appends to the ring, stripping ANSI color escape sequences so the text is
// clean for on-screen display.
static void ring_append(const char * data, size_t len) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\x1b') {
            while (i < len && data[i] != 'm') {
                i++;
            }
            continue;
        }
        s_buf[s_head] = c;
        s_head++;
        if (s_head >= LOG_RING_SIZE_BYTES) {
            s_head = 0;
            s_wrapped = true;
        }
    }
    xSemaphoreGive(s_mutex);
}

static int ring_vprintf(const char * fmt, va_list args) {
    if (s_buf != nullptr && !xPortInIsrContext()) {
        char line[256];
        va_list copy;
        va_copy(copy, args);
        int len = vsnprintf(line, sizeof(line), fmt, copy);
        va_end(copy);
        if (len > 0) {
            if ((size_t)len >= sizeof(line)) {
                len = sizeof(line) - 1;
            }
            ring_append(line, (size_t)len);
        }
    }
    return s_orig_vprintf(fmt, args);
}

void logRingInit() {
    s_buf = (char *)heap_caps_malloc(LOG_RING_SIZE_BYTES, MALLOC_CAP_SPIRAM);
    if (s_buf == nullptr) {
        return;
    }
    s_head = 0;
    s_wrapped = false;
    s_mutex = xSemaphoreCreateMutex();
    s_orig_vprintf = esp_log_set_vprintf(ring_vprintf);
}

size_t logRingStoredBytes() {
    if (s_buf == nullptr) {
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t stored = s_wrapped ? LOG_RING_SIZE_BYTES : s_head;
    xSemaphoreGive(s_mutex);
    return stored;
}

size_t logRingSnapshotAt(char * dst, size_t cap, size_t back_offset) {
    if (s_buf == nullptr || cap == 0) {
        if (cap > 0) {
            dst[0] = '\0';
        }
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t stored = s_wrapped ? LOG_RING_SIZE_BYTES : s_head;
    if (back_offset > stored) {
        back_offset = stored;
    }
    // Window is the `len` bytes ending `back_offset` bytes before the head.
    size_t len = stored - back_offset;
    if (len > cap - 1) {
        len = cap - 1;
    }
    size_t end = (s_head + LOG_RING_SIZE_BYTES - back_offset) % LOG_RING_SIZE_BYTES;
    size_t start = (end + LOG_RING_SIZE_BYTES - len) % LOG_RING_SIZE_BYTES;
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        dst[out++] = s_buf[(start + i) % LOG_RING_SIZE_BYTES];
    }
    xSemaphoreGive(s_mutex);
    dst[out] = '\0';

    // Drop a leading partial line when the window doesn't start at the oldest data.
    if (len < stored - back_offset) {
        char * nl = (char *)memchr(dst, '\n', out);
        if (nl != nullptr && nl + 1 < dst + out) {
            size_t skip = (size_t)(nl + 1 - dst);
            memmove(dst, dst + skip, out - skip + 1);
            out -= skip;
        }
    }
    return out;
}

static bool is_sensor_line(const char * line) {
    return strstr(line, "Main: BME680 |") != nullptr || strstr(line, "Main: AcuRite |") != nullptr;
}

size_t logRingSnapshotFilteredAt(char * dst, size_t cap, size_t back_offset, size_t * raw_span_bytes) {
    *raw_span_bytes = 0;
    if (s_buf == nullptr || cap == 0) {
        if (cap > 0) {
            dst[0] = '\0';
        }
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t stored = s_wrapped ? LOG_RING_SIZE_BYTES : s_head;
    if (back_offset > stored) {
        back_offset = stored;
    }
    size_t avail = stored - back_offset;
    size_t end = (s_head + LOG_RING_SIZE_BYTES - back_offset) % LOG_RING_SIZE_BYTES;

    // Walk backwards from the window end one line at a time, packing kept
    // lines into the tail of dst. Positions are distances back from `end`;
    // a line owns its trailing newline.
    size_t w = cap - 1;
    size_t line_end = 0;
    bool full = false;
    for (size_t d = 1; d <= avail + 1 && !full; d++) {
        bool at_oldest = d == avail + 1;
        if (!at_oldest && s_buf[(end + LOG_RING_SIZE_BYTES - d) % LOG_RING_SIZE_BYTES] != '\n') {
            continue;
        }
        size_t len = d - 1 - line_end;
        if (len > 0) {
            char head[160];
            size_t head_len = len < sizeof(head) - 1 ? len : sizeof(head) - 1;
            size_t line_start = (end + LOG_RING_SIZE_BYTES - (d - 1)) % LOG_RING_SIZE_BYTES;
            for (size_t i = 0; i < head_len; i++) {
                head[i] = s_buf[(line_start + i) % LOG_RING_SIZE_BYTES];
            }
            head[head_len] = '\0';
            if (!is_sensor_line(head)) {
                if (len > w) {
                    full = true;
                    break;
                }
                w -= len;
                for (size_t i = 0; i < len; i++) {
                    dst[w + i] = s_buf[(line_start + i) % LOG_RING_SIZE_BYTES];
                }
            }
        }
        line_end = d - 1;
    }
    xSemaphoreGive(s_mutex);

    *raw_span_bytes = line_end;
    size_t out = cap - 1 - w;
    memmove(dst, dst + w, out);
    dst[out] = '\0';
    return out;
}

size_t logRingSnapshot(char * dst, size_t cap) {
    return logRingSnapshotAt(dst, cap, 0);
}
