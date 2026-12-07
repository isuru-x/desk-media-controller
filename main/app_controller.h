#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Wire UI controls to BLE HID media keys and update UI badges on BLE events.
 *
 * Initializes BLE HID after registering UI/BLE callbacks so initial advertising
 * state is reflected immediately on screen.
 */
esp_err_t app_controller_init(void);

#ifdef __cplusplus
}
#endif
