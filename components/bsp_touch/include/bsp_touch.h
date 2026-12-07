#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Single resistive touch sample in both mapped screen coordinates and raw 12-bit ADC units. */
typedef struct {
    bool pressed;    /**< True when pressure exceeds calibration threshold */
    int16_t x;       /**< Mapped landscape X in [0, BSP_LCD_H_RES - 1] */
    int16_t y;       /**< Mapped landscape Y in [0, BSP_LCD_V_RES - 1] */
    uint16_t z;      /**< Estimated contact pressure in [0, 4095] (higher = firmer) */
    int16_t raw_x;   /**< Raw 12-bit portrait X ADC reading (median-filtered) */
    int16_t raw_y;   /**< Raw 12-bit portrait Y ADC reading (median-filtered) */
} bsp_touch_point_t;

/** @brief Resistive touch calibration and axis-mapping parameters. */
typedef struct {
    int16_t left;
    int16_t right;
    int16_t top;
    int16_t bottom;
    uint16_t z_threshold;
    bool swap_xy;
    bool invert_x;
    bool invert_y;
} bsp_touch_cal_t;

/**
 * @brief Initialize ADC1 oneshot driver for the 4-wire resistive touchscreen.
 *
 * Verifies that XM and YP map to ADC1 (Wi-Fi safe). Does not disturb shared LCD pins
 * until bsp_touch_read() acquires bsp_bus_lock(). Idempotent.
 */
esp_err_t bsp_touch_init(void);

/**
 * @brief Sample the resistive touchscreen safely across the shared LCD/touch bus.
 *
 * Acquires bsp_bus_lock(), switches shared pins to ADC1/GPIO to measure Z, X, and Y,
 * restores LCD i80 pin routing via bsp_bus_restore_lcd(), and releases the bus lock.
 *
 * @param[out] out Populated with pressed state, mapped landscape X/Y, pressure Z, and raw values.
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if the shared bus lock could not be acquired,
 *         or an ESP-IDF driver error code.
 */
esp_err_t bsp_touch_read(bsp_touch_point_t *out);

/** @brief Retrieve the active touch calibration parameters. */
void bsp_touch_get_calibration(bsp_touch_cal_t *out);

/** @brief Update the active touch calibration parameters at runtime (RAM only). */
void bsp_touch_set_calibration(const bsp_touch_cal_t *cal);

/**
 * @brief Load persisted touch calibration from NVS ("touch_cal" namespace).
 *
 * @return ESP_OK if loaded, ESP_ERR_NVS_NOT_FOUND if no calibration is saved yet.
 */
esp_err_t bsp_touch_load_calibration(void);

/**
 * @brief Apply and persist touch calibration to NVS ("touch_cal" namespace).
 */
esp_err_t bsp_touch_save_calibration(const bsp_touch_cal_t *cal);

/**
 * @brief Compute linear edge-to-edge calibration from 4 tapped corner crosshairs (TL, TR, BR, BL)
 *        inset by (margin_x, margin_y) pixels from the screen edges, apply it, and persist to NVS.
 *
 * Automatically determines axis swap and polarity from the 4 corner samples.
 */
esp_err_t bsp_touch_calibrate_from_corners(const int16_t raw_x[4], const int16_t raw_y[4],
                                           int16_t margin_x, int16_t margin_y);

#ifdef __cplusplus
}
#endif
