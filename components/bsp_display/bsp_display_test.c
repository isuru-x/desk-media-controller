#include <stdint.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_board.h"
#include "bsp_display.h"

static const char *TAG = "bsp_display_test";

#define CHECK(x) ESP_RETURN_ON_ERROR((x), TAG, "%s", #x)

static esp_err_t solid_step(const char *name, uint16_t color)
{
    int64_t t0 = esp_timer_get_time();
    CHECK(bsp_display_fill_screen(color));
    int64_t dt_us = esp_timer_get_time() - t0;
    ESP_LOGI(TAG, "Expect solid %-5s | full-screen fill took %lld ms", name, (long long)(dt_us / 1000));
    vTaskDelay(pdMS_TO_TICKS(700));
    return ESP_OK;
}

static esp_err_t draw_geometry_screen(void)
{
    const int W = BSP_LCD_H_RES;
    const int H = BSP_LCD_V_RES;
    const uint16_t bg = BSP_RGB565(24, 24, 32);

    CHECK(bsp_display_fill_screen(bg));

    /* 2 px white border: proves the full 320x240 area is addressable, no offset/clipping. */
    CHECK(bsp_display_fill_rect(0, 0, W, 2, BSP_COLOR_WHITE));
    CHECK(bsp_display_fill_rect(0, H - 2, W, 2, BSP_COLOR_WHITE));
    CHECK(bsp_display_fill_rect(0, 0, 2, H, BSP_COLOR_WHITE));
    CHECK(bsp_display_fill_rect(W - 2, 0, 2, H, BSP_COLOR_WHITE));

    /* Corner squares: TL red, TR green, BR blue, BL yellow -> orientation + mirroring check. */
    const int s = 24, m = 6;
    CHECK(bsp_display_fill_rect(m, m, s, s, BSP_COLOR_RED));
    CHECK(bsp_display_fill_rect(W - m - s, m, s, s, BSP_COLOR_GREEN));
    CHECK(bsp_display_fill_rect(W - m - s, H - m - s, s, s, BSP_COLOR_BLUE));
    CHECK(bsp_display_fill_rect(m, H - m - s, s, s, BSP_COLOR_YELLOW));

    /* 8 colour bars: white yellow cyan green magenta red blue black */
    const uint16_t bars[8] = {
        BSP_COLOR_WHITE, BSP_COLOR_YELLOW, BSP_COLOR_CYAN, BSP_COLOR_GREEN,
        BSP_COLOR_MAGENTA, BSP_COLOR_RED, BSP_COLOR_BLUE, BSP_COLOR_BLACK,
    };
    for (int i = 0; i < 8; i++) {
        CHECK(bsp_display_fill_rect(i * (W / 8), 40, W / 8, 40, bars[i]));
    }

    /* 64-step grayscale ramp */
    for (int i = 0; i < 64; i++) {
        uint8_t v = (uint8_t)(i * 4 + 3);
        CHECK(bsp_display_fill_rect(i * (W / 64), 88, W / 64, 20, BSP_RGB565(v, v, v)));
    }

    /* Centre crosshair */
    CHECK(bsp_display_fill_rect(W / 2 - 10, H / 2, 21, 1, BSP_COLOR_WHITE));
    CHECK(bsp_display_fill_rect(W / 2, H / 2 - 10, 1, 21, BSP_COLOR_WHITE));

    /* Tick marks every 40 px along bottom and left edges */
    for (int x = 40; x < W; x += 40) {
        CHECK(bsp_display_fill_rect(x, H - 14, 1, 10, BSP_COLOR_WHITE));
    }
    for (int y = 40; y < H; y += 40) {
        CHECK(bsp_display_fill_rect(4, y, 10, 1, BSP_COLOR_WHITE));
    }

    /* Big "F": reads correctly only if the image is neither mirrored nor rotated. */
    const uint16_t f = BSP_COLOR_WHITE;
    CHECK(bsp_display_fill_rect(60, 125, 14, 80, f));   /* stem */
    CHECK(bsp_display_fill_rect(60, 125, 56, 14, f));   /* top arm */
    CHECK(bsp_display_fill_rect(60, 156, 40, 12, f));   /* middle arm */

    /* Right-hand block: three nested rectangles for aspect-ratio sanity (should look square-cornered) */
    CHECK(bsp_display_fill_rect(190, 125, 110, 80, BSP_COLOR_MAGENTA));
    CHECK(bsp_display_fill_rect(200, 135, 90, 60, BSP_COLOR_CYAN));
    CHECK(bsp_display_fill_rect(210, 145, 70, 40, BSP_COLOR_BLACK));
    return ESP_OK;
}

esp_err_t bsp_display_run_test_pattern(void)
{
    CHECK(solid_step("RED", BSP_COLOR_RED));
    CHECK(solid_step("GREEN", BSP_COLOR_GREEN));
    CHECK(solid_step("BLUE", BSP_COLOR_BLUE));
    CHECK(solid_step("WHITE", BSP_COLOR_WHITE));
    CHECK(solid_step("BLACK", BSP_COLOR_BLACK));

    int64_t t0 = esp_timer_get_time();
    CHECK(draw_geometry_screen());
    ESP_LOGI(TAG, "Geometry screen drawn in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
    ESP_LOGI(TAG, "Geometry screen: red square TOP-LEFT, green TOP-RIGHT, blue BOTTOM-RIGHT, yellow BOTTOM-LEFT, 'F' upright");
    return ESP_OK;
}
