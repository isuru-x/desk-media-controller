#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_lcd_panel_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Build an RGB565 colour from 8-bit components. */
#define BSP_RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xF8) >> 3)))

#define BSP_COLOR_BLACK   BSP_RGB565(0, 0, 0)
#define BSP_COLOR_WHITE   BSP_RGB565(255, 255, 255)
#define BSP_COLOR_RED     BSP_RGB565(255, 0, 0)
#define BSP_COLOR_GREEN   BSP_RGB565(0, 255, 0)
#define BSP_COLOR_BLUE    BSP_RGB565(0, 0, 255)
#define BSP_COLOR_YELLOW  BSP_RGB565(255, 255, 0)
#define BSP_COLOR_CYAN    BSP_RGB565(0, 255, 255)
#define BSP_COLOR_MAGENTA BSP_RGB565(255, 0, 255)

/**
 * @brief Bring up the ILI9341 on the ESP32 i80 (I2S-emulated 8080) bus in 320x240 landscape.
 *
 * Requires bsp_bus_init() to have been called. Idempotent.
 *
 * @return ESP_OK, or an esp_err_t from the esp_lcd driver stack.
 */
esp_err_t bsp_display_init(void);

/**
 * @brief Draw an RGB565 bitmap. Blocks until the DMA transfer has fully completed.
 *
 * The shared display/touch bus lock is held during each DMA strip, so a touch read can
 * never overlap a display transfer. Coordinates follow esp_lcd: [x0,x1) x [y0,y1).
 *
 * @param pixels Row-major RGB565, (x1-x0)*(y1-y0) entries.
 */
esp_err_t bsp_display_draw_bitmap(int x0, int y0, int x1, int y1, const uint16_t *pixels);

/** @brief Fill a rectangle [x,x+w) x [y,y+h) with one colour. Clipped to the screen. */
esp_err_t bsp_display_fill_rect(int x, int y, int w, int h, uint16_t color);

/** @brief Fill the whole screen. */
esp_err_t bsp_display_fill_screen(uint16_t color);

/** @brief Raw esp_lcd panel handle (for the LVGL port in Phase 4). NULL before init. */
esp_lcd_panel_handle_t bsp_display_get_panel(void);

/** @brief Colour cycle + geometry/orientation test screen. Leaves the geometry screen showing. */
esp_err_t bsp_display_run_test_pattern(void);

#ifdef __cplusplus
}
#endif
