#pragma once

#include "esp_err.h"

/**
 * @brief Make sure the touchscreen has a valid calibration.
 *
 * Runs the 4-corner stylus wizard (raw bsp_display drawing, before LVGL starts) when:
 *   - no calibration is stored in NVS yet, or
 *   - the screen is being touched during boot (hold a finger on the screen while resetting).
 *
 * Requires bsp_display_init() and bsp_touch_init().
 */
esp_err_t touch_calibration_ensure(void);
