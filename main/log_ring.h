#pragma once

#include <stddef.h>

// In-RAM (PSRAM) ring buffer capturing all esp_log output, including
// lprintf/eprintf. Installed as the esp_log vprintf hook; the original
// hook still runs, so serial output is unchanged.

void logRingInit();

// Copies the buffered log in chronological order into dst (NUL-terminated).
// Returns the number of bytes copied, excluding the NUL.
size_t logRingSnapshot(char * dst, size_t cap);

// Like logRingSnapshot, but the copied window ends back_offset bytes before
// the newest data (clamped), so the UI can page back through history. The
// window starts at a line boundary unless it begins at the oldest data.
size_t logRingSnapshotAt(char * dst, size_t cap, size_t back_offset);

// Total bytes currently held in the ring.
size_t logRingStoredBytes();
