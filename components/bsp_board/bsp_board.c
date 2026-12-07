#include "bsp_board.h"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/semphr.h"

static const char *TAG = "bsp_board";

static SemaphoreHandle_t s_bus_mutex = NULL;
static bsp_bus_restore_cb_t s_restore_cb = NULL;

esp_err_t bsp_bus_init(void)
{
    if (s_bus_mutex != NULL) {
        return ESP_OK;
    }

    s_bus_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_bus_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to create shared bus mutex");

    ESP_LOGI(TAG, "Shared display/touch bus mutex initialized");
    return ESP_OK;
}

esp_err_t bsp_bus_lock(TickType_t timeout_ticks)
{
    ESP_RETURN_ON_FALSE(s_bus_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "Bus mutex not initialized");

    if (xSemaphoreTake(s_bus_mutex, timeout_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

void bsp_bus_unlock(void)
{
    if (s_bus_mutex != NULL) {
        xSemaphoreGive(s_bus_mutex);
    }
}

void bsp_bus_register_restore_cb(bsp_bus_restore_cb_t cb)
{
    s_restore_cb = cb;
}

void bsp_bus_restore_lcd(void)
{
    if (s_restore_cb != NULL) {
        s_restore_cb();
    }
}

void bsp_board_log_pinout(void)
{
    ESP_LOGI(TAG, "Display: %dx%d landscape, i80 PCLK=%d Hz",
             BSP_LCD_H_RES, BSP_LCD_V_RES, BSP_LCD_PCLK_HZ);
    ESP_LOGI(TAG, "LCD Ctrl: WR=GPIO%d, RS(XM)=GPIO%d, CS(YP)=GPIO%d, RST=GPIO%d, RD=3.3V",
             BSP_PIN_LCD_WR, BSP_PIN_LCD_RS, BSP_PIN_LCD_CS, BSP_PIN_LCD_RST);
    ESP_LOGI(TAG, "LCD Data: D0(XP)=GPIO%d, D1(YM)=GPIO%d, D2=GPIO%d, D3=GPIO%d, "
                  "D4=GPIO%d, D5=GPIO%d, D6=GPIO%d, D7=GPIO%d",
             BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3,
             BSP_PIN_LCD_D4, BSP_PIN_LCD_D5, BSP_PIN_LCD_D6, BSP_PIN_LCD_D7);
    ESP_LOGI(TAG, "Touch Cal (12-bit baseline): L=%d, R=%d, T=%d, B=%d, Z_thresh=%d",
             BSP_TOUCH_CAL_LEFT, BSP_TOUCH_CAL_RIGHT,
             BSP_TOUCH_CAL_TOP, BSP_TOUCH_CAL_BOTTOM,
             BSP_TOUCH_PRESSURE_THRESHOLD);
}
