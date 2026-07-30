#pragma once

#include <stddef.h>

// In-RAM (PSRAM) ring buffer capturing all esp_log output, including
// lprintf/eprintf. Installed as the esp_log vprintf hook; the original
// hook still runs, so serial output is unchanged.

void logRingInit();

// Copies the buffered log in chronological order into dst (NUL-terminated).
// Returns the number of bytes copied, excluding the NUL.
size_t logRingSnapshot(char * dst, size_t cap);
