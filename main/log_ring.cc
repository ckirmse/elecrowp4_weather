#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "log_ring.h"

static constexpr size_t LOG_RING_SIZE_BYTES = 32 * 1024;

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

size_t logRingSnapshot(char * dst, size_t cap) {
    if (s_buf == nullptr || cap == 0) {
        if (cap > 0) {
            dst[0] = '\0';
        }
        return 0;
    }
    size_t out = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_wrapped) {
        size_t tail_len = LOG_RING_SIZE_BYTES - s_head;
        if (tail_len > cap - 1) {
            tail_len = cap - 1;
        }
        memcpy(dst, s_buf + s_head, tail_len);
        out = tail_len;
    }
    size_t head_len = s_head;
    if (head_len > cap - 1 - out) {
        head_len = cap - 1 - out;
    }
    memcpy(dst + out, s_buf, head_len);
    out += head_len;
    xSemaphoreGive(s_mutex);
    dst[out] = '\0';
    return out;
}
