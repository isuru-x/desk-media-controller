#include "app_controller.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "ble_hid.h"
#include "media_sync.h"
#include "ui_lvgl.h"
#include "wifi_ota.h"

static const char *TAG = "app_ctrl";

static bool s_ble_connected;
static bool s_ble_pairing;
static uint8_t s_active_ble_slot;
static char s_active_slot_name[BLE_HID_SLOT_NAME_LEN];
static wifi_ota_state_t s_wifi_state = WIFI_OTA_STATE_OFF;
static bool s_wifi_hunting;
static char s_wifi_ip[24];
static bool s_wifi_synced;
static bool s_ams_synced;
static int8_t s_last_vol = -1;

static bool is_any_synced(void)
{
    return s_wifi_synced || s_ams_synced;
}

static void refresh_neutral_ui(void)
{
    if (is_any_synced()) {
        return;
    }

    ui_set_sync_mode(false);

    char status[48];
    if (s_wifi_state == WIFI_OTA_STATE_SETUP_AP) {
        snprintf(status, sizeof(status), "Setup Wi-Fi: 192.168.4.1");
    } else if (s_wifi_hunting) {
        snprintf(status, sizeof(status), "Searching Wi-Fi...");
    } else if (s_wifi_state == WIFI_OTA_STATE_CONNECTING) {
        snprintf(status, sizeof(status), "Reconnecting Wi-Fi...");
    } else if (s_wifi_state == WIFI_OTA_STATE_CONNECTED && s_wifi_ip[0] != '\0') {
        snprintf(status, sizeof(status), "IP: %s", s_wifi_ip);
    } else if (s_ble_connected) {
        if (s_active_slot_name[0] != '\0') {
            snprintf(status, sizeof(status), "BLE: %s", s_active_slot_name);
        } else {
            snprintf(status, sizeof(status), "BLE Connected");
        }
    } else if (s_ble_pairing) {
        snprintf(status, sizeof(status), "Pairing: " CONFIG_DMC_BLE_DEVICE_NAME);
    } else if (s_active_slot_name[0] != '\0') {
        snprintf(status, sizeof(status), "Searching: %s", s_active_slot_name);
    } else {
        snprintf(status, sizeof(status), "BLE: " CONFIG_DMC_BLE_DEVICE_NAME);
    }
    ui_set_status_text(status);

    if (!s_ble_connected) {
        if (s_ble_pairing) {
            ui_set_track("Pairing Mode", "BLE: " CONFIG_DMC_BLE_DEVICE_NAME, UI_SOURCE_NONE);
        } else if (s_active_slot_name[0] != '\0') {
            char sub[40];
            snprintf(sub, sizeof(sub), "Waiting: %s", s_active_slot_name);
            ui_set_track("BLE Searching...", sub, UI_SOURCE_NONE);
        } else {
            ui_set_track("Ready to pair", "BLE: " CONFIG_DMC_BLE_DEVICE_NAME, UI_SOURCE_NONE);
        }
    } else if (s_wifi_state == WIFI_OTA_STATE_CONNECTED) {
        ui_set_track("BLE Media Remote", "Waiting for PC sync", UI_SOURCE_NONE);
    } else {
        ui_set_track("BLE Media Remote",
                     s_active_slot_name[0] != '\0' ? s_active_slot_name : "Connected to host",
                     UI_SOURCE_NONE);
    }
}

static void on_ble_slots_update(const ble_hid_status_t *st, void *ctx)
{
    (void)ctx;
    if (st == NULL) {
        return;
    }

    ui_ble_slot_t ui_slots[UI_MAX_BLE_SLOTS];
    memset(ui_slots, 0, sizeof(ui_slots));
    for (size_t i = 0; i < BLE_HID_MAX_SLOTS && i < UI_MAX_BLE_SLOTS; i++) {
        ui_slots[i].slot_id = st->slots[i].slot_id;
        ui_slots[i].occupied = st->slots[i].occupied;
        ui_slots[i].is_active = st->slots[i].is_active;
        ui_slots[i].is_connected = st->slots[i].is_connected;
        strlcpy(ui_slots[i].name, st->slots[i].name, sizeof(ui_slots[i].name));
    }

    ui_set_ble_devices(ui_slots,
                       BLE_HID_MAX_SLOTS,
                       (st->state == BLE_HID_STATE_PAIRING),
                       st->pairing_remaining_s);

    if (ui_lock(UINT32_MAX)) {
        s_ble_pairing = (st->state == BLE_HID_STATE_PAIRING);
        if (st->active_slot < BLE_HID_MAX_SLOTS && st->slots[st->active_slot].occupied) {
            strlcpy(s_active_slot_name, st->slots[st->active_slot].name, sizeof(s_active_slot_name));
        } else {
            s_active_slot_name[0] = '\0';
        }
        if (!is_any_synced()) {
            refresh_neutral_ui();
        }
        ui_unlock();
    }
}

static void on_ble_state(ble_hid_state_t state, void *ctx)
{
    (void)ctx;
    bool need_force_drop = false;
    bool notify_ble_conn = false;
    bool notify_ble_disc = false;
    uint8_t active_slot = 0;

    ble_hid_status_t bst;
    ble_hid_get_status(&bst);
    active_slot = bst.active_slot;

    if (!ui_lock(UINT32_MAX)) {
        return;
    }

    bool slot_changed = (active_slot != s_active_ble_slot);
    s_active_ble_slot = active_slot;

    if (bst.active_slot < BLE_HID_MAX_SLOTS && bst.slots[bst.active_slot].occupied) {
        strlcpy(s_active_slot_name, bst.slots[bst.active_slot].name, sizeof(s_active_slot_name));
    } else {
        s_active_slot_name[0] = '\0';
    }

    if (state == BLE_HID_STATE_CONNECTED) {
        s_ble_connected = true;
        s_ble_pairing = false;
        notify_ble_conn = true;
        if (slot_changed && s_wifi_synced) {
            need_force_drop = true;
        }
        ui_set_ble_state(UI_LINK_CONNECTED);
        ui_show_ble_page(false);
        if (!is_any_synced()) {
            refresh_neutral_ui();
        }
        if (s_active_slot_name[0] != '\0') {
            char msg[36];
            snprintf(msg, sizeof(msg), "BLE: %s", s_active_slot_name);
            ui_show_toast(msg);
        } else {
            ui_show_toast("BLE Connected");
        }
    } else {
        bool was_ble = s_ble_connected;
        s_ble_connected = false;
        s_ble_pairing = (state == BLE_HID_STATE_PAIRING);
        notify_ble_disc = was_ble;
        ui_link_state_t badge = UI_LINK_OFF;
        if (state == BLE_HID_STATE_ADVERTISING || state == BLE_HID_STATE_PAIRING) {
            badge = UI_LINK_PENDING;
        }
        ui_set_ble_state(badge);
        if (!is_any_synced()) {
            ui_set_progress(0, 0);
            refresh_neutral_ui();
        } else if (s_wifi_synced && s_wifi_state != WIFI_OTA_STATE_CONNECTED) {
            need_force_drop = true;
        }
        if (was_ble) {
            ui_show_toast("BLE Disconnected");
        }
    }

    ui_unlock();

    if (need_force_drop && media_sync_is_active()) {
        media_sync_force_disconnect(notify_ble_conn ? "BLE host changed" : "BLE+Wi-Fi offline");
    }
    if (notify_ble_conn) {
        wifi_ota_on_ble_connected(active_slot);
    } else if (notify_ble_disc) {
        wifi_ota_on_ble_disconnected();
    }
}

static void on_ui_ble_cmd(ui_ble_cmd_t cmd, uint8_t slot_id, void *ctx)
{
    (void)ctx;

    ble_hid_status_t st;
    ble_hid_get_status(&st);

    switch (cmd) {
    case UI_BLE_CMD_SELECT:
        if (slot_id < BLE_HID_MAX_SLOTS && st.slots[slot_id].is_connected) {
            ui_show_toast("Already connected");
            ui_show_ble_page(false);
            return;
        }
        if (media_sync_is_active()) {
            media_sync_force_disconnect("Switching BLE host");
        }
        if (ble_hid_select_slot(slot_id) == ESP_OK) {
            ui_show_toast("Switching host...");
        }
        return;

    case UI_BLE_CMD_PAIR_START:
        if (media_sync_is_active()) {
            media_sync_force_disconnect("Pairing new BLE host");
        }
        if (ble_hid_start_pairing() == ESP_ERR_NO_MEM) {
            ui_show_toast("4/4 slots full - remove one");
        } else {
            ui_show_toast("Pairing mode (60s)");
        }
        return;

    case UI_BLE_CMD_PAIR_CANCEL:
        if (ble_hid_cancel_pairing() == ESP_OK) {
            ui_show_toast("Pairing cancelled");
        }
        return;

    case UI_BLE_CMD_FORGET:
        if (slot_id < BLE_HID_MAX_SLOTS && st.slots[slot_id].is_connected && media_sync_is_active()) {
            media_sync_force_disconnect("Forgot BLE host");
        }
        if (ble_hid_forget_slot(slot_id) == ESP_OK) {
            ui_show_toast("Device removed");
        }
        return;
    }
}

static void on_wifi_profiles_update(const wifi_ota_status_t *st, void *ctx)
{
    (void)ctx;
    if (st == NULL) {
        return;
    }

    ui_wifi_profile_t ui_profs[UI_MAX_WIFI_PROFILES];
    memset(ui_profs, 0, sizeof(ui_profs));
    for (size_t i = 0; i < WIFI_OTA_MAX_PROFILES && i < UI_MAX_WIFI_PROFILES; i++) {
        ui_profs[i].profile_id = st->profiles[i].profile_id;
        ui_profs[i].occupied = st->profiles[i].occupied;
        ui_profs[i].is_active = st->profiles[i].is_active;
        ui_profs[i].is_connected = st->profiles[i].is_connected;
        strlcpy(ui_profs[i].ssid, st->profiles[i].ssid, sizeof(ui_profs[i].ssid));
    }

    ui_set_wifi_profiles(ui_profs,
                         WIFI_OTA_MAX_PROFILES,
                         (st->state == WIFI_OTA_STATE_SETUP_AP),
                         (st->scanning || st->hunting),
                         st->ip_str);

    if (ui_lock(UINT32_MAX)) {
        s_wifi_hunting = (st->scanning || st->hunting);
        if (!is_any_synced()) {
            refresh_neutral_ui();
        }
        ui_unlock();
    }
}

static void on_ui_wifi_cmd(ui_wifi_cmd_t cmd, uint8_t profile_id, void *ctx)
{
    (void)ctx;

    wifi_ota_status_t st;
    wifi_ota_get_status(&st);

    switch (cmd) {
    case UI_WIFI_CMD_SELECT:
        if (profile_id < WIFI_OTA_MAX_PROFILES && st.profiles[profile_id].is_connected) {
            ui_show_toast("Already connected");
            ui_show_wifi_page(false);
            return;
        }
        if (media_sync_is_active()) {
            media_sync_force_disconnect("Switching Wi-Fi");
        }
        if (wifi_ota_select_profile(profile_id) == ESP_OK) {
            ui_show_toast("Switching Wi-Fi...");
        }
        return;

    case UI_WIFI_CMD_FORGET:
        if (profile_id < WIFI_OTA_MAX_PROFILES && st.profiles[profile_id].is_connected && media_sync_is_active()) {
            media_sync_force_disconnect("Forgot Wi-Fi");
        }
        if (wifi_ota_delete_profile(profile_id) == ESP_OK) {
            ui_show_toast("Wi-Fi removed");
        }
        return;

    case UI_WIFI_CMD_SETUP_AP:
        if (media_sync_is_active()) {
            media_sync_force_disconnect("Entering Setup AP");
        }
        if (wifi_ota_enter_setup_ap() == ESP_OK) {
            ui_show_toast("Setup AP: 192.168.4.1");
        }
        return;

    case UI_WIFI_CMD_EXIT_AP:
        if (wifi_ota_exit_setup_ap() == ESP_ERR_NOT_FOUND) {
            ui_show_toast("No saved Wi-Fi");
        } else {
            ui_show_toast("Exiting Setup AP...");
        }
        return;
    }
}

static void on_wifi_state(wifi_ota_state_t state, const char *ip_str, void *ctx)
{
    (void)ctx;
    if (!ui_lock(UINT32_MAX)) {
        return;
    }

    s_wifi_state = state;
    if (ip_str != NULL) {
        strlcpy(s_wifi_ip, ip_str, sizeof(s_wifi_ip));
    } else if (state != WIFI_OTA_STATE_CONNECTED) {
        s_wifi_ip[0] = '\0';
    }

    ui_link_state_t badge = UI_LINK_OFF;
    if (state == WIFI_OTA_STATE_CONNECTED) {
        badge = UI_LINK_CONNECTED;
    } else if (state == WIFI_OTA_STATE_CONNECTING || state == WIFI_OTA_STATE_SETUP_AP) {
        badge = UI_LINK_PENDING;
    }
    ui_set_wifi_state(badge);

    if (!is_any_synced()) {
        refresh_neutral_ui();
    }
    ui_unlock();

    if (state != WIFI_OTA_STATE_CONNECTED && media_sync_is_active()) {
        media_sync_force_disconnect("Wi-Fi disconnected");
    }
}

static ui_source_t map_source(media_sync_source_t src)
{
    if (src == MEDIA_SYNC_SRC_SPOTIFY) {
        return UI_SOURCE_SPOTIFY;
    }
    if (src == MEDIA_SYNC_SRC_YOUTUBE_MUSIC) {
        return UI_SOURCE_YOUTUBE_MUSIC;
    }
    return UI_SOURCE_NONE;
}

static ui_source_t map_ams_source(ble_ams_source_t src)
{
    if (src == BLE_AMS_SRC_SPOTIFY) {
        return UI_SOURCE_SPOTIFY;
    }
    if (src == BLE_AMS_SRC_YOUTUBE_MUSIC) {
        return UI_SOURCE_YOUTUBE_MUSIC;
    }
    return UI_SOURCE_NONE;
}

static void on_ams_link(bool active, void *ctx)
{
    (void)ctx;
    if (!ui_lock(UINT32_MAX)) {
        return;
    }

    s_ams_synced = active;
    if (s_wifi_synced) {
        ui_unlock();
        return;
    }

    s_last_vol = -1;
    if (active) {
        ui_set_sync_mode(true);
        ui_set_artwork_rgb565(NULL, 0);
        ui_set_progress(0, 0);
        ui_show_toast("iOS Media Synced");
    } else {
        ui_set_volume(-1, false);
        ui_set_artwork_rgb565(NULL, 0);
        ui_set_progress(0, 0);
        ui_set_playing(false);
        ui_set_muted(false);
        refresh_neutral_ui();
    }

    ui_unlock();
}

static void on_ams_update(const ble_ams_state_t *st, uint32_t changed, void *ctx)
{
    (void)ctx;
    if (st == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }

    if (!s_ams_synced || s_wifi_synced) {
        ui_unlock();
        return;
    }

    if ((changed & BLE_AMS_F_TRACK) != 0U) {
        ui_set_track(st->title, st->artist, map_ams_source(st->source));
    }
    if ((changed & BLE_AMS_F_PLAYING) != 0U) {
        ui_set_playing(st->playing);
    }
    if ((changed & BLE_AMS_F_MUTED) != 0U) {
        ui_set_muted(st->muted);
    }
    if ((changed & BLE_AMS_F_PROGRESS) != 0U) {
        ui_set_progress(st->position_s, st->duration_s);
    }
    if ((changed & BLE_AMS_F_VOLUME) != 0U && st->volume_pct >= 0) {
        bool show_toast = (s_last_vol >= 0 && st->volume_pct != s_last_vol);
        s_last_vol = st->volume_pct;
        ui_set_volume(st->volume_pct, show_toast);
    }

    ui_unlock();
}

static void on_media_link(bool active, void *ctx)
{
    (void)ctx;
    bool ble_ok = false;
    uint8_t slot = 0;

    if (!ui_lock(UINT32_MAX)) {
        return;
    }

    s_wifi_synced = active;
    ble_ok = s_ble_connected;
    slot = s_active_ble_slot;

    if (active) {
        ui_set_sync_mode(true);
        ui_show_toast("Host Synced");
    } else if (!s_ams_synced) {
        s_last_vol = -1;
        ui_set_volume(-1, false);
        ui_set_artwork_rgb565(NULL, 0);
        ui_set_progress(0, 0);
        ui_set_playing(false);
        ui_set_muted(false);
        refresh_neutral_ui();
        if (s_ble_connected) {
            ui_show_toast("Wi-Fi Sync Lost");
        }
    }

    ui_unlock();

    if (active) {
        if (ble_ok) {
            wifi_ota_on_host_synced(slot);
        }
    } else {
        wifi_ota_on_sync_lost(slot, ble_ok);
    }
}

static void on_media_update(const media_sync_state_t *st, uint32_t changed, void *ctx)
{
    (void)ctx;
    if (st == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }

    if ((changed & MEDIA_SYNC_F_TRACK) != 0U) {
        ui_set_track(st->title, st->artist, map_source(st->source));
    }
    if ((changed & MEDIA_SYNC_F_PLAYING) != 0U) {
        ui_set_playing(st->playing);
    }
    if ((changed & MEDIA_SYNC_F_MUTED) != 0U) {
        ui_set_muted(st->muted);
    }
    if ((changed & MEDIA_SYNC_F_PROGRESS) != 0U) {
        ui_set_progress(st->position_s, st->duration_s);
    }
    if ((changed & MEDIA_SYNC_F_VOLUME) != 0U && st->volume_pct >= 0) {
        bool show_toast = (s_last_vol >= 0 && st->volume_pct != s_last_vol);
        s_last_vol = st->volume_pct;
        ui_set_volume(st->volume_pct, show_toast);
    }

    ui_unlock();

    if ((changed & MEDIA_SYNC_F_HOST) != 0U && st->host_name[0] != '\0' && ble_hid_is_connected()) {
        ble_hid_set_active_slot_name(st->host_name);
    }
}

static void on_media_art(const uint8_t *rgb565, size_t len, void *ctx)
{
    (void)ctx;
    ui_set_artwork_rgb565(rgb565, len);
}

static void on_ui_action(ui_action_t action, void *ctx)
{
    (void)ctx;
    bool ble_ok = ble_hid_is_connected();
    if (!ble_ok) {
        ui_show_toast(is_any_synced() ? "BLE Disconnected" : "Pair BLE first");
        return;
    }

    static const struct {
        ui_action_t action;
        ble_hid_key_t key;
        const char *name;
        const char *neutral_toast;
    } action_map[] = {
        { UI_ACTION_PLAY_PAUSE, BLE_HID_KEY_PLAY_PAUSE, "play_pause", "Play / Pause" },
        { UI_ACTION_NEXT,       BLE_HID_KEY_NEXT_TRACK, "next",       "Next"         },
        { UI_ACTION_PREV,       BLE_HID_KEY_PREV_TRACK, "prev",       "Previous"     },
        { UI_ACTION_VOL_UP,     BLE_HID_KEY_VOL_UP,     "vol_up",     "Volume +"     },
        { UI_ACTION_VOL_DOWN,   BLE_HID_KEY_VOL_DOWN,   "vol_down",   "Volume -"     },
        { UI_ACTION_MUTE,       BLE_HID_KEY_MUTE,       "mute",       "Mute"         },
    };

    for (size_t i = 0; i < sizeof(action_map) / sizeof(action_map[0]); i++) {
        if (action_map[i].action != action) {
            continue;
        }
        if (ble_ok) {
            esp_err_t err = ble_hid_send_key(action_map[i].key);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to queue HID key 0x%02x: %s",
                         (unsigned)action_map[i].key, esp_err_to_name(err));
            }
        }
        if (s_wifi_synced) {
            media_sync_notify_action(action_map[i].name);
        }
        if (is_any_synced()) {
            if (action == UI_ACTION_NEXT || action == UI_ACTION_PREV ||
                ((action == UI_ACTION_VOL_UP || action == UI_ACTION_VOL_DOWN) && ui_get_volume() < 0)) {
                ui_show_toast(action_map[i].neutral_toast);
            }
        } else {
            ui_show_toast(action_map[i].neutral_toast);
        }
        return;
    }
}

esp_err_t app_controller_init(void)
{
    ui_register_action_cb(on_ui_action, NULL);
    ui_register_ble_cmd_cb(on_ui_ble_cmd, NULL);
    ui_register_wifi_cmd_cb(on_ui_wifi_cmd, NULL);
    ble_hid_register_state_cb(on_ble_state, NULL);
    ble_hid_register_slots_cb(on_ble_slots_update, NULL);
    ble_hid_register_ams_callbacks(on_ams_update, on_ams_link, NULL);
    wifi_ota_register_state_cb(on_wifi_state, NULL);
    wifi_ota_register_profiles_cb(on_wifi_profiles_update, NULL);
    media_sync_register_callbacks(on_media_update, on_media_art, on_media_link, NULL);

    ui_set_sync_mode(false);
    ui_set_wifi_state(UI_LINK_OFF);
    refresh_neutral_ui();

    ESP_RETURN_ON_ERROR(ble_hid_init(), TAG, "ble_hid_init");
    ESP_RETURN_ON_ERROR(wifi_ota_init(), TAG, "wifi_ota_init");
    ESP_RETURN_ON_ERROR(media_sync_init(wifi_ota_get_httpd()), TAG, "media_sync_init");

    ESP_LOGI(TAG, "Controller initialized (4-Slot BLE HID + Wi-Fi OTA + Media Sync)");
    return ESP_OK;
}
