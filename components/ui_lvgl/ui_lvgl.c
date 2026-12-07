#include "ui_lvgl.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "misc/cache/instance/lv_image_cache.h"

#include "bsp_board.h"
#include "bsp_display.h"
#include "bsp_touch.h"

static const char *TAG = "ui_lvgl";

/* ---- Tunables -------------------------------------------------------------------------- */
#define UI_BUF_LINES        40          /* partial render buffer height; 320*40*2 = 25.6 KB each */
#define UI_TASK_STACK       8192
#define UI_TASK_PRIO        4
#define UI_TASK_CORE        1           /* BLE/Wi-Fi stacks are pinned to core 0 */
#define UI_TOAST_MS         900
#define TOUCH_PRESS_HITS    2           /* consecutive "pressed" reads before reporting press */
#define TOUCH_RELEASE_MISS  2           /* consecutive "not pressed" reads before reporting release */

/* ---- Palette --------------------------------------------------------------------------- */
#define COL_BG        lv_color_hex(0x0F1218)
#define COL_BAR       lv_color_hex(0x0A0D12)
#define COL_CARD      lv_color_hex(0x1A2030)
#define COL_TRACK     lv_color_hex(0x2A3142)
#define COL_BTN       lv_color_hex(0x232B3D)
#define COL_TEXT      lv_color_hex(0xF2F4F8)
#define COL_SUBTEXT   lv_color_hex(0x8B94A7)
#define COL_OFF       lv_color_hex(0x5B6372)
#define COL_PENDING   lv_color_hex(0xF5A524)
#define COL_BLE_ON    lv_color_hex(0x3D8BFF)
#define COL_WIFI_ON   lv_color_hex(0x22C55E)
#define COL_ACCENT    lv_color_hex(0x3D8BFF)
#define COL_SPOTIFY   lv_color_hex(0x1DB954)
#define COL_YTMUSIC       lv_color_hex(0xFF2D55)
#define COL_MUTED         lv_color_hex(0xEF4444)
#define COL_MUTED_PRESSED lv_color_hex(0xB91C1C)

/* ---- State ----------------------------------------------------------------------------- */
static SemaphoreHandle_t s_lock;
static lv_display_t *s_disp;
static lv_indev_t *s_indev;
static bool s_inited;

static ui_action_cb_t s_action_cb;
static void *s_action_ctx;
static ui_ble_cmd_cb_t s_ble_cmd_cb;
static void *s_ble_cmd_ctx;
static ui_wifi_cmd_cb_t s_wifi_cmd_cb;
static void *s_wifi_cmd_ctx;

typedef struct {
    lv_obj_t *btn;
    lv_obj_t *name;
    lv_obj_t *state;
    lv_obj_t *del;
    lv_obj_t *del_lbl;
    uint8_t   item_id;
} ui_overlay_row_t;

/* Page 1 Widgets */
static lv_obj_t *s_ble_btn, *s_ble_lbl, *s_src_lbl, *s_wifi_btn, *s_wifi_lbl;
static lv_obj_t *s_art, *s_art_note, *s_art_img, *s_title, *s_artist, *s_state_lbl;
static lv_obj_t *s_bar, *s_time_elapsed, *s_time_total;
static lv_obj_t *s_btn_play, *s_play_lbl, *s_btn_mute;
static lv_obj_t *s_toast;
static lv_timer_t *s_toast_timer;

/* Page 2 (Bluetooth Devices Overlay) Widgets */
static lv_obj_t *s_page_ble;
static lv_obj_t *s_ble_page_title, *s_btn_pair, *s_pair_lbl, *s_ble_empty_lbl, *s_ble_hint;
static ui_overlay_row_t s_ble_rows[UI_MAX_BLE_SLOTS];

static ui_ble_slot_t s_ble_slots[UI_MAX_BLE_SLOTS];
static size_t        s_ble_slot_count;
static bool          s_ble_pairing_mode;
static uint8_t       s_ble_pair_rem_s;
static int           s_forget_arm_slot = -1;
static lv_timer_t   *s_forget_timer;

/* Page 3 (Wi-Fi Networks Overlay) Widgets */
static lv_obj_t *s_page_wifi;
static lv_obj_t *s_wifi_page_title, *s_btn_wifi_ap, *s_wifi_ap_lbl, *s_wifi_empty_lbl, *s_wifi_hint;
static ui_overlay_row_t s_wifi_rows[UI_MAX_WIFI_PROFILES];

static ui_wifi_profile_t s_wifi_profiles[UI_MAX_WIFI_PROFILES];
static size_t            s_wifi_profile_count;
static bool              s_wifi_ap_mode;
static bool              s_wifi_scanning;
static char              s_wifi_ip[24];
static int               s_wifi_forget_arm_id = -1;
static lv_timer_t       *s_wifi_forget_timer;

/* Album art descriptor + PSRAM pixel buffer */
static uint8_t *s_art_buf;
static lv_image_dsc_t s_art_dsc;

/* Model mirror (so partial updates can recompose text) */
static bool s_synced;
static bool s_playing;
static bool s_muted;
static int8_t s_volume_pct = -1;
static char s_neutral_status[48] = "Waiting for host";
static lv_color_t s_accent;

/* ---- Locking --------------------------------------------------------------------------- */
bool ui_lock(uint32_t timeout_ms)
{
    if (s_lock == NULL) {
        return false;
    }
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_lock, ticks) == pdTRUE;
}

void ui_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGiveRecursive(s_lock);
    }
}

/* ---- LVGL port: tick, display flush, touch input ---------------------------------------- */
static uint32_t tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* LVGL gives inclusive coordinates; bsp_display wants an exclusive end. The i80 driver copies the
 * pixels into its internal DMA buffer during the call, so the PSRAM render buffer is safe to use
 * and can be reused as soon as bsp_display_draw_bitmap() returns. */
static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_err_t err = bsp_display_draw_bitmap(area->x1, area->y1, area->x2 + 1, area->y2 + 1,
                                            (const uint16_t *)px_map);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flush failed: %s", esp_err_to_name(err));
    }
    lv_display_flush_ready(disp);
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    static int16_t last_x, last_y;
    static bool pressed;
    static int hits;
    static int miss;

    bsp_touch_point_t pt;
    if (bsp_touch_read(&pt) == ESP_OK && pt.pressed) {
        miss = 0;
        if (!pressed) {
            if (++hits >= TOUCH_PRESS_HITS) {
                pressed = true;
                last_x = pt.x;
                last_y = pt.y;
                ESP_LOGD(TAG, "touch down: (%d,%d) raw=(%d,%d) z=%u",
                         pt.x, pt.y, pt.raw_x, pt.raw_y, pt.z);
            }
        } else {
            last_x = pt.x;
            last_y = pt.y;
        }
    } else {
        hits = 0;
        if (pressed && ++miss < TOUCH_RELEASE_MISS) {
            /* ride out a single noisy sample so taps do not turn into double-releases */
        } else {
            pressed = false;
            miss = 0;
        }
    }

    data->point.x = last_x;
    data->point.y = last_y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void ui_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t next_ms = 10;
        if (ui_lock(UINT32_MAX)) {
            next_ms = lv_timer_handler();
            ui_unlock();
        }
        if (next_ms < 5) {
            next_ms = 5;
        } else if (next_ms > 30) {
            next_ms = 30;
        }
        vTaskDelay(pdMS_TO_TICKS(next_ms));
    }
}

/* ---- UI construction -------------------------------------------------------------------- */
static void style_plain(lv_obj_t *o)
{
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

static void btn_event_cb(lv_event_t *e)
{
    ui_action_t action = (ui_action_t)(uintptr_t)lv_event_get_user_data(e);
    ESP_LOGI(TAG, "action %d", (int)action);
    if (s_action_cb != NULL) {
        s_action_cb(action, s_action_ctx);
    }
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, const lv_font_t *font,
                             int x, int y, int w, int h, ui_action_t action, lv_obj_t **out_label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_bg_color(b, COL_BTN, 0);
    lv_obj_set_style_bg_color(b, COL_TRACK, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_add_event_cb(b, btn_event_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)action);

    lv_obj_t *l = make_label(b, text, font, COL_TEXT);
    lv_obj_center(l);
    if (out_label != NULL) {
        *out_label = l;
    }
    return b;
}

static void toast_timer_cb(lv_timer_t *t)
{
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(t);
}

static void refresh_ble_page(void);
static void refresh_wifi_page(void);

static void disarm_forget(void)
{
    s_forget_arm_slot = -1;
    if (s_forget_timer != NULL) {
        lv_timer_pause(s_forget_timer);
    }
}

static void disarm_wifi_forget(void)
{
    s_wifi_forget_arm_id = -1;
    if (s_wifi_forget_timer != NULL) {
        lv_timer_pause(s_wifi_forget_timer);
    }
}

static void forget_timer_cb(lv_timer_t *t)
{
    (void)t;
    disarm_forget();
    refresh_ble_page();
}

static void wifi_forget_timer_cb(lv_timer_t *t)
{
    (void)t;
    disarm_wifi_forget();
    refresh_wifi_page();
}

static void ble_open_cb(lv_event_t *e)
{
    (void)e;
    ui_show_ble_page(true);
}

static void ble_back_cb(lv_event_t *e)
{
    (void)e;
    disarm_forget();
    ui_show_ble_page(false);
}

static void wifi_open_cb(lv_event_t *e)
{
    (void)e;
    ui_show_wifi_page(true);
}

static void wifi_back_cb(lv_event_t *e)
{
    (void)e;
    disarm_wifi_forget();
    ui_show_wifi_page(false);
}

static void ble_pair_btn_cb(lv_event_t *e)
{
    (void)e;
    disarm_forget();
    refresh_ble_page();
    if (s_ble_cmd_cb != NULL) {
        ui_ble_cmd_t cmd = s_ble_pairing_mode ? UI_BLE_CMD_PAIR_CANCEL : UI_BLE_CMD_PAIR_START;
        s_ble_cmd_cb(cmd, 0, s_ble_cmd_ctx);
    }
}

static void wifi_ap_btn_cb(lv_event_t *e)
{
    (void)e;
    disarm_wifi_forget();
    refresh_wifi_page();
    if (s_wifi_cmd_cb != NULL) {
        ui_wifi_cmd_t cmd = s_wifi_ap_mode ? UI_WIFI_CMD_EXIT_AP : UI_WIFI_CMD_SETUP_AP;
        s_wifi_cmd_cb(cmd, 0, s_wifi_cmd_ctx);
    }
}

static void ble_row_select_cb(lv_event_t *e)
{
    size_t row = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (row >= UI_MAX_BLE_SLOTS) {
        return;
    }
    uint8_t slot_id = s_ble_rows[row].item_id;
    disarm_forget();
    refresh_ble_page();
    if (s_ble_cmd_cb != NULL) {
        s_ble_cmd_cb(UI_BLE_CMD_SELECT, slot_id, s_ble_cmd_ctx);
    }
}

static void ble_row_forget_cb(lv_event_t *e)
{
    size_t row = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (row >= UI_MAX_BLE_SLOTS) {
        return;
    }
    uint8_t slot_id = s_ble_rows[row].item_id;
    if (s_forget_arm_slot != (int)slot_id) {
        s_forget_arm_slot = (int)slot_id;
        if (s_forget_timer != NULL) {
            lv_timer_reset(s_forget_timer);
            lv_timer_resume(s_forget_timer);
        }
        refresh_ble_page();
        return;
    }
    disarm_forget();
    refresh_ble_page();
    if (s_ble_cmd_cb != NULL) {
        s_ble_cmd_cb(UI_BLE_CMD_FORGET, slot_id, s_ble_cmd_ctx);
    }
}

static void wifi_row_select_cb(lv_event_t *e)
{
    size_t row = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (row >= UI_MAX_WIFI_PROFILES) {
        return;
    }
    uint8_t profile_id = s_wifi_rows[row].item_id;
    disarm_wifi_forget();
    refresh_wifi_page();
    if (s_wifi_cmd_cb != NULL) {
        s_wifi_cmd_cb(UI_WIFI_CMD_SELECT, profile_id, s_wifi_cmd_ctx);
    }
}

static void wifi_row_forget_cb(lv_event_t *e)
{
    size_t row = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (row >= UI_MAX_WIFI_PROFILES) {
        return;
    }
    uint8_t profile_id = s_wifi_rows[row].item_id;
    if (s_wifi_forget_arm_id != (int)profile_id) {
        s_wifi_forget_arm_id = (int)profile_id;
        if (s_wifi_forget_timer != NULL) {
            lv_timer_reset(s_wifi_forget_timer);
            lv_timer_resume(s_wifi_forget_timer);
        }
        refresh_wifi_page();
        return;
    }
    disarm_wifi_forget();
    refresh_wifi_page();
    if (s_wifi_cmd_cb != NULL) {
        s_wifi_cmd_cb(UI_WIFI_CMD_FORGET, profile_id, s_wifi_cmd_ctx);
    }
}

static void style_overlay_row(const ui_overlay_row_t *r, const char *name, const char *state_txt,
                              lv_color_t border_col, uint8_t border_w, lv_color_t state_col, bool armed)
{
    lv_obj_remove_flag(r->btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(r->del, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(r->name, name);
    lv_obj_set_style_border_width(r->btn, border_w, 0);
    lv_obj_set_style_border_color(r->btn, border_col, 0);
    lv_label_set_text(r->state, state_txt);
    lv_obj_set_style_text_color(r->state, state_col, 0);

    lv_obj_set_style_bg_color(r->del, armed ? COL_MUTED : COL_BTN, 0);
    lv_obj_set_style_bg_color(r->del, armed ? COL_MUTED_PRESSED : COL_TRACK, LV_STATE_PRESSED);
    lv_label_set_text(r->del_lbl, armed ? "Del?" : LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(r->del_lbl, armed ? COL_TEXT : COL_SUBTEXT, 0);
}

static void refresh_ble_page(void)
{
    if (s_page_ble == NULL) {
        return;
    }

    if (s_ble_pairing_mode) {
        char title_buf[32];
        snprintf(title_buf, sizeof(title_buf), "Pairing (%us)", (unsigned)s_ble_pair_rem_s);
        lv_label_set_text(s_ble_page_title, title_buf);
        lv_obj_set_style_text_color(s_ble_page_title, COL_PENDING, 0);
        lv_obj_set_style_bg_color(s_btn_pair, COL_MUTED, 0);
        lv_obj_set_style_bg_color(s_btn_pair, COL_MUTED_PRESSED, LV_STATE_PRESSED);
        lv_label_set_text(s_pair_lbl, LV_SYMBOL_CLOSE " Cancel");
    } else {
        lv_label_set_text(s_ble_page_title, "Bluetooth");
        lv_obj_set_style_text_color(s_ble_page_title, COL_TEXT, 0);
        lv_obj_set_style_bg_color(s_btn_pair, COL_ACCENT, 0);
        lv_obj_set_style_bg_color(s_btn_pair, COL_TRACK, LV_STATE_PRESSED);
        lv_label_set_text(s_pair_lbl, LV_SYMBOL_PLUS " Pair");
    }

    size_t row = 0;
    bool any_connected = false;
    const char *active_name = NULL;

    for (size_t i = 0; i < s_ble_slot_count && i < UI_MAX_BLE_SLOTS; i++) {
        const ui_ble_slot_t *sl = &s_ble_slots[i];
        if (!sl->occupied) {
            continue;
        }
        if (sl->is_active) {
            active_name = sl->name;
        }
        if (sl->is_connected) {
            any_connected = true;
        }

        s_ble_rows[row].item_id = sl->slot_id;
        const char *disp_name = sl->name[0] != '\0' ? sl->name : "Paired Host";
        if (sl->is_connected) {
            style_overlay_row(&s_ble_rows[row], disp_name, "Connected", COL_BLE_ON, 2, COL_BLE_ON,
                              s_forget_arm_slot == (int)sl->slot_id);
        } else if (sl->is_active && !s_ble_pairing_mode) {
            style_overlay_row(&s_ble_rows[row], disp_name, "Searching", COL_PENDING, 2, COL_PENDING,
                              s_forget_arm_slot == (int)sl->slot_id);
        } else {
            style_overlay_row(&s_ble_rows[row], disp_name, "Switch", COL_TRACK, 1, COL_SUBTEXT,
                              s_forget_arm_slot == (int)sl->slot_id);
        }
        row++;
    }

    for (size_t r = row; r < UI_MAX_BLE_SLOTS; r++) {
        lv_obj_add_flag(s_ble_rows[r].btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ble_rows[r].del, LV_OBJ_FLAG_HIDDEN);
    }

    if (row == 0U) {
        lv_obj_remove_flag(s_ble_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_ble_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_ble_pairing_mode) {
        lv_label_set_text(s_ble_hint, "Bluetooth Settings -> 'Desk Media Ctrl'");
        lv_obj_set_style_text_color(s_ble_hint, COL_PENDING, 0);
    } else if (any_connected) {
        lv_label_set_text(s_ble_hint, "Tap host to switch  |  Trash removes");
        lv_obj_set_style_text_color(s_ble_hint, COL_SUBTEXT, 0);
    } else if (active_name != NULL && active_name[0] != '\0') {
        char hint[64];
        snprintf(hint, sizeof(hint), "Searching for %s...", active_name);
        lv_label_set_text(s_ble_hint, hint);
        lv_obj_set_style_text_color(s_ble_hint, COL_SUBTEXT, 0);
    } else {
        lv_label_set_text(s_ble_hint, "Tap '+ Pair' to add a Bluetooth device");
        lv_obj_set_style_text_color(s_ble_hint, COL_SUBTEXT, 0);
    }
}

static void refresh_wifi_page(void)
{
    if (s_page_wifi == NULL) {
        return;
    }

    if (s_wifi_ap_mode) {
        lv_label_set_text(s_wifi_page_title, "Setup AP");
        lv_obj_set_style_text_color(s_wifi_page_title, COL_PENDING, 0);
        lv_obj_set_style_bg_color(s_btn_wifi_ap, COL_MUTED, 0);
        lv_obj_set_style_bg_color(s_btn_wifi_ap, COL_MUTED_PRESSED, LV_STATE_PRESSED);
        lv_label_set_text(s_wifi_ap_lbl, LV_SYMBOL_CLOSE " Cancel");
    } else {
        lv_label_set_text(s_wifi_page_title, s_wifi_scanning ? "Scanning..." : "Wi-Fi");
        lv_obj_set_style_text_color(s_wifi_page_title, s_wifi_scanning ? COL_PENDING : COL_TEXT, 0);
        lv_obj_set_style_bg_color(s_btn_wifi_ap, COL_ACCENT, 0);
        lv_obj_set_style_bg_color(s_btn_wifi_ap, COL_TRACK, LV_STATE_PRESSED);
        lv_label_set_text(s_wifi_ap_lbl, LV_SYMBOL_PLUS " Setup");
    }

    size_t row = 0;
    for (size_t i = 0; i < s_wifi_profile_count && i < UI_MAX_WIFI_PROFILES; i++) {
        const ui_wifi_profile_t *p = &s_wifi_profiles[i];
        if (!p->occupied || p->ssid[0] == '\0') {
            continue;
        }
        s_wifi_rows[row].item_id = p->profile_id;
        bool armed = (s_wifi_forget_arm_id == (int)p->profile_id);
        if (p->is_connected) {
            style_overlay_row(&s_wifi_rows[row], p->ssid, "Connected", COL_WIFI_ON, 2, COL_WIFI_ON, armed);
        } else if (p->is_active && !s_wifi_ap_mode) {
            style_overlay_row(&s_wifi_rows[row], p->ssid, "Connecting", COL_PENDING, 2, COL_PENDING, armed);
        } else {
            style_overlay_row(&s_wifi_rows[row], p->ssid, "Connect", COL_TRACK, 1, COL_SUBTEXT, armed);
        }
        row++;
    }

    for (size_t r = row; r < UI_MAX_WIFI_PROFILES; r++) {
        lv_obj_add_flag(s_wifi_rows[r].btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_wifi_rows[r].del, LV_OBJ_FLAG_HIDDEN);
    }

    if (row == 0U) {
        lv_obj_remove_flag(s_wifi_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_wifi_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_wifi_ap_mode) {
        lv_label_set_text(s_wifi_hint, "Join 'DeskMediaCtrl-Setup' -> 192.168.4.1");
        lv_obj_set_style_text_color(s_wifi_hint, COL_PENDING, 0);
    } else if (s_wifi_scanning) {
        lv_label_set_text(s_wifi_hint, "Searching saved Wi-Fi...");
        lv_obj_set_style_text_color(s_wifi_hint, COL_PENDING, 0);
    } else if (s_wifi_ip[0] != '\0' && strcmp(s_wifi_ip, "0.0.0.0") != 0) {
        char hint[64];
        snprintf(hint, sizeof(hint), "IP: %s  |  Add in browser", s_wifi_ip);
        lv_label_set_text(s_wifi_hint, hint);
        lv_obj_set_style_text_color(s_wifi_hint, COL_SUBTEXT, 0);
    } else if (row > 0U) {
        lv_label_set_text(s_wifi_hint, "Tap network to connect  |  Trash deletes");
        lv_obj_set_style_text_color(s_wifi_hint, COL_SUBTEXT, 0);
    } else {
        lv_label_set_text(s_wifi_hint, "Tap '+ Setup' above to add a Wi-Fi");
        lv_obj_set_style_text_color(s_wifi_hint, COL_SUBTEXT, 0);
    }
}

static void refresh_state_text(void)
{
    if (s_state_lbl == NULL) {
        return;
    }

    if (s_synced) {
        char buf[40];
        snprintf(buf, sizeof(buf), "%s%s", s_playing ? "PLAYING" : "PAUSED", s_muted ? "  \xC2\xB7  MUTED" : "");
        lv_label_set_text(s_state_lbl, buf);
        lv_obj_set_style_text_color(s_state_lbl, s_muted ? COL_MUTED : COL_SUBTEXT, 0);
        if (s_play_lbl != NULL) {
            lv_obj_set_style_text_font(s_play_lbl, &lv_font_montserrat_28, 0);
            lv_label_set_text(s_play_lbl, s_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        }
        if (s_btn_mute != NULL) {
            lv_obj_set_style_bg_color(s_btn_mute, s_muted ? COL_MUTED : COL_BTN, 0);
            lv_obj_set_style_bg_color(s_btn_mute, s_muted ? COL_MUTED_PRESSED : COL_TRACK, LV_STATE_PRESSED);
        }
    } else {
        lv_label_set_text(s_state_lbl, s_neutral_status);
        lv_obj_set_style_text_color(s_state_lbl, COL_SUBTEXT, 0);
        if (s_play_lbl != NULL) {
            lv_obj_set_style_text_font(s_play_lbl, &lv_font_montserrat_20, 0);
            lv_label_set_text(s_play_lbl, LV_SYMBOL_PLAY " " LV_SYMBOL_PAUSE);
        }
        if (s_btn_mute != NULL) {
            lv_obj_set_style_bg_color(s_btn_mute, COL_BTN, 0);
            lv_obj_set_style_bg_color(s_btn_mute, COL_TRACK, LV_STATE_PRESSED);
        }
    }
}

static void build_overlay_page(lv_obj_t *scr, const char *title_txt, const char *action_txt,
                               const char *empty_txt, size_t row_count,
                               lv_event_cb_t back_cb, lv_event_cb_t action_cb,
                               lv_event_cb_t row_sel_cb, lv_event_cb_t row_del_cb,
                               lv_obj_t **out_page, lv_obj_t **out_title,
                               lv_obj_t **out_act_btn, lv_obj_t **out_act_lbl,
                               lv_obj_t **out_empty, lv_obj_t **out_hint,
                               ui_overlay_row_t *rows)
{
    lv_obj_t *page = lv_obj_create(scr);
    style_plain(page);
    lv_obj_set_pos(page, 0, 0);
    lv_obj_set_size(page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(page, COL_BG, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *bar = lv_obj_create(page);
    style_plain(bar);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, BSP_LCD_H_RES, 34);
    lv_obj_set_style_bg_color(bar, COL_BAR, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    lv_obj_t *btn_back = lv_button_create(bar);
    lv_obj_set_pos(btn_back, 6, 3);
    lv_obj_set_size(btn_back, 68, 28);
    lv_obj_set_style_radius(btn_back, 8, 0);
    lv_obj_set_style_bg_color(btn_back, COL_BTN, 0);
    lv_obj_set_style_bg_color(btn_back, COL_TRACK, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(btn_back, 0, 0);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_ext_click_area(btn_back, 6);
    lv_obj_add_event_cb(btn_back, back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_lbl = make_label(btn_back, LV_SYMBOL_LEFT " Back", &lv_font_montserrat_12, COL_TEXT);
    lv_obj_center(back_lbl);

    lv_obj_t *title = make_label(bar, title_txt, &lv_font_montserrat_14, COL_TEXT);
    lv_obj_align(title, LV_ALIGN_CENTER, -4, 0);

    lv_obj_t *act_btn = lv_button_create(bar);
    lv_obj_set_pos(act_btn, 232, 3);
    lv_obj_set_size(act_btn, 82, 28);
    lv_obj_set_style_radius(act_btn, 8, 0);
    lv_obj_set_style_bg_color(act_btn, COL_ACCENT, 0);
    lv_obj_set_style_bg_color(act_btn, COL_TRACK, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(act_btn, 0, 0);
    lv_obj_set_style_border_width(act_btn, 0, 0);
    lv_obj_set_ext_click_area(act_btn, 6);
    lv_obj_add_event_cb(act_btn, action_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *act_lbl = make_label(act_btn, action_txt, &lv_font_montserrat_12, COL_TEXT);
    lv_obj_center(act_lbl);

    lv_obj_t *empty = make_label(page, empty_txt, &lv_font_montserrat_14, COL_SUBTEXT);
    lv_obj_set_width(empty, 290);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(empty, LV_ALIGN_CENTER, 0, -6);

    for (size_t r = 0; r < row_count; r++) {
        int y = 40 + (int)r * 42;
        rows[r].btn = lv_button_create(page);
        lv_obj_set_pos(rows[r].btn, 8, y);
        lv_obj_set_size(rows[r].btn, 254, 38);
        lv_obj_set_style_radius(rows[r].btn, 10, 0);
        lv_obj_set_style_bg_color(rows[r].btn, COL_CARD, 0);
        lv_obj_set_style_bg_color(rows[r].btn, COL_TRACK, LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(rows[r].btn, 0, 0);
        lv_obj_set_style_border_width(rows[r].btn, 1, 0);
        lv_obj_set_style_border_color(rows[r].btn, COL_TRACK, 0);
        lv_obj_set_style_pad_all(rows[r].btn, 0, 0);
        lv_obj_add_event_cb(rows[r].btn, row_sel_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)r);
        lv_obj_add_flag(rows[r].btn, LV_OBJ_FLAG_HIDDEN);

        rows[r].name = make_label(rows[r].btn, "", &lv_font_montserrat_14, COL_TEXT);
        lv_label_set_long_mode(rows[r].name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(rows[r].name, 154);
        lv_obj_align(rows[r].name, LV_ALIGN_LEFT_MID, 10, 0);

        rows[r].state = make_label(rows[r].btn, "", &lv_font_montserrat_12, COL_SUBTEXT);
        lv_obj_align(rows[r].state, LV_ALIGN_RIGHT_MID, -10, 0);

        rows[r].del = lv_button_create(page);
        lv_obj_set_pos(rows[r].del, 268, y);
        lv_obj_set_size(rows[r].del, 44, 38);
        lv_obj_set_style_radius(rows[r].del, 10, 0);
        lv_obj_set_style_bg_color(rows[r].del, COL_BTN, 0);
        lv_obj_set_style_bg_color(rows[r].del, COL_TRACK, LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(rows[r].del, 0, 0);
        lv_obj_set_style_border_width(rows[r].del, 0, 0);
        lv_obj_add_event_cb(rows[r].del, row_del_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)r);
        lv_obj_add_flag(rows[r].del, LV_OBJ_FLAG_HIDDEN);

        rows[r].del_lbl = make_label(rows[r].del, LV_SYMBOL_TRASH, &lv_font_montserrat_14, COL_SUBTEXT);
        lv_obj_center(rows[r].del_lbl);
    }

    lv_obj_t *hint = make_label(page, "", &lv_font_montserrat_12, COL_SUBTEXT);
    lv_obj_set_width(hint, 304);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(hint, 8, 212);

    *out_page = page;
    *out_title = title;
    *out_act_btn = act_btn;
    *out_act_lbl = act_lbl;
    *out_empty = empty;
    *out_hint = hint;
}

static void build_ui(void)
{
    lv_obj_t *scr = lv_screen_active();
    style_plain(scr);
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* Status bar: BLE | source | Wi-Fi */
    lv_obj_t *bar = lv_obj_create(scr);
    style_plain(bar);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, BSP_LCD_H_RES, 24);
    lv_obj_set_style_bg_color(bar, COL_BAR, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    s_src_lbl = make_label(bar, "No source", &lv_font_montserrat_12, COL_SUBTEXT);
    lv_obj_align(s_src_lbl, LV_ALIGN_CENTER, 0, 0);

    /* Generous top-left hit area over BLE badge to open Page 2 (Bluetooth Devices) */
    s_ble_btn = lv_button_create(scr);
    lv_obj_set_pos(s_ble_btn, 0, 0);
    lv_obj_set_size(s_ble_btn, 92, 26);
    lv_obj_set_style_pad_all(s_ble_btn, 0, 0);
    lv_obj_set_style_radius(s_ble_btn, 4, 0);
    lv_obj_set_style_border_width(s_ble_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_ble_btn, 0, 0);
    lv_obj_set_style_bg_opa(s_ble_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(s_ble_btn, COL_BTN, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_ble_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(s_ble_btn, 8);
    lv_obj_add_event_cb(s_ble_btn, ble_open_cb, LV_EVENT_CLICKED, NULL);

    s_ble_lbl = make_label(s_ble_btn, LV_SYMBOL_BLUETOOTH " BLE", &lv_font_montserrat_12, COL_OFF);
    lv_obj_align(s_ble_lbl, LV_ALIGN_LEFT_MID, 8, -1);

    /* Symmetric top-right hit area over Wi-Fi badge to open Page 3 (Wi-Fi Networks) */
    s_wifi_btn = lv_button_create(scr);
    lv_obj_set_pos(s_wifi_btn, BSP_LCD_H_RES - 92, 0);
    lv_obj_set_size(s_wifi_btn, 92, 26);
    lv_obj_set_style_pad_all(s_wifi_btn, 0, 0);
    lv_obj_set_style_radius(s_wifi_btn, 4, 0);
    lv_obj_set_style_border_width(s_wifi_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_wifi_btn, 0, 0);
    lv_obj_set_style_bg_opa(s_wifi_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(s_wifi_btn, COL_BTN, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_wifi_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(s_wifi_btn, 8);
    lv_obj_add_event_cb(s_wifi_btn, wifi_open_cb, LV_EVENT_CLICKED, NULL);

    s_wifi_lbl = make_label(s_wifi_btn, LV_SYMBOL_WIFI " Wi-Fi", &lv_font_montserrat_12, COL_OFF);
    lv_obj_align(s_wifi_lbl, LV_ALIGN_RIGHT_MID, -8, -1);

    /* Album art card (note placeholder by default; 84x84 RGB565 image when host synced) */
    s_art = lv_obj_create(scr);
    style_plain(s_art);
    lv_obj_set_pos(s_art, 10, 32);
    lv_obj_set_size(s_art, UI_ARTWORK_WIDTH, UI_ARTWORK_HEIGHT);
    lv_obj_set_style_radius(s_art, 10, 0);
    lv_obj_set_style_clip_corner(s_art, true, 0);
    lv_obj_set_style_bg_color(s_art, COL_CARD, 0);
    lv_obj_set_style_bg_opa(s_art, LV_OPA_COVER, 0);
    s_art_note = make_label(s_art, LV_SYMBOL_AUDIO, &lv_font_montserrat_28, COL_OFF);
    lv_obj_center(s_art_note);
    s_art_img = lv_image_create(s_art);
    lv_obj_center(s_art_img);
    lv_obj_add_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);

    /* Track info */
    s_title = make_label(scr, "Nothing playing", &lv_font_montserrat_20, COL_TEXT);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_title, 206);
    lv_obj_set_pos(s_title, 104, 34);

    s_artist = make_label(scr, "Connect a host to start", &lv_font_montserrat_14, COL_SUBTEXT);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_artist, 206);
    lv_obj_set_pos(s_artist, 104, 64);

    s_state_lbl = make_label(scr, "PAUSED", &lv_font_montserrat_14, COL_SUBTEXT);
    lv_obj_set_pos(s_state_lbl, 104, 94);

    /* Progress */
    s_bar = lv_bar_create(scr);
    lv_obj_set_pos(s_bar, 10, 126);
    lv_obj_set_size(s_bar, 300, 6);
    lv_bar_set_range(s_bar, 0, 1000);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, COL_TRACK, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_INDICATOR);

    s_time_elapsed = make_label(scr, "0:00", &lv_font_montserrat_12, COL_SUBTEXT);
    lv_obj_set_pos(s_time_elapsed, 10, 134);
    s_time_total = make_label(scr, "0:00", &lv_font_montserrat_12, COL_SUBTEXT);
    lv_obj_set_width(s_time_total, 300);
    lv_obj_set_style_text_align(s_time_total, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_time_total, 10, 134);

    /* Left column: Prev (small, 72x30) above Vol - (large, 72x48) */
    make_button(scr, LV_SYMBOL_PREV, &lv_font_montserrat_16, 24, 154, 72, 30, UI_ACTION_PREV, NULL);
    make_button(scr, LV_SYMBOL_VOLUME_MID " -", &lv_font_montserrat_20, 24, 190, 72, 48, UI_ACTION_VOL_DOWN, NULL);

    /* Center column (unchanged): Play/Pause (96x48) above Mute (96x30) */
    s_btn_play = make_button(scr, LV_SYMBOL_PLAY, &lv_font_montserrat_28, 112, 154, 96, 48,
                             UI_ACTION_PLAY_PAUSE, &s_play_lbl);
    lv_obj_set_style_bg_color(s_btn_play, COL_ACCENT, 0);
    s_btn_mute = make_button(scr, LV_SYMBOL_MUTE, &lv_font_montserrat_16, 112, 208, 96, 30, UI_ACTION_MUTE, NULL);

    /* Right column: Next (small, 72x30) above Vol + (large, 72x48) */
    make_button(scr, LV_SYMBOL_NEXT, &lv_font_montserrat_16, 224, 154, 72, 30, UI_ACTION_NEXT, NULL);
    make_button(scr, LV_SYMBOL_VOLUME_MAX " +", &lv_font_montserrat_20, 224, 190, 72, 48, UI_ACTION_VOL_UP, NULL);

    /* Page 2: Bluetooth Multi-Host Device Manager Overlay (hidden by default) */
    build_overlay_page(scr, "Bluetooth", LV_SYMBOL_PLUS " Pair",
                       "No paired devices yet.\nTap '+ Pair' above to add one.",
                       UI_MAX_BLE_SLOTS,
                       ble_back_cb, ble_pair_btn_cb, ble_row_select_cb, ble_row_forget_cb,
                       &s_page_ble, &s_ble_page_title, &s_btn_pair, &s_pair_lbl,
                       &s_ble_empty_lbl, &s_ble_hint, s_ble_rows);

    s_forget_timer = lv_timer_create(forget_timer_cb, 3000, NULL);
    lv_timer_pause(s_forget_timer);

    /* Page 3: Wi-Fi Network Manager Overlay (hidden by default) */
    build_overlay_page(scr, "Wi-Fi", LV_SYMBOL_PLUS " Setup",
                       "No saved Wi-Fi networks.\nTap '+ Setup' above to add one.",
                       UI_MAX_WIFI_PROFILES,
                       wifi_back_cb, wifi_ap_btn_cb, wifi_row_select_cb, wifi_row_forget_cb,
                       &s_page_wifi, &s_wifi_page_title, &s_btn_wifi_ap, &s_wifi_ap_lbl,
                       &s_wifi_empty_lbl, &s_wifi_hint, s_wifi_rows);

    s_wifi_forget_timer = lv_timer_create(wifi_forget_timer_cb, 3000, NULL);
    lv_timer_pause(s_wifi_forget_timer);

    /* Toast overlay on the top layer, hidden until needed */
    s_toast = lv_label_create(lv_layer_top());
    lv_label_set_text(s_toast, "");
    lv_obj_set_style_text_font(s_toast, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_toast, COL_TEXT, 0);
    lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_toast, 10, 0);
    lv_obj_set_style_pad_hor(s_toast, 14, 0);
    lv_obj_set_style_pad_ver(s_toast, 8, 0);
    lv_obj_align(s_toast, LV_ALIGN_CENTER, 0, -10);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    s_toast_timer = lv_timer_create(toast_timer_cb, UI_TOAST_MS, NULL);
    lv_timer_pause(s_toast_timer);

    s_accent = COL_ACCENT;
    refresh_state_text();
}

/* ---- Public API ------------------------------------------------------------------------- */
esp_err_t ui_lvgl_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateRecursiveMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "lock alloc");

    lv_init();
    lv_tick_set_cb(tick_get_cb);

    s_disp = lv_display_create(BSP_LCD_H_RES, BSP_LCD_V_RES);
    ESP_RETURN_ON_FALSE(s_disp != NULL, ESP_ERR_NO_MEM, TAG, "display alloc");
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_disp, flush_cb);

    /* Two partial render buffers + artwork cache in PSRAM */
    const size_t buf_bytes = (size_t)BSP_LCD_H_RES * UI_BUF_LINES * sizeof(uint16_t);
    void *buf1 = heap_caps_aligned_alloc(32, buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    void *buf2 = heap_caps_aligned_alloc(32, buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_art_buf = heap_caps_malloc(UI_ARTWORK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(buf1 != NULL && buf2 != NULL && s_art_buf != NULL,
                        ESP_ERR_NO_MEM, TAG, "PSRAM buffers");
    lv_display_set_buffers(s_disp, buf1, buf2, buf_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);

    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, touch_read_cb);
    lv_indev_set_display(s_indev, s_disp);

    build_ui();

    BaseType_t ok = xTaskCreatePinnedToCore(ui_task, "lvgl", UI_TASK_STACK, NULL, UI_TASK_PRIO, NULL, UI_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task create");

    s_inited = true;
    ESP_LOGI(TAG, "LVGL %d.%d.%d up: %dx%d RGB565, 2 x %u B PSRAM partial buffers, task on core %d",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH,
             BSP_LCD_H_RES, BSP_LCD_V_RES, (unsigned)buf_bytes, UI_TASK_CORE);
    return ESP_OK;
}

void ui_register_action_cb(ui_action_cb_t cb, void *ctx)
{
    if (ui_lock(UINT32_MAX)) {
        s_action_cb = cb;
        s_action_ctx = ctx;
        ui_unlock();
    }
}

void ui_register_ble_cmd_cb(ui_ble_cmd_cb_t cb, void *ctx)
{
    if (ui_lock(UINT32_MAX)) {
        s_ble_cmd_cb = cb;
        s_ble_cmd_ctx = ctx;
        ui_unlock();
    }
}

void ui_set_ble_devices(const ui_ble_slot_t *slots, size_t count,
                        bool pairing_mode, uint8_t pairing_remaining_s)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    if (count > UI_MAX_BLE_SLOTS) {
        count = UI_MAX_BLE_SLOTS;
    }
    s_ble_slot_count = count;
    if (slots != NULL && count > 0U) {
        memcpy(s_ble_slots, slots, count * sizeof(ui_ble_slot_t));
    }
    s_ble_pairing_mode = pairing_mode;
    s_ble_pair_rem_s = pairing_remaining_s;
    refresh_ble_page();
    ui_unlock();
}

void ui_show_ble_page(bool show)
{
    if (!s_inited || s_page_ble == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }
    disarm_forget();
    if (show) {
        if (s_page_wifi != NULL) {
            disarm_wifi_forget();
            lv_obj_add_flag(s_page_wifi, LV_OBJ_FLAG_HIDDEN);
        }
        refresh_ble_page();
        lv_obj_remove_flag(s_page_ble, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_page_ble, LV_OBJ_FLAG_HIDDEN);
    }
    ui_unlock();
}

void ui_register_wifi_cmd_cb(ui_wifi_cmd_cb_t cb, void *ctx)
{
    if (ui_lock(UINT32_MAX)) {
        s_wifi_cmd_cb = cb;
        s_wifi_cmd_ctx = ctx;
        ui_unlock();
    }
}

void ui_set_wifi_profiles(const ui_wifi_profile_t *profiles, size_t count,
                          bool ap_mode, bool scanning, const char *ip_str)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    if (count > UI_MAX_WIFI_PROFILES) {
        count = UI_MAX_WIFI_PROFILES;
    }
    s_wifi_profile_count = count;
    if (profiles != NULL && count > 0U) {
        memcpy(s_wifi_profiles, profiles, count * sizeof(ui_wifi_profile_t));
    } else {
        memset(s_wifi_profiles, 0, sizeof(s_wifi_profiles));
    }
    s_wifi_ap_mode = ap_mode;
    s_wifi_scanning = scanning;
    if (ip_str != NULL) {
        strlcpy(s_wifi_ip, ip_str, sizeof(s_wifi_ip));
    } else {
        s_wifi_ip[0] = '\0';
    }
    refresh_wifi_page();
    ui_unlock();
}

void ui_show_wifi_page(bool show)
{
    if (!s_inited || s_page_wifi == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }
    disarm_wifi_forget();
    if (show) {
        if (s_page_ble != NULL) {
            disarm_forget();
            lv_obj_add_flag(s_page_ble, LV_OBJ_FLAG_HIDDEN);
        }
        refresh_wifi_page();
        lv_obj_remove_flag(s_page_wifi, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_page_wifi, LV_OBJ_FLAG_HIDDEN);
    }
    ui_unlock();
}

void ui_set_track(const char *title, const char *artist, ui_source_t source)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    const bool have_title = (title != NULL && title[0] != '\0');
    lv_label_set_text(s_title, have_title ? title : "Nothing playing");
    lv_label_set_text(s_artist, (artist != NULL && artist[0] != '\0') ? artist : (have_title ? "" : "Connect a host to start"));

    const char *src_name = "No source";
    s_accent = COL_ACCENT;
    if (source == UI_SOURCE_SPOTIFY) {
        src_name = "Spotify";
        s_accent = COL_SPOTIFY;
    } else if (source == UI_SOURCE_YOUTUBE_MUSIC) {
        src_name = "YouTube Music";
        s_accent = COL_YTMUSIC;
    }
    lv_label_set_text(s_src_lbl, src_name);
    lv_obj_set_style_text_color(s_src_lbl, source == UI_SOURCE_NONE ? COL_SUBTEXT : s_accent, 0);
    lv_obj_set_style_bg_color(s_bar, s_accent, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_btn_play, s_accent, 0);
    ui_unlock();
}

static void fmt_time(char *buf, size_t n, uint32_t sec)
{
    if (sec > 359999U) {
        sec = 359999U;
    }
    if (sec >= 3600U) {
        snprintf(buf, n, "%u:%02u:%02u",
                 (unsigned)(sec / 3600U), (unsigned)((sec % 3600U) / 60U), (unsigned)(sec % 60U));
    } else {
        snprintf(buf, n, "%u:%02u", (unsigned)(sec / 60U), (unsigned)(sec % 60U));
    }
}

void ui_set_progress(uint32_t position_s, uint32_t duration_s)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    if (duration_s == 0) {
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
        lv_label_set_text(s_time_elapsed, "--:--");
        lv_label_set_text(s_time_total, "--:--");
    } else {
        if (position_s > duration_s) {
            position_s = duration_s;
        }
        char a[16], b[16];
        fmt_time(a, sizeof(a), position_s);
        fmt_time(b, sizeof(b), duration_s);
        lv_label_set_text(s_time_elapsed, a);
        lv_label_set_text(s_time_total, b);
        lv_bar_set_value(s_bar, (int32_t)((uint64_t)position_s * 1000U / duration_s), LV_ANIM_OFF);
    }
    ui_unlock();
}

void ui_set_playing(bool playing)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    s_playing = playing;
    refresh_state_text();
    ui_unlock();
}

void ui_set_muted(bool muted)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    s_muted = muted;
    refresh_state_text();
    ui_unlock();
}

void ui_set_volume(int8_t volume_pct, bool show_toast)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    if (volume_pct < 0) {
        s_volume_pct = -1;
    } else {
        s_volume_pct = (volume_pct > 100) ? 100 : volume_pct;
        if (show_toast) {
            char buf[24];
            snprintf(buf, sizeof(buf), LV_SYMBOL_VOLUME_MAX " %d%%", (int)s_volume_pct);
            ui_show_toast(buf);
        }
    }
    ui_unlock();
}

int8_t ui_get_volume(void)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return -1;
    }
    int8_t vol = s_volume_pct;
    ui_unlock();
    return vol;
}

static void set_link_label(lv_obj_t *lbl, ui_link_state_t state, lv_color_t on_color)
{
    lv_color_t c = COL_OFF;
    if (state == UI_LINK_PENDING) {
        c = COL_PENDING;
    } else if (state == UI_LINK_CONNECTED) {
        c = on_color;
    }
    lv_obj_set_style_text_color(lbl, c, 0);
}

void ui_set_ble_state(ui_link_state_t state)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    set_link_label(s_ble_lbl, state, COL_BLE_ON);
    ui_unlock();
}

void ui_set_wifi_state(ui_link_state_t state)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    set_link_label(s_wifi_lbl, state, COL_WIFI_ON);
    ui_unlock();
}

void ui_show_toast(const char *text)
{
    if (!s_inited || text == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }
    lv_label_set_text(s_toast, text);
    lv_obj_align(s_toast, LV_ALIGN_CENTER, 0, -10);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(s_toast_timer);
    lv_timer_resume(s_toast_timer);
    ui_unlock();
}

void ui_set_sync_mode(bool synced)
{
    if (!s_inited || !ui_lock(UINT32_MAX)) {
        return;
    }
    s_synced = synced;
    refresh_state_text();
    ui_unlock();
}

void ui_set_status_text(const char *text)
{
    if (!s_inited || text == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }
    strlcpy(s_neutral_status, text, sizeof(s_neutral_status));
    if (!s_synced) {
        refresh_state_text();
    }
    ui_unlock();
}

void ui_set_artwork_rgb565(const uint8_t *rgb565, size_t len)
{
    if (!s_inited || s_art_buf == NULL || !ui_lock(UINT32_MAX)) {
        return;
    }
    if (rgb565 == NULL || len != UI_ARTWORK_BYTES) {
        lv_obj_add_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_art_note, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_image_cache_drop(&s_art_dsc);
        memcpy(s_art_buf, rgb565, UI_ARTWORK_BYTES);
        memset(&s_art_dsc, 0, sizeof(s_art_dsc));
        s_art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_art_dsc.header.flags = 0;
        s_art_dsc.header.w = UI_ARTWORK_WIDTH;
        s_art_dsc.header.h = UI_ARTWORK_HEIGHT;
        s_art_dsc.header.stride = UI_ARTWORK_WIDTH * 2U;
        s_art_dsc.data_size = UI_ARTWORK_BYTES;
        s_art_dsc.data = s_art_buf;

        lv_image_set_src(s_art_img, &s_art_dsc);
        lv_obj_invalidate(s_art_img);
        lv_obj_add_flag(s_art_note, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);
    }
    ui_unlock();
}
