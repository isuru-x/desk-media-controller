#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name Display geometry and bus clock (from Kconfig.projbuild)
 * @{
 */
#define BSP_LCD_H_RES   CONFIG_DMC_LCD_H_RES
#define BSP_LCD_V_RES   CONFIG_DMC_LCD_V_RES
#define BSP_LCD_PCLK_HZ CONFIG_DMC_LCD_PCLK_HZ
/** @} */

/**
 * @name 8080 8-bit parallel bus GPIOs (from Kconfig.projbuild)
 * @{
 */
#define BSP_PIN_LCD_WR  CONFIG_DMC_PIN_LCD_WR
#define BSP_PIN_LCD_RS  CONFIG_DMC_PIN_LCD_RS
#define BSP_PIN_LCD_CS  CONFIG_DMC_PIN_LCD_CS
#define BSP_PIN_LCD_RST CONFIG_DMC_PIN_LCD_RST
#define BSP_PIN_LCD_D0  CONFIG_DMC_PIN_LCD_D0
#define BSP_PIN_LCD_D1  CONFIG_DMC_PIN_LCD_D1
#define BSP_PIN_LCD_D2  CONFIG_DMC_PIN_LCD_D2
#define BSP_PIN_LCD_D3  CONFIG_DMC_PIN_LCD_D3
#define BSP_PIN_LCD_D4  CONFIG_DMC_PIN_LCD_D4
#define BSP_PIN_LCD_D5  CONFIG_DMC_PIN_LCD_D5
#define BSP_PIN_LCD_D6  CONFIG_DMC_PIN_LCD_D6
#define BSP_PIN_LCD_D7  CONFIG_DMC_PIN_LCD_D7
/** @} */

/**
 * @name Multiplexed 4-wire resistive touch GPIOs (shared with LCD bus)
 * @{
 */
#define BSP_PIN_TOUCH_XM BSP_PIN_LCD_RS /* ADC1_CH4 (Wi-Fi safe) */
#define BSP_PIN_TOUCH_YP BSP_PIN_LCD_CS /* ADC1_CH5 (Wi-Fi safe) */
#define BSP_PIN_TOUCH_XP BSP_PIN_LCD_D0 /* Bidirectional digital/analog */
#define BSP_PIN_TOUCH_YM BSP_PIN_LCD_D1 /* Bidirectional digital/analog */
/** @} */

/**
 * @name Touch calibration baseline (12-bit ADC values from Kconfig)
 * @{
 */
#define BSP_TOUCH_CAL_LEFT           CONFIG_DMC_TOUCH_CAL_LEFT
#define BSP_TOUCH_CAL_RIGHT          CONFIG_DMC_TOUCH_CAL_RIGHT
#define BSP_TOUCH_CAL_TOP            CONFIG_DMC_TOUCH_CAL_TOP
#define BSP_TOUCH_CAL_BOTTOM         CONFIG_DMC_TOUCH_CAL_BOTTOM
#define BSP_TOUCH_PRESSURE_THRESHOLD CONFIG_DMC_TOUCH_PRESSURE_THRESHOLD
/** @} */

/**
 * @brief Initialize the shared display/touch bus mutex.
 *
 * Safe to call multiple times (idempotent). Must be called before any display
 * or touch driver attempts to acquire the shared parallel/ADC pins.
 *
 * @return ESP_OK on success, or ESP_ERR_NO_MEM if the FreeRTOS mutex could not be allocated.
 */
esp_err_t bsp_bus_init(void);

/**
 * @brief Acquire exclusive ownership of the shared 8080/touch GPIO bus.
 *
 * @param timeout_ticks Maximum FreeRTOS ticks to wait (e.g. portMAX_DELAY).
 * @return ESP_OK when acquired, ESP_ERR_INVALID_STATE if bsp_bus_init() was not called,
 *         or ESP_ERR_TIMEOUT if the mutex was not available before timeout.
 */
esp_err_t bsp_bus_lock(TickType_t timeout_ticks);

/**
 * @brief Release exclusive ownership of the shared 8080/touch GPIO bus.
 */
void bsp_bus_unlock(void);

/** @brief Callback invoked to restore LCD peripheral pin routing after a shared-bus touch read. */
typedef void (*bsp_bus_restore_cb_t)(void);

/**
 * @brief Register a callback that restores the display bus GPIOs after shared-pin access.
 *
 * Called by bsp_display_init(). Passing NULL clears the callback.
 */
void bsp_bus_register_restore_cb(bsp_bus_restore_cb_t cb);

/**
 * @brief Restore display bus GPIO/peripheral routing after non-display use of shared pins.
 *
 * Caller MUST hold bsp_bus_lock(). Safe no-op if no restore callback is registered.
 */
void bsp_bus_restore_lcd(void);

/**
 * @brief Log the configured board geometry and GPIO pin assignments.
 */
void bsp_board_log_pinout(void);

#ifdef __cplusplus
}
#endif
