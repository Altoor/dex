#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * Start SNTP after the station gets an IP address. HTTPS certificate
 * validation needs a real wall clock, and the ESP32 has no battery-backed RTC,
 * so tailnet HTTPS endpoints fail until this has run.
 *
 * Idempotent and non-blocking: calling it on every GOT_IP event is fine.
 */
esp_err_t time_sync_start(void);

/* True once the clock looks like a real date (after 2023-11-14). */
bool time_sync_is_valid(void);
