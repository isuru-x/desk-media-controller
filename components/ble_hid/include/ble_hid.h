#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_HID_MAX_SLOTS     4U
#define BLE_HID_SLOT_NAME_LEN 24U

/** @brief Consumer Control HID media keys mapped to single-bit Input Report bits. */
typedef enum {
    BLE_HID_KEY_PLAY_PAUSE = (1U << 0), /**< Consumer Usage 0xCD (Play/Pause) */
    BLE_HID_KEY_NEXT_TRACK = (1U << 1), /**< Consumer Usage 0xB5 (Scan Next Track) */
    BLE_HID_KEY_PREV_TRACK = (1U << 2), /**< Consumer Usage 0xB6 (Scan Previous Track) */
    BLE_HID_KEY_VOL_UP     = (1U << 3), /**< Consumer Usage 0xE9 (Volume Increment) */
    BLE_HID_KEY_VOL_DOWN   = (1U << 4), /**< Consumer Usage 0xEA (Volume Decrement) */
    BLE_HID_KEY_MUTE       = (1U << 5), /**< Consumer Usage 0xE2 (Mute) */
} ble_hid_key_t;

/** @brief BLE HID link lifecycle state. */
typedef enum {
    BLE_HID_STATE_OFF = 0,     /**< Stack not initialized or stopped */
    BLE_HID_STATE_ADVERTISING, /**< Advertising for active bonded slot */
    BLE_HID_STATE_PAIRING,     /**< Advertising in open 60 s Pairing Mode */
    BLE_HID_STATE_CONNECTED,   /**< Connected to a host */
} ble_hid_state_t;

/** @brief Snapshot of one bonded-host slot. */
typedef struct {
    uint8_t slot_id;
    bool    occupied;
    bool    is_active;
    bool    is_connected;
    char    name[BLE_HID_SLOT_NAME_LEN];
} ble_hid_slot_info_t;

/** @brief Full BLE multi-host status snapshot. */
typedef struct {
    ble_hid_state_t     state;
    uint8_t             active_slot;
    uint8_t             pairing_remaining_s;
    ble_hid_slot_info_t slots[BLE_HID_MAX_SLOTS];
} ble_hid_status_t;

/** @name Apple Media Service (AMS) partial update flags */
/** @{ */
#define BLE_AMS_F_TRACK    (1U << 0)
#define BLE_AMS_F_PLAYING  (1U << 1)
#define BLE_AMS_F_PROGRESS (1U << 2)
#define BLE_AMS_F_VOLUME   (1U << 3)
#define BLE_AMS_F_MUTED    (1U << 4)
/** @} */

/** @brief Active iOS media app classified from AMS Player Name. */
typedef enum {
    BLE_AMS_SRC_NONE = 0,
    BLE_AMS_SRC_SPOTIFY,
    BLE_AMS_SRC_YOUTUBE_MUSIC,
} ble_ams_source_t;

/** @brief Snapshot of live iOS media state received over Apple Media Service (AMS). */
typedef struct {
    char             title[96];
    char             artist[96];
    char             player_name[32];
    ble_ams_source_t source;
    bool             playing;
    bool             muted;
    uint32_t         position_s;
    uint32_t         duration_s;
    int8_t           volume_pct; /**< 0..100 when reported by iOS, or -1 if unknown */
} ble_ams_state_t;

/** @brief Callback invoked on BLE link state transitions. */
typedef void (*ble_hid_state_cb_t)(ble_hid_state_t state, void *ctx);

/** @brief Callback invoked whenever slot occupancy, names, active target, or countdown changes. */
typedef void (*ble_hid_slots_cb_t)(const ble_hid_status_t *status, void *ctx);

/** @brief Callback invoked when AMS metadata, playback state, progress, or volume updates. */
typedef void (*ble_ams_update_cb_t)(const ble_ams_state_t *state, uint32_t changed_mask, void *ctx);

/** @brief Callback invoked when Apple Media Service sync becomes active or inactive. */
typedef void (*ble_ams_link_cb_t)(bool active, void *ctx);

/**
 * @brief Initialize NimBLE stack, HOGP GATT services, 4-slot NVS persistence, and workers.
 *
 * Advertises on the most recently used bonded slot's Static Random MAC, or enters Pairing Mode
 * on Slot 0 if no bonded hosts exist yet. Idempotent.
 */
esp_err_t ble_hid_init(void);

/** @brief Register a callback for BLE connection state updates (NULL clears it). */
void ble_hid_register_state_cb(ble_hid_state_cb_t cb, void *ctx);

/** @brief Register a callback for BLE device slot/pairing status updates (NULL clears it). */
void ble_hid_register_slots_cb(ble_hid_slots_cb_t cb, void *ctx);

/** @brief Register callbacks for Apple Media Service (iOS) live media updates and link state. */
void ble_hid_register_ams_callbacks(ble_ams_update_cb_t on_update, ble_ams_link_cb_t on_link, void *ctx);

/** @brief True while Apple Media Service (iOS) notifications are actively subscribed. */
bool ble_hid_ams_is_active(void);

/** @brief True while a BLE host is connected. */
bool ble_hid_is_connected(void);

/** @brief Copy thread-safe snapshot of BLE state and all 4 host slots. */
void ble_hid_get_status(ble_hid_status_t *out);

/**
 * @brief Queue a Consumer Control key press + release sequence.
 *
 * Non-blocking; safe to invoke from UI callbacks or other tasks.
 */
esp_err_t ble_hid_send_key(ble_hid_key_t key);

/** @brief Switch active target to bonded `slot_id` (disconnects current host if needed; non-blocking). */
esp_err_t ble_hid_select_slot(uint8_t slot_id);

/** @brief Enter 60 s open Pairing Mode on the first free slot (`ESP_ERR_NO_MEM` if all 4 full). */
esp_err_t ble_hid_start_pairing(void);

/** @brief Cancel active Pairing Mode and return to advertising the last active bonded slot. */
esp_err_t ble_hid_cancel_pairing(void);

/** @brief Remove bond and clear `slot_id`, rotating its Static Random MAC (non-blocking). */
esp_err_t ble_hid_forget_slot(uint8_t slot_id);

/** @brief Update the display name of the currently connected slot (e.g., companion hostname). */
void ble_hid_set_active_slot_name(const char *name);

/** @brief Erase all persisted BLE pairing bonds and slots from NVS, entering Pairing Mode. */
esp_err_t ble_hid_clear_bonds(void);

#ifdef __cplusplus
}
#endif
