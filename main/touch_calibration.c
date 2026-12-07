#include "touch_calibration.h"

#include <stdbool.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_board.h"
#include "bsp_display.h"
#include "bsp_touch.h"

static const char *TAG = "touch_cal";

#define CAL_MARGIN               20    /* crosshair inset from each screen edge, px */
#define CAL_SAMPLES              8     /* steady pressed reads averaged per corner */
#define BOOT_HOLD_MS             400   /* finger must be down this long at boot to force recalibration */
#define WIZARD_RELEASE_TIMEOUT_MS 3000  /* max wait for initial boot hold lift before aborting */
#define CORNER_RELEASE_TIMEOUT_MS 10000 /* max wait for stylus lift after each corner */

static esp_err_t draw_crosshair(int cx, int cy, uint16_t color)
{
    ESP_RETURN_ON_ERROR(bsp_display_fill_rect(cx - 8, cy, 17, 1, color), TAG, "h line");
    ESP_RETURN_ON_ERROR(bsp_display_fill_rect(cx, cy - 8, 1, 17, color), TAG, "v line");
    ESP_RETURN_ON_ERROR(bsp_display_fill_rect(cx - 2, cy - 2, 5, 5, color), TAG, "centre");
    return ESP_OK;
}

static esp_err_t run_wizard(void)
{
    const int cx[4] = { CAL_MARGIN, BSP_LCD_H_RES - 1 - CAL_MARGIN, BSP_LCD_H_RES - 1 - CAL_MARGIN, CAL_MARGIN };
    const int cy[4] = { CAL_MARGIN, CAL_MARGIN, BSP_LCD_V_RES - 1 - CAL_MARGIN, BSP_LCD_V_RES - 1 - CAL_MARGIN };
    const char *names[4] = { "TOP-LEFT", "TOP-RIGHT", "BOTTOM-RIGHT", "BOTTOM-LEFT" };
    const uint16_t bg = BSP_RGB565(12, 16, 24);

    int16_t cap_x[4] = { 0 };
    int16_t cap_y[4] = { 0 };

    ESP_LOGI(TAG, "Calibration wizard: tap and hold each yellow crosshair with the stylus until it turns green");
    ESP_RETURN_ON_ERROR(bsp_display_fill_screen(bg), TAG, "clear");

    bsp_touch_point_t init_pt;
    int init_wait = 0;
    while (bsp_touch_read(&init_pt) == ESP_OK && init_pt.pressed) {
        vTaskDelay(pdMS_TO_TICKS(20));
        init_wait += 20;
        if (init_wait >= WIZARD_RELEASE_TIMEOUT_MS) {
            ESP_LOGW(TAG, "Touch stayed pressed >%d ms at boot (possible stuck touch/short); aborting wizard",
                     WIZARD_RELEASE_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
    }
    if (init_wait > 0) {
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    for (int i = 0; i < 4; i++) {
        ESP_LOGI(TAG, "Corner %d/4: %s (%d, %d)", i + 1, names[i], cx[i], cy[i]);
        ESP_RETURN_ON_ERROR(draw_crosshair(cx[i], cy[i], BSP_COLOR_YELLOW), TAG, "draw");

        int32_t sum_x = 0, sum_y = 0;
        int count = 0;
        bsp_touch_point_t pt;
        while (count < CAL_SAMPLES) {
            if (bsp_touch_read(&pt) == ESP_OK && pt.pressed) {
                sum_x += pt.raw_x;
                sum_y += pt.raw_y;
                count++;
            } else {
                sum_x = sum_y = 0;
                count = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        cap_x[i] = (int16_t)(sum_x / count);
        cap_y[i] = (int16_t)(sum_y / count);
        ESP_LOGI(TAG, "  captured raw=(%d, %d)", cap_x[i], cap_y[i]);

        ESP_RETURN_ON_ERROR(draw_crosshair(cx[i], cy[i], BSP_COLOR_GREEN), TAG, "draw ok");
        vTaskDelay(pdMS_TO_TICKS(250));
        int release_ms = 0;
        while (bsp_touch_read(&pt) == ESP_OK && pt.pressed) {
            vTaskDelay(pdMS_TO_TICKS(20)); /* wait for stylus lift */
            release_ms += 20;
            if (release_ms >= CORNER_RELEASE_TIMEOUT_MS) {
                ESP_LOGW(TAG, "Touch never released after corner %d/4; aborting wizard", i + 1);
                return ESP_ERR_TIMEOUT;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(150));
        ESP_RETURN_ON_ERROR(bsp_display_fill_rect(cx[i] - 10, cy[i] - 10, 21, 21, bg), TAG, "erase");
    }

    return bsp_touch_calibrate_from_corners(cap_x, cap_y, CAL_MARGIN, CAL_MARGIN);
}

/* True if the screen stays pressed for BOOT_HOLD_MS right now. */
static bool held_at_boot(void)
{
    bsp_touch_point_t pt;
    for (int waited = 0; waited < BOOT_HOLD_MS; waited += 20) {
        if (bsp_touch_read(&pt) != ESP_OK || !pt.pressed) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

esp_err_t touch_calibration_ensure(void)
{
    bool need = false;
    if (bsp_touch_load_calibration() != ESP_OK) {
        ESP_LOGI(TAG, "No saved calibration: running wizard");
        need = true;
    } else if (held_at_boot()) {
        ESP_LOGI(TAG, "Screen held at boot: forcing recalibration");
        need = true;
    }
    if (!need) {
        return ESP_OK;
    }

    esp_err_t err = run_wizard();
    if (err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_RESPONSE) {
        ESP_LOGW(TAG, "Calibration aborted (%s); continuing with previous calibration", esp_err_to_name(err));
        return ESP_OK;
    }
    return err;
}
