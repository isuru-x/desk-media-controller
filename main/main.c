#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_chip_info.h"
#include "esp_clk_tree.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "bsp_board.h"
#include "bsp_display.h"
#include "bsp_touch.h"
#include "ui_lvgl.h"

#include "app_controller.h"
#include "touch_calibration.h"

static const char *TAG = "app_main";

#define PSRAM_TEST_BYTES   (64U * 1024U)
#define HEARTBEAT_MS       10000U

/** @brief Initialize NVS flash, erasing and retrying if layout/version changed. */
static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition incompatible/full (0x%x); erasing and reinitializing", err);
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

/** @brief Convert an OTA image state enum into a human-readable string. */
static const char *ota_state_to_str(esp_ota_img_states_t state)
{
    switch (state) {
    case ESP_OTA_IMG_NEW:
        return "NEW";
    case ESP_OTA_IMG_PENDING_VERIFY:
        return "PENDING_VERIFY";
    case ESP_OTA_IMG_VALID:
        return "VALID";
    case ESP_OTA_IMG_INVALID:
        return "INVALID";
    case ESP_OTA_IMG_ABORTED:
        return "ABORTED";
    case ESP_OTA_IMG_UNDEFINED:
    default:
        return "UNDEFINED";
    }
}

/** @brief Log running OTA slot and its current boot state. */
static void log_ota_boot_state(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        ESP_LOGW(TAG, "Could not determine running OTA partition");
        return;
    }

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    esp_err_t err = esp_ota_get_state_partition(running, &ota_state);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Running partition: '%s' at 0x%06" PRIx32 " (%" PRIu32 " KB), state=%s",
                 running->label, running->address, running->size / 1024U,
                 ota_state_to_str(ota_state));
    } else {
        ESP_LOGI(TAG, "Running partition: '%s' at 0x%06" PRIx32 " (%" PRIu32 " KB), state=%s",
                 running->label, running->address, running->size / 1024U,
                 esp_err_to_name(err));
    }
}

/** @brief Confirm firmware validity after full hardware/network bring-up to cancel rollback. */
static void confirm_ota_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        return;
    }

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t mark_err = esp_ota_mark_app_valid_cancel_rollback();
        if (mark_err == ESP_OK) {
            ESP_LOGI(TAG, "OTA self-check passed: firmware marked VALID (rollback cancelled)");
        } else {
            ESP_LOGE(TAG, "Failed to mark app valid: %s", esp_err_to_name(mark_err));
        }
    }
}

/** @brief Run a 64 KB deterministic read/write pattern test against external PSRAM. */
static void run_psram_selftest(void)
{
    uint8_t *buf = heap_caps_malloc(PSRAM_TEST_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "PSRAM self-test: FAIL (malloc %u bytes returned NULL)", PSRAM_TEST_BYTES);
        return;
    }

    for (size_t i = 0; i < PSRAM_TEST_BYTES; i++) {
        buf[i] = (uint8_t)((i * 37U) ^ 0xA5U);
    }

    bool ok = true;
    for (size_t i = 0; i < PSRAM_TEST_BYTES; i++) {
        uint8_t expected = (uint8_t)((i * 37U) ^ 0xA5U);
        if (buf[i] != expected) {
            ESP_LOGE(TAG, "PSRAM self-test mismatch at offset %u: got 0x%02x, expected 0x%02x",
                     (unsigned)i, buf[i], expected);
            ok = false;
            break;
        }
    }

    heap_caps_free(buf);
    ESP_LOGI(TAG, "PSRAM 64 KB read/write test: %s", ok ? "PASS" : "FAIL");
}

/** @brief Log silicon, clock, flash, PSRAM, heap breakdown, and flash partition table. */
static void log_hardware_diagnostics(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);
    ESP_LOGI(TAG, "Chip: model=%d, cores=%d, rev=v%d.%d, features=0x%" PRIx32,
             chip_info.model, chip_info.cores,
             chip_info.revision / 100, chip_info.revision % 100,
             chip_info.features);

    uint32_t cpu_hz = 0;
    if (esp_clk_tree_src_get_freq_hz(SOC_MOD_CLK_CPU, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &cpu_hz) == ESP_OK) {
        ESP_LOGI(TAG, "CPU Frequency: %" PRIu32 " MHz", cpu_hz / 1000000U);
    }

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        ESP_LOGI(TAG, "Flash: %" PRIu32 " MB (%" PRIu32 " bytes)",
                 flash_size / (1024U * 1024U), flash_size);
    } else {
        ESP_LOGE(TAG, "Failed to query embedded flash size");
    }

    bool psram_ok = esp_psram_is_initialized();
    size_t psram_size = psram_ok ? esp_psram_get_size() : 0U;
    if (psram_ok) {
        ESP_LOGI(TAG, "PSRAM: Initialized: YES, %u MB (%u bytes)",
                 (unsigned)(psram_size / (1024U * 1024U)), (unsigned)psram_size);
        run_psram_selftest();
    } else {
        ESP_LOGE(TAG, "PSRAM: Initialized: NO");
    }

    static const struct {
        const char *name;
        uint32_t caps;
    } heap_regions[] = {
        { "Internal", MALLOC_CAP_INTERNAL },
        { "DMA",      MALLOC_CAP_DMA      },
        { "PSRAM",    MALLOC_CAP_SPIRAM   },
    };

    for (size_t i = 0; i < sizeof(heap_regions) / sizeof(heap_regions[0]); i++) {
        size_t total = heap_caps_get_total_size(heap_regions[i].caps);
        size_t free_b = heap_caps_get_free_size(heap_regions[i].caps);
        size_t min_b = heap_caps_get_minimum_free_size(heap_regions[i].caps);
        ESP_LOGI(TAG, "Heap %-8s: free=%7u / total=%7u bytes (min_free=%7u)",
                 heap_regions[i].name, (unsigned)free_b, (unsigned)total, (unsigned)min_b);
    }

    ESP_LOGI(TAG, "Partition table:");
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    while (it != NULL) {
        const esp_partition_t *part = esp_partition_get(it);
        if (part != NULL) {
            ESP_LOGI(TAG, "  %-10s type=0x%02x subtype=0x%02x offset=0x%06" PRIx32 " size=%" PRIu32 " KB",
                     part->label, part->type, part->subtype, part->address, part->size / 1024U);
        }
        it = esp_partition_next(it);
    }
    esp_partition_iterator_release(it);
}

void app_main(void)
{
    ESP_LOGI(TAG, "============================================================");
    ESP_LOGI(TAG, "Desk Media Controller v1.0.0");
    ESP_LOGI(TAG, "IDF Version: %s", esp_get_idf_version());
    ESP_LOGI(TAG, "============================================================");

    ESP_ERROR_CHECK(init_nvs());
    log_ota_boot_state();
    ESP_ERROR_CHECK(bsp_bus_init());

    log_hardware_diagnostics();
    bsp_board_log_pinout();

    ESP_ERROR_CHECK(bsp_display_init());
    ESP_ERROR_CHECK(bsp_touch_init());
    ESP_ERROR_CHECK(touch_calibration_ensure());

    ESP_ERROR_CHECK(ui_lvgl_init());
    ESP_ERROR_CHECK(app_controller_init());
    confirm_ota_valid();

    ESP_LOGI(TAG, "UI running. Entering heartbeat loop.");
    uint32_t beat = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(HEARTBEAT_MS));
        ESP_LOGI(TAG, "Heartbeat #%" PRIu32 " | free_int=%u (min %u) free_psram=%u",
                 ++beat,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}
