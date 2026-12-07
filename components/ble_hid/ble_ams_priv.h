#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "host/ble_gap.h"
#include "ble_hid.h"

typedef void (*ble_ams_post_fn_t)(uint8_t cmd_kind);

enum {
    BLE_AMS_POST_EA_NEXT = 0,
    BLE_AMS_POST_TICK    = 1,
};

esp_err_t ble_ams_init(ble_ams_post_fn_t post_fn);
void ble_ams_register_callbacks(ble_ams_update_cb_t on_update, ble_ams_link_cb_t on_link, void *ctx);
bool ble_ams_is_active(void);
void ble_ams_start(uint16_t conn_handle);
void ble_ams_on_notify_rx(const struct ble_gap_event *event);
void ble_ams_on_disconnect(void);
void ble_ams_process_ea_next(void);
void ble_ams_process_tick(void);
