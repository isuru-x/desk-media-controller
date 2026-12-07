#include "bsp_display.h"

#include <stdbool.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_i80.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_rom_gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "soc/lcd_periph.h"
#include "soc/soc_caps.h"

#include "bsp_board.h"

static const char *TAG = "bsp_display";

#define MAX_LINES_PER_XFER   CONFIG_DMC_LCD_MAX_TRANSFER_LINES

/* Kconfig bools are #define'd to 1 when enabled and simply ABSENT when disabled,
 * so map them to a real 0/1 constant before using them as values. */
#ifdef CONFIG_DMC_LCD_SWAP_XY
#define CFG_SWAP_XY 1
#else
#define CFG_SWAP_XY 0
#endif
#ifdef CONFIG_DMC_LCD_MIRROR_X
#define CFG_MIRROR_X 1
#else
#define CFG_MIRROR_X 0
#endif
#ifdef CONFIG_DMC_LCD_MIRROR_Y
#define CFG_MIRROR_Y 1
#else
#define CFG_MIRROR_Y 0
#endif
#ifdef CONFIG_DMC_LCD_INVERT_COLORS
#define CFG_INVERT 1
#else
#define CFG_INVERT 0
#endif
#ifdef CONFIG_DMC_LCD_COLOR_ORDER_BGR
#define CFG_BGR 1
#else
#define CFG_BGR 0
#endif
#define MAX_TRANSFER_BYTES   (BSP_LCD_H_RES * MAX_LINES_PER_XFER * (int)sizeof(uint16_t))
#define XFER_TIMEOUT_MS      1000
#define BUS_LOCK_TIMEOUT_MS  2000

static esp_lcd_i80_bus_handle_t s_i80_bus;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_xfer_done;   /* given from ISR when a colour DMA transfer completes */
static uint16_t *s_strip;               /* scratch strip for fill_rect, internal DMA-capable RAM */
static bool s_inited;

/**
 * @brief Restore the four pins shared with the resistive touchscreen back to i80 LCD mode.
 *
 * Called under bsp_bus_lock() after every touch sample. Order matters:
 *   1. Hold CS HIGH (deselected) while returning RS/CS/D0/D1 from RTC/analog/touch modes.
 *   2. Return D0/D1 to digital outputs and reconnect I2S0 parallel data signals via GPIO matrix.
 *   3. Re-assert CS LOW at the end: esp_lcd_panel_io_i2s keeps CS asserted for the single
 *      active device (only toggling CS in lcd_i80_switch_devices when switching devices).
 */
static void restore_i80_pins(void)
{
    /* 1) Return CS and RS from RTC/analog mode to digital outputs, keeping CS HIGH during switch */
    gpio_set_level(BSP_PIN_LCD_CS, 1);
    const gpio_config_t ctrl_cfg = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_RS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&ctrl_cfg);
    gpio_set_level(BSP_PIN_LCD_CS, 1);
    gpio_set_level(BSP_PIN_LCD_RS, 1);

    /* 2) Return D0 & D1 to outputs and re-route I2S0 parallel LCD data signals */
    const gpio_config_t data_cfg = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_D0) | (1ULL << BSP_PIN_LCD_D1),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&data_cfg);

#if SOC_I2S_TRANS_SIZE_ALIGN_WORD
    esp_rom_gpio_connect_out_signal(BSP_PIN_LCD_D0, lcd_periph_i2s_signals.buses[0].data_sigs[0 + 8], false, false);
    esp_rom_gpio_connect_out_signal(BSP_PIN_LCD_D1, lcd_periph_i2s_signals.buses[0].data_sigs[1 + 8], false, false);
#else
    esp_rom_gpio_connect_out_signal(BSP_PIN_LCD_D0, lcd_periph_i2s_signals.buses[0].data_sigs[SOC_I2S_MAX_DATA_WIDTH - 8 + 0], false, false);
    esp_rom_gpio_connect_out_signal(BSP_PIN_LCD_D1, lcd_periph_i2s_signals.buses[0].data_sigs[SOC_I2S_MAX_DATA_WIDTH - 8 + 1], false, false);
#endif

    /* 3) Re-assert CS LOW to match esp_lcd_panel_io_i2s's cached active-device state */
    gpio_set_level(BSP_PIN_LCD_CS, 0);
}

/* Runs in ISR context: signal the waiting task that the DMA transfer finished. */
static bool on_color_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_xfer_done, &high_task_woken);
    return high_task_woken == pdTRUE;
}

/* Send one strip and wait for completion. Caller must hold the bus lock. */
static esp_err_t tx_strip_locked(int x0, int y0, int x1, int y1, const uint16_t *pixels)
{
    xSemaphoreTake(s_xfer_done, 0); /* drop any stale token */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, pixels), TAG, "draw_bitmap");
    if (xSemaphoreTake(s_xfer_done, pdMS_TO_TICKS(XFER_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "DMA transfer timeout");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t bsp_display_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_xfer_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_xfer_done, ESP_ERR_NO_MEM, TAG, "semaphore alloc");

    s_strip = heap_caps_malloc(MAX_TRANSFER_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    ESP_RETURN_ON_FALSE(s_strip, ESP_ERR_NO_MEM, TAG, "strip buffer alloc (%d bytes)", MAX_TRANSFER_BYTES);

    ESP_RETURN_ON_ERROR(bsp_bus_lock(pdMS_TO_TICKS(BUS_LOCK_TIMEOUT_MS)), TAG, "bus lock");

    esp_err_t ret = ESP_OK;

    /* 1) The i80 bus: owns D0..D7 + WR + DC (RS). Pins are routed through the GPIO matrix. */
    const esp_lcd_i80_bus_config_t bus_cfg = {
        .dc_gpio_num = BSP_PIN_LCD_RS,
        .wr_gpio_num = BSP_PIN_LCD_WR,
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .data_gpio_nums = {
            BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3,
            BSP_PIN_LCD_D4, BSP_PIN_LCD_D5, BSP_PIN_LCD_D6, BSP_PIN_LCD_D7,
        },
        .bus_width = 8,
        .max_transfer_bytes = MAX_TRANSFER_BYTES,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_i80_bus(&bus_cfg, &s_i80_bus), fail, TAG, "new i80 bus");

    /* 2) The panel IO: one 8080 "device" on that bus (the ILI9341, selected by CS). */
    const esp_lcd_panel_io_i80_config_t io_cfg = {
        .cs_gpio_num = BSP_PIN_LCD_CS,
        .pclk_hz = BSP_LCD_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_trans_done,
        .user_ctx = NULL,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .dc_levels = {
            .dc_idle_level = 0,
            .dc_cmd_level = 0,
            .dc_dummy_level = 0,
            .dc_data_level = 1,
        },
        .flags = {
#if CONFIG_DMC_LCD_SWAP_COLOR_BYTES
            .swap_color_bytes = 1,
#endif
        },
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_i80(s_i80_bus, &io_cfg, &s_io), fail, TAG, "new panel io");

    /* 3) The panel: ILI9341 command set on top of that IO. */
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BSP_PIN_LCD_RST,
#if CONFIG_DMC_LCD_COLOR_ORDER_BGR
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
#else
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
#endif
        .bits_per_pixel = 16,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_ili9341(s_io, &panel_cfg, &s_panel), fail, TAG, "new ili9341");

    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(s_panel), fail, TAG, "panel reset");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(s_panel), fail, TAG, "panel init");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_invert_color(s_panel, CFG_INVERT), fail, TAG, "invert");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_swap_xy(s_panel, CFG_SWAP_XY), fail, TAG, "swap_xy");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_mirror(s_panel, CFG_MIRROR_X, CFG_MIRROR_Y), fail, TAG, "mirror");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), fail, TAG, "display on");

    s_inited = true;
    bsp_bus_register_restore_cb(restore_i80_pins);
    bsp_bus_unlock();
    ESP_LOGI(TAG, "ILI9341 up: %dx%d, pclk=%d Hz, max %d lines/xfer (%d bytes), bgr=%d swapxy=%d mx=%d my=%d inv=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES, BSP_LCD_PCLK_HZ, MAX_LINES_PER_XFER, MAX_TRANSFER_BYTES,
             CFG_BGR, CFG_SWAP_XY, CFG_MIRROR_X, CFG_MIRROR_Y, CFG_INVERT);
    return ESP_OK;

fail:
    bsp_bus_unlock();
    if (s_panel) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    if (s_i80_bus) {
        esp_lcd_del_i80_bus(s_i80_bus);
        s_i80_bus = NULL;
    }
    heap_caps_free(s_strip);
    s_strip = NULL;
    return ret;
}

esp_lcd_panel_handle_t bsp_display_get_panel(void)
{
    return s_panel;
}

esp_err_t bsp_display_draw_bitmap(int x0, int y0, int x1, int y1, const uint16_t *pixels)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialised");
    ESP_RETURN_ON_FALSE(pixels, ESP_ERR_INVALID_ARG, TAG, "null pixels");
    ESP_RETURN_ON_FALSE(x0 >= 0 && y0 >= 0 && x1 <= BSP_LCD_H_RES && y1 <= BSP_LCD_V_RES && x1 > x0 && y1 > y0,
                        ESP_ERR_INVALID_ARG, TAG, "bad rect [%d,%d)x[%d,%d)", x0, x1, y0, y1);

    const int w = x1 - x0;
    int rows_per_xfer = MAX_TRANSFER_BYTES / (w * (int)sizeof(uint16_t));
    if (rows_per_xfer < 1) {
        rows_per_xfer = 1;
    }

    esp_err_t ret = ESP_OK;
    for (int y = y0; y < y1 && ret == ESP_OK; y += rows_per_xfer) {
        int ye = (y + rows_per_xfer < y1) ? (y + rows_per_xfer) : y1;
        ret = bsp_bus_lock(pdMS_TO_TICKS(BUS_LOCK_TIMEOUT_MS));
        if (ret != ESP_OK) {
            break;
        }
        ret = tx_strip_locked(x0, y, x1, ye, pixels + (size_t)(y - y0) * w);
        bsp_bus_unlock(); /* released between strips so touch sampling can interleave */
    }
    return ret;
}

esp_err_t bsp_display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialised");

    /* clip */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > BSP_LCD_H_RES) { w = BSP_LCD_H_RES - x; }
    if (y + h > BSP_LCD_V_RES) { h = BSP_LCD_V_RES - y; }
    if (w <= 0 || h <= 0) {
        return ESP_OK;
    }

    int rows_per_xfer = MAX_TRANSFER_BYTES / (w * (int)sizeof(uint16_t));
    if (rows_per_xfer < 1) {
        rows_per_xfer = 1;
    }
    int rows_in_strip = (h < rows_per_xfer) ? h : rows_per_xfer;

    /* s_strip is shared scratch, so hold the lock for the whole fill. */
    ESP_RETURN_ON_ERROR(bsp_bus_lock(pdMS_TO_TICKS(BUS_LOCK_TIMEOUT_MS)), TAG, "bus lock");
    for (int i = 0; i < w * rows_in_strip; i++) {
        s_strip[i] = color;
    }

    esp_err_t ret = ESP_OK;
    for (int yy = y; yy < y + h && ret == ESP_OK; yy += rows_in_strip) {
        int ye = (yy + rows_in_strip < y + h) ? (yy + rows_in_strip) : (y + h);
        ret = tx_strip_locked(x, yy, x + w, ye, s_strip);
    }
    bsp_bus_unlock();
    return ret;
}

esp_err_t bsp_display_fill_screen(uint16_t color)
{
    return bsp_display_fill_rect(0, 0, BSP_LCD_H_RES, BSP_LCD_V_RES, color);
}
