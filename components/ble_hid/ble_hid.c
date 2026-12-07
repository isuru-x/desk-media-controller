#include "ble_hid.h"
#include "ble_ams_priv.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_hs_id.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

void ble_store_config_init(void);

static const char *TAG = "ble_hid";

#define BLE_APPEARANCE_GENERIC_HID 0x03C0U
#define BLE_HID_TX_QUEUE_LEN       16
#define BLE_HID_TX_TASK_STACK      3072
#define BLE_HID_TX_TASK_PRIO       5
#define BLE_HID_TX_TASK_CORE       0
#define BLE_CTRL_QUEUE_LEN         16
#define BLE_CTRL_TASK_STACK        3584
#define BLE_CTRL_TASK_PRIO         5
#define BLE_CTRL_TASK_CORE         0

#define BLE_SLOTS_NVS_NS           "ble_slots"
#define BLE_SLOTS_NVS_KEY          "slots_v1"
#define BLE_SLOTS_MAGIC            0x444D4331U /* "DMC1" */
#define BLE_PAIRING_TIMEOUT_S      60U
#define BLE_AUTH_FAIL_BACKOFF_MS   1500U
#define BLE_SEC_REQ_DELAY_MS       300U
#define BLE_PEER_NAME_DELAY_MS     600U

/* ---- Static 16-bit UUIDs (.rodata) ----------------------------------------------------- */
static const ble_uuid16_t s_uuid_svc_dis = BLE_UUID16_INIT(0x180A);
static const ble_uuid16_t s_uuid_svc_bas = BLE_UUID16_INIT(0x180F);
static const ble_uuid16_t s_uuid_svc_hid = BLE_UUID16_INIT(0x1812);

static const ble_uuid16_t s_uuid_chr_mfg      = BLE_UUID16_INIT(0x2A29);
static const ble_uuid16_t s_uuid_chr_model    = BLE_UUID16_INIT(0x2A24);
static const ble_uuid16_t s_uuid_chr_fw_rev   = BLE_UUID16_INIT(0x2A26);
static const ble_uuid16_t s_uuid_chr_pnp_id   = BLE_UUID16_INIT(0x2A50);
static const ble_uuid16_t s_uuid_chr_batt     = BLE_UUID16_INIT(0x2A19);
static const ble_uuid16_t s_uuid_chr_gap_name = BLE_UUID16_INIT(0x2A00);

static const ble_uuid16_t s_uuid_chr_hid_info  = BLE_UUID16_INIT(0x2A4A);
static const ble_uuid16_t s_uuid_chr_rep_map   = BLE_UUID16_INIT(0x2A4B);
static const ble_uuid16_t s_uuid_chr_ctrl_pt   = BLE_UUID16_INIT(0x2A4C);
static const ble_uuid16_t s_uuid_chr_report    = BLE_UUID16_INIT(0x2A4D);
static const ble_uuid16_t s_uuid_chr_proto     = BLE_UUID16_INIT(0x2A4E);
static const ble_uuid16_t s_uuid_dsc_rep_ref   = BLE_UUID16_INIT(0x2908);

/* ---- HID Report Map: Consumer Control (Usage Page 0x0C, Report ID 1, 1 byte) ----------- */
static const uint8_t s_hid_report_map[] = {
    0x05, 0x0C, /* Usage Page (Consumer) */
    0x09, 0x01, /* Usage (Consumer Control) */
    0xA1, 0x01, /* Collection (Application) */
    0x85, 0x01, /*   Report ID (1) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x06, /*   Report Count (6) */
    0x09, 0xCD, /*   Usage (Play/Pause)          -> bit 0 */
    0x09, 0xB5, /*   Usage (Scan Next Track)     -> bit 1 */
    0x09, 0xB6, /*   Usage (Scan Previous Track) -> bit 2 */
    0x09, 0xE9, /*   Usage (Volume Increment)    -> bit 3 */
    0x09, 0xEA, /*   Usage (Volume Decrement)    -> bit 4 */
    0x09, 0xE2, /*   Usage (Mute)                -> bit 5 */
    0x81, 0x02, /*   Input (Data,Var,Abs) */
    0x75, 0x02, /*   Report Size (2) */
    0x95, 0x01, /*   Report Count (1) */
    0x81, 0x03, /*   Input (Const,Var,Abs) - 2-bit padding */
    0xC0,       /* End Collection */
};

static const uint8_t s_pnp_id[7]   = { 0x02, 0x02, 0xE5, 0x11, 0xA1, 0x00, 0x01 };
static const uint8_t s_hid_info[4] = { 0x11, 0x01, 0x00, 0x03 };
static const uint8_t s_rep_ref[2]  = { 0x01, 0x01 };

/* ---- Persisted Multi-Host Slot Model --------------------------------------------------- */
typedef struct {
    uint8_t  occupied;
    uint8_t  gen;
    uint8_t  peer_addr_type;
    uint8_t  peer_addr[6];
    uint32_t last_used_seq;
    char     name[BLE_HID_SLOT_NAME_LEN];
} ble_slot_nvs_entry_t;

typedef struct {
    uint32_t             magic;
    uint8_t              active_slot;
    uint32_t             seq_counter;
    ble_slot_nvs_entry_t slots[BLE_HID_MAX_SLOTS];
} ble_slots_nvs_t;

typedef enum {
    BLE_CMD_SELECT_SLOT = 0,
    BLE_CMD_START_PAIRING,
    BLE_CMD_CANCEL_PAIRING,
    BLE_CMD_FORGET_SLOT,
    BLE_CMD_PAIRING_TICK,
    BLE_CMD_RESYNC_ADV,
    BLE_CMD_SEC_INITIATE,
    BLE_CMD_READ_PEER_NAME,
    BLE_CMD_AMS_START,
    BLE_CMD_AMS_EA_NEXT,
    BLE_CMD_AMS_TICK,
    BLE_CMD_BOND_SAVED,
    BLE_CMD_SAVE_NVS,
    BLE_CMD_CLEAR_ALL,
} ble_ctrl_cmd_id_t;

typedef struct {
    ble_ctrl_cmd_id_t cmd;
    uint8_t           slot_id;
} ble_ctrl_msg_t;

/* ---- Runtime State --------------------------------------------------------------------- */
static bool s_inited;
static bool s_stack_synced;
static bool s_need_clear_legacy_bonds;
static uint8_t s_base_mac[6];

static SemaphoreHandle_t s_slots_mutex;
static QueueHandle_t s_key_queue;
static QueueHandle_t s_cmd_queue;
static esp_timer_handle_t s_pair_timer;
static esp_timer_handle_t s_adv_backoff_timer;
static esp_timer_handle_t s_sec_req_timer;
static esp_timer_handle_t s_peer_name_timer;

static ble_slots_nvs_t s_nvs;
static bool s_pairing_mode;
static uint8_t s_pairing_remaining_s;
static uint8_t s_prev_active_slot;
static uint8_t s_name_src[BLE_HID_MAX_SLOTS]; /* 0=default, 1=GATT 0x2A00, 2=companion host */

static volatile bool s_link_up;
static volatile bool s_connected;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool s_ams_kickoff_pending;
static uint8_t s_enc_fail_count;
static uint16_t s_report_handle;
static uint16_t s_bas_handle;
static uint8_t s_protocol_mode = 0x01;
static uint8_t s_battery_level = 100;
static uint8_t s_last_report   = 0;

static ble_hid_state_cb_t s_state_cb;
static void *s_state_ctx;
static ble_hid_slots_cb_t s_slots_cb;
static void *s_slots_ctx;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

/* ---- Name & Address Helpers ------------------------------------------------------------ */
static void sanitize_device_name(const char *src, char *dst, size_t dst_sz)
{
    if (dst == NULL || dst_sz == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL) {
        return;
    }

    size_t di = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p != '\0' && di + 1 < dst_sz) {
        if (p[0] == 0xE2 && p[1] == 0x80) {
            if (p[2] == 0x98 || p[2] == 0x99) {
                dst[di++] = '\'';
                p += 3;
                continue;
            }
            if (p[2] == 0x93 || p[2] == 0x94) {
                dst[di++] = '-';
                p += 3;
                continue;
            }
        }
        if (p[0] >= 0x20U && p[0] <= 0x7EU) {
            if (!(di == 0 && p[0] == ' ')) {
                dst[di++] = (char)p[0];
            }
            p++;
            continue;
        }
        if ((p[0] & 0x80U) != 0U) {
            /* Skip multi-byte non-ASCII UTF-8 sequences cleanly */
            p++;
            while ((*p & 0xC0U) == 0x80U) {
                p++;
            }
            continue;
        }
        p++;
    }
    while (di > 0 && dst[di - 1] == ' ') {
        di--;
    }
    dst[di] = '\0';
}

static void compute_slot_addr(uint8_t slot, uint8_t gen, uint8_t out[6])
{
    out[0] = s_base_mac[0] ^ (uint8_t)(0xA1U + slot * 0x17U);
    out[1] = s_base_mac[1] ^ (uint8_t)(0x5CU + gen * 0x29U + slot * 0x05U);
    out[2] = (uint8_t)((s_base_mac[2] & 0xFEU) | 0x01U);
    out[3] = (uint8_t)(s_base_mac[3] & 0xFEU);
    out[4] = s_base_mac[4];
    out[5] = (uint8_t)((s_base_mac[5] & 0x3FU) | 0xC0U);
}

static uint8_t find_mru_slot_locked(void)
{
    uint8_t best = BLE_HID_MAX_SLOTS;
    uint32_t best_seq = 0;
    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        if (s_nvs.slots[i].occupied) {
            if (best == BLE_HID_MAX_SLOTS || s_nvs.slots[i].last_used_seq >= best_seq) {
                best = i;
                best_seq = s_nvs.slots[i].last_used_seq;
            }
        }
    }
    return best;
}

static uint8_t find_free_slot_locked(void)
{
    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        if (!s_nvs.slots[i].occupied) {
            return i;
        }
    }
    return BLE_HID_MAX_SLOTS;
}

static uint8_t count_occupied_locked(void)
{
    uint8_t cnt = 0;
    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        if (s_nvs.slots[i].occupied) {
            cnt++;
        }
    }
    return cnt;
}

static bool peer_addr_matches_slot(const ble_addr_t *a, uint8_t slot_type, const uint8_t slot_val[6])
{
    return a != NULL && ((a->type % 2U) == (slot_type % 2U)) && memcmp(a->val, slot_val, 6) == 0;
}

static bool peer_matches_any_occupied_slot(const ble_addr_t *peer, const ble_slots_nvs_t *nvs)
{
    if (peer == NULL || nvs == NULL) {
        return false;
    }
    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        if (nvs->slots[i].occupied &&
            peer_addr_matches_slot(peer, nvs->slots[i].peer_addr_type, nvs->slots[i].peer_addr)) {
            return true;
        }
    }
    return false;
}

static ble_hid_state_t compute_state_locked(void)
{
    if (!s_stack_synced) {
        return BLE_HID_STATE_OFF;
    }
    if (s_connected) {
        return BLE_HID_STATE_CONNECTED;
    }
    return s_pairing_mode ? BLE_HID_STATE_PAIRING : BLE_HID_STATE_ADVERTISING;
}

static void build_status_locked(ble_hid_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = compute_state_locked();
    out->active_slot = s_nvs.active_slot;
    out->pairing_remaining_s = s_pairing_mode ? s_pairing_remaining_s : 0;

    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        ble_hid_slot_info_t *dst = &out->slots[i];
        const ble_slot_nvs_entry_t *src = &s_nvs.slots[i];
        dst->slot_id = i;
        dst->occupied = (src->occupied != 0);
        dst->is_active = (i == s_nvs.active_slot);
        dst->is_connected = (s_connected && i == s_nvs.active_slot);
        if (src->occupied) {
            if (src->name[0] != '\0') {
                strlcpy(dst->name, src->name, sizeof(dst->name));
            } else {
                snprintf(dst->name, sizeof(dst->name), "Device %u", (unsigned)(i + 1U));
            }
        }
    }
}

static void dispatch_callbacks(ble_hid_state_cb_t st_cb, void *st_ctx, bool send_state, ble_hid_state_t state,
                               ble_hid_slots_cb_t sl_cb, void *sl_ctx, bool send_slots, const ble_hid_status_t *snap)
{
    if (send_state && st_cb != NULL) {
        st_cb(state, st_ctx);
    }
    if (send_slots && sl_cb != NULL && snap != NULL) {
        sl_cb(snap, sl_ctx);
    }
}

static void emit_status_update(bool send_state)
{
    ble_hid_status_t snap;
    ble_hid_state_cb_t st_cb = NULL;
    void *st_ctx = NULL;
    ble_hid_slots_cb_t sl_cb = NULL;
    void *sl_ctx = NULL;

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        build_status_locked(&snap);
        st_cb = s_state_cb;
        st_ctx = s_state_ctx;
        sl_cb = s_slots_cb;
        sl_ctx = s_slots_ctx;
        xSemaphoreGive(s_slots_mutex);
        dispatch_callbacks(st_cb, st_ctx, send_state, snap.state, sl_cb, sl_ctx, true, &snap);
    }
}

static void load_slots_nvs(void)
{
    memset(&s_nvs, 0, sizeof(s_nvs));
    s_nvs.magic = BLE_SLOTS_MAGIC;
    s_nvs.seq_counter = 1;

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(BLE_SLOTS_NVS_NS, NVS_READONLY, &h);
    bool loaded_ok = false;
    if (err == ESP_OK) {
        ble_slots_nvs_t tmp;
        size_t sz = sizeof(tmp);
        if (nvs_get_blob(h, BLE_SLOTS_NVS_KEY, &tmp, &sz) == ESP_OK &&
            sz == sizeof(tmp) && tmp.magic == BLE_SLOTS_MAGIC && tmp.active_slot < BLE_HID_MAX_SLOTS) {
            s_nvs = tmp;
            loaded_ok = true;
        }
        nvs_close(h);
    }

    if (!loaded_ok) {
        ESP_LOGI(TAG, "No v1 BLE slot table in NVS; clearing legacy bonds and starting empty");
        s_need_clear_legacy_bonds = true;
        s_pairing_mode = true;
        s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
        s_nvs.active_slot = 0;
        return;
    }

    uint8_t occ = count_occupied_locked();
    if (occ == 0) {
        s_pairing_mode = true;
        s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
        s_nvs.active_slot = 0;
        return;
    }

    if (!s_nvs.slots[s_nvs.active_slot].occupied) {
        uint8_t mru = find_mru_slot_locked();
        s_nvs.active_slot = (mru < BLE_HID_MAX_SLOTS) ? mru : 0;
    }
    for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
        if (s_nvs.slots[i].occupied && s_nvs.slots[i].name[0] != '\0' &&
            strncmp(s_nvs.slots[i].name, "Device ", 7) != 0) {
            s_name_src[i] = 1;
        }
    }
    s_prev_active_slot = s_nvs.active_slot;
    s_pairing_mode = false;
    s_pairing_remaining_s = 0;
}

static void save_slots_nvs(const ble_slots_nvs_t *snap)
{
    nvs_handle_t h = 0;
    if (nvs_open(BLE_SLOTS_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_blob(h, BLE_SLOTS_NVS_KEY, snap, sizeof(*snap)) == ESP_OK) {
        (void)nvs_commit(h);
    }
    nvs_close(h);
}

static void post_ctrl_cmd(ble_ctrl_cmd_id_t cmd, uint8_t slot_id)
{
    if (s_cmd_queue == NULL) {
        return;
    }
    ble_ctrl_msg_t msg = { .cmd = cmd, .slot_id = slot_id };
    (void)xQueueSend(s_cmd_queue, &msg, 0);
}

static void pairing_timer_cb(void *arg)
{
    (void)arg;
    post_ctrl_cmd(BLE_CMD_PAIRING_TICK, 0);
}

static void set_pairing_timer(bool running)
{
    if (s_pair_timer == NULL) {
        return;
    }
    (void)esp_timer_stop(s_pair_timer);
    if (running) {
        (void)esp_timer_start_periodic(s_pair_timer, 1000000ULL);
    }
}

static void control_oneshot_timer(esp_timer_handle_t tmr, bool running, uint32_t delay_ms)
{
    if (tmr == NULL) {
        return;
    }
    (void)esp_timer_stop(tmr);
    if (running) {
        (void)esp_timer_start_once(tmr, (uint64_t)delay_ms * 1000ULL);
    }
}

static void adv_backoff_timer_cb(void *arg)
{
    (void)arg;
    post_ctrl_cmd(BLE_CMD_RESYNC_ADV, 0);
}

static void set_adv_backoff_timer(bool running)
{
    control_oneshot_timer(s_adv_backoff_timer, running, BLE_AUTH_FAIL_BACKOFF_MS);
}

static void sec_req_timer_cb(void *arg)
{
    (void)arg;
    post_ctrl_cmd(BLE_CMD_SEC_INITIATE, 0);
}

static void set_sec_req_timer(bool running)
{
    control_oneshot_timer(s_sec_req_timer, running, BLE_SEC_REQ_DELAY_MS);
}

static void peer_name_timer_cb(void *arg)
{
    (void)arg;
    post_ctrl_cmd(BLE_CMD_READ_PEER_NAME, 0);
}

static void set_peer_name_timer(bool running)
{
    control_oneshot_timer(s_peer_name_timer, running, BLE_PEER_NAME_DELAY_MS);
}

static void stop_conn_timers(void)
{
    set_sec_req_timer(false);
    set_peer_name_timer(false);
}

static int ble_hid_store_status_cb(struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    if (event == NULL) {
        return BLE_HS_EINVAL;
    }

    switch (event->event_code) {
    case BLE_STORE_EVENT_FULL:
        return 0;

    case BLE_STORE_EVENT_OVERFLOW: {
        ESP_LOGW(TAG, "NimBLE store overflow: obj_type=%d", event->overflow.obj_type);

        ble_slots_nvs_t snap;
        memset(&snap, 0, sizeof(snap));
        if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
            snap = s_nvs;
            xSemaphoreGive(s_slots_mutex);
        }

        const ble_addr_t *skip_addr = NULL;
        if (event->overflow.obj_type == BLE_STORE_OBJ_TYPE_CCCD && event->overflow.value != NULL) {
            skip_addr = &event->overflow.value->cccd.peer_addr;
        } else if (event->overflow.obj_type == BLE_STORE_OBJ_TYPE_CSFC && event->overflow.value != NULL) {
            skip_addr = &event->overflow.value->csfc.peer_addr;
        }

        ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
        int num_peers = 0;
        int rc = ble_store_util_bonded_peers(peers, &num_peers, CONFIG_BT_NIMBLE_MAX_BONDS);
        if (rc == 0) {
            for (int k = 0; k < num_peers; k++) {
                if (skip_addr != NULL &&
                    peer_addr_matches_slot(&peers[k], skip_addr->type, skip_addr->val)) {
                    continue;
                }
                if (!peer_matches_any_occupied_slot(&peers[k], &snap)) {
                    ESP_LOGW(TAG, "Evicting orphaned NimBLE bond on store overflow");
                    return ble_gap_unpair(&peers[k]);
                }
            }
        } else {
            ESP_LOGW(TAG, "ble_store_util_bonded_peers failed during overflow: rc=%d", rc);
        }

        ESP_LOGE(TAG, "Store overflow with no orphaned bonds; preserving active slots");
        return BLE_HS_ESTORE_CAP;
    }

    default:
        return BLE_HS_EUNKNOWN;
    }
}

static void reconcile_slots_with_store(void)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int num_peers = 0;
    int num_cccds = 0;
    int rc = ble_store_util_bonded_peers(peers, &num_peers, CONFIG_BT_NIMBLE_MAX_BONDS);
    (void)ble_store_util_count(BLE_STORE_OBJ_TYPE_CCCD, &num_cccds);

    ESP_LOGI(TAG, "NimBLE bond store: %d bonded peer(s), %d CCCD(s) (max bonds=%d, max cccd=%d)",
             num_peers, num_cccds, CONFIG_BT_NIMBLE_MAX_BONDS, CONFIG_BT_NIMBLE_MAX_CCCDS);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_store_util_bonded_peers failed on sync: rc=%d", rc);
        return;
    }

    bool nvs_dirty = false;
    ble_slots_nvs_t nvs_copy;
    memset(&nvs_copy, 0, sizeof(nvs_copy));

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
            if (!s_nvs.slots[i].occupied) {
                continue;
            }
            bool found = false;
            for (int k = 0; k < num_peers; k++) {
                if (peer_addr_matches_slot(&peers[k],
                                           s_nvs.slots[i].peer_addr_type,
                                           s_nvs.slots[i].peer_addr)) {
                    found = true;
                    break;
                }
            }
            if (found) {
                ESP_LOGI(TAG, "Slot %u ('%s') bond verified", (unsigned)i, s_nvs.slots[i].name);
            } else {
                ESP_LOGW(TAG, "Slot %u ('%s') missing NimBLE bond; clearing stale slot",
                         (unsigned)i, s_nvs.slots[i].name);
                s_nvs.slots[i].occupied = 0;
                s_nvs.slots[i].gen++;
                s_nvs.slots[i].last_used_seq = 0;
                s_nvs.slots[i].name[0] = '\0';
                s_name_src[i] = 0;
                nvs_dirty = true;
            }
        }

        if (nvs_dirty && !s_nvs.slots[s_nvs.active_slot].occupied) {
            uint8_t mru = find_mru_slot_locked();
            if (mru < BLE_HID_MAX_SLOTS) {
                s_nvs.active_slot = mru;
                s_pairing_mode = false;
                s_pairing_remaining_s = 0;
            } else {
                s_nvs.active_slot = 0;
                s_pairing_mode = true;
                s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
            }
        }

        nvs_copy = s_nvs;
        xSemaphoreGive(s_slots_mutex);
    }

    if (nvs_dirty) {
        save_slots_nvs(&nvs_copy);
    }

    for (int k = 0; k < num_peers; k++) {
        if (!peer_matches_any_occupied_slot(&peers[k], &nvs_copy)) {
            int del_rc = ble_store_util_delete_peer(&peers[k]);
            ESP_LOGI(TAG, "Removed orphaned NimBLE bond (rc=%d)", del_rc);
        }
    }
}

/* ---- GATT access callbacks ------------------------------------------------------------- */
static int append_str(struct os_mbuf *om, const char *str)
{
    int rc = os_mbuf_append(om, str, (uint16_t)strlen(str));
    return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int append_bytes(struct os_mbuf *om, const void *data, uint16_t len)
{
    int rc = os_mbuf_append(om, data, len);
    return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int dis_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    switch (ble_uuid_u16(ctxt->chr->uuid)) {
    case 0x2A29:
        return append_str(ctxt->om, "Desk Media");
    case 0x2A24:
        return append_str(ctxt->om, "DMC-PICO-02");
    case 0x2A26:
        return append_str(ctxt->om, "2.0.0");
    case 0x2A50:
        return append_bytes(ctxt->om, s_pnp_id, sizeof(s_pnp_id));
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static int bas_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return append_bytes(ctxt->om, &s_battery_level, sizeof(s_battery_level));
}

static int hid_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC) {
        if (ble_uuid_u16(ctxt->dsc->uuid) == 0x2908) {
            return append_bytes(ctxt->om, s_rep_ref, sizeof(s_rep_ref));
        }
        return BLE_ATT_ERR_UNLIKELY;
    }

    const uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    switch (uuid16) {
    case 0x2A4A:
        return (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
               ? append_bytes(ctxt->om, s_hid_info, sizeof(s_hid_info))
               : BLE_ATT_ERR_UNLIKELY;
    case 0x2A4B:
        return (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
               ? append_bytes(ctxt->om, s_hid_report_map, sizeof(s_hid_report_map))
               : BLE_ATT_ERR_UNLIKELY;
    case 0x2A4D:
        return (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
               ? append_bytes(ctxt->om, &s_last_report, sizeof(s_last_report))
               : BLE_ATT_ERR_UNLIKELY;
    case 0x2A4E:
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            return append_bytes(ctxt->om, &s_protocol_mode, sizeof(s_protocol_mode));
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint8_t mode = 0;
            uint16_t len = 0;
            if (ble_hs_mbuf_to_flat(ctxt->om, &mode, sizeof(mode), &len) != 0 || len != 1) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            s_protocol_mode = mode;
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;
    case 0x2A4C:
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint8_t cmd = 0;
            uint16_t len = 0;
            if (ble_hs_mbuf_to_flat(ctxt->om, &cmd, sizeof(cmd), &len) != 0 || len != 1) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static struct ble_gatt_dsc_def s_hid_report_dscs[] = {
    {
        .uuid = &s_uuid_dsc_rep_ref.u,
        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
        .access_cb = hid_access_cb,
    },
    { 0 },
};

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_svc_dis.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &s_uuid_chr_mfg.u,    .access_cb = dis_access_cb, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = &s_uuid_chr_model.u,  .access_cb = dis_access_cb, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = &s_uuid_chr_fw_rev.u, .access_cb = dis_access_cb, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = &s_uuid_chr_pnp_id.u, .access_cb = dis_access_cb, .flags = BLE_GATT_CHR_F_READ },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_svc_bas.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_uuid_chr_batt.u,
                .access_cb = bas_access_cb,
                .val_handle = &s_bas_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_svc_hid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &s_uuid_chr_hid_info.u, .access_cb = hid_access_cb, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC },
            { .uuid = &s_uuid_chr_rep_map.u,  .access_cb = hid_access_cb, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC },
            { .uuid = &s_uuid_chr_ctrl_pt.u,  .access_cb = hid_access_cb, .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC },
            {
                .uuid = &s_uuid_chr_proto.u,
                .access_cb = hid_access_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_WRITE_ENC,
            },
            {
                .uuid = &s_uuid_chr_report.u,
                .access_cb = hid_access_cb,
                .val_handle = &s_report_handle,
                .descriptors = s_hid_report_dscs,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ_ENC,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ---- Slot Advertising & Peer Name Discovery -------------------------------------------- */
static void apply_current_adv(void)
{
    uint8_t slot = 0;
    uint8_t gen = 0;
    bool pairing = false;

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        if (!s_stack_synced || s_link_up) {
            xSemaphoreGive(s_slots_mutex);
            return;
        }
        slot = s_nvs.active_slot;
        gen = s_nvs.slots[slot].gen;
        pairing = s_pairing_mode;
        xSemaphoreGive(s_slots_mutex);
    }

    int stop_rc = ble_gap_adv_stop();
    if (stop_rc != 0 && stop_rc != BLE_HS_EALREADY) {
        ESP_LOGD(TAG, "ble_gap_adv_stop rc=%d", stop_rc);
    }

    uint8_t addr[6];
    compute_slot_addr(slot, gen, addr);
    int rc = ble_hs_id_set_rnd(addr);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_set_rnd failed for slot=%u gen=%u: rc=%d", slot, gen, rc);
        return;
    }

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = pairing ? (BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP)
                           : BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &s_uuid_svc_hid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.appearance = BLE_APPEARANCE_GENERIC_HID;
    fields.appearance_is_present = 1;

    const char *name = CONFIG_DMC_BLE_DEVICE_NAME;
    fields.name = (uint8_t *)name;
    fields.name_len = (uint8_t)strlen(name);
    fields.name_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = pairing ? BLE_GAP_DISC_MODE_GEN : BLE_GAP_DISC_MODE_NON;
    adv_params.itvl_min = BLE_GAP_ADV_ITVL_MS(25);
    adv_params.itvl_max = BLE_GAP_ADV_ITVL_MS(45);

    rc = ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER, &adv_params, gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed (slot=%u pairing=%d): rc=%d", slot, (int)pairing, rc);
    } else {
        ESP_LOGI(TAG, "Advertising slot %u (%s) addr=%02x:%02x:%02x:%02x:%02x:%02x",
                 (unsigned)slot, pairing ? "PAIRING" : "RECONNECT",
                 addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    }
}

static void ams_post_cb(uint8_t kind)
{
    if (kind == BLE_AMS_POST_EA_NEXT) {
        post_ctrl_cmd(BLE_CMD_AMS_EA_NEXT, 0);
    } else if (kind == BLE_AMS_POST_TICK) {
        post_ctrl_cmd(BLE_CMD_AMS_TICK, 0);
    }
}

static void maybe_kickoff_ams(uint16_t conn_handle)
{
    bool start = false;
    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_ams_kickoff_pending && s_connected && conn_handle == s_conn_handle) {
            s_ams_kickoff_pending = false;
            start = true;
        }
        xSemaphoreGive(s_slots_mutex);
    }
    if (start) {
        post_ctrl_cmd(BLE_CMD_AMS_START, 0);
    }
}

static int on_peer_name_cb(uint16_t conn_handle,
                           const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr,
                           void *arg)
{
    (void)arg;
    if (error == NULL || error->status != 0 || attr == NULL || attr->om == NULL) {
        maybe_kickoff_ams(conn_handle);
        return 0;
    }

    uint8_t raw[64];
    uint16_t len = OS_MBUF_PKTLEN(attr->om);
    if (len == 0) {
        return 0;
    }
    if (len >= sizeof(raw)) {
        len = sizeof(raw) - 1;
    }
    if (ble_hs_mbuf_to_flat(attr->om, raw, len, NULL) != 0) {
        return 0;
    }
    raw[len] = '\0';

    char clean[BLE_HID_SLOT_NAME_LEN];
    sanitize_device_name((const char *)raw, clean, sizeof(clean));
    if (clean[0] == '\0') {
        return 0;
    }

    bool updated = false;
    ble_hid_status_t snap;
    ble_hid_slots_cb_t sl_cb = NULL;
    void *sl_ctx = NULL;

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_connected && conn_handle == s_conn_handle &&
            s_nvs.active_slot < BLE_HID_MAX_SLOTS &&
            s_nvs.slots[s_nvs.active_slot].occupied &&
            s_name_src[s_nvs.active_slot] < 2U) {
            if (strcmp(s_nvs.slots[s_nvs.active_slot].name, clean) != 0) {
                strlcpy(s_nvs.slots[s_nvs.active_slot].name, clean, BLE_HID_SLOT_NAME_LEN);
                s_name_src[s_nvs.active_slot] = 1;
                updated = true;
                build_status_locked(&snap);
                sl_cb = s_slots_cb;
                sl_ctx = s_slots_ctx;
            }
        }
        xSemaphoreGive(s_slots_mutex);
    }

    if (updated) {
        ESP_LOGI(TAG, "Discovered peer GAP name: '%s'", clean);
        post_ctrl_cmd(BLE_CMD_SAVE_NVS, 0);
        dispatch_callbacks(NULL, NULL, false, 0, sl_cb, sl_ctx, true, &snap);
    }
    maybe_kickoff_ams(conn_handle);
    return 1;
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            uint16_t h = event->connect.conn_handle;
            set_adv_backoff_timer(false);
            stop_conn_timers();
            s_protocol_mode = 0x01;

            int find_rc = ble_gap_conn_find(h, &desc);
            bool enc = (find_rc == 0 && desc.sec_state.encrypted != 0);

            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                s_conn_handle = h;
                s_link_up = true;
                s_connected = enc;
                s_ams_kickoff_pending = false;
                xSemaphoreGive(s_slots_mutex);
            }

            if (find_rc == 0) {
                const uint8_t *a = desc.peer_id_addr.val;
                ESP_LOGI(TAG, "Connected: handle=%u peer=%02x:%02x:%02x:%02x:%02x:%02x enc=%u",
                         h, a[5], a[4], a[3], a[2], a[1], a[0], desc.sec_state.encrypted);
            }
            if (enc) {
                emit_status_update(true);
                set_peer_name_timer(true);
            } else if (find_rc == 0) {
                set_sec_req_timer(true);
            }
        } else {
            stop_conn_timers();
            ESP_LOGW(TAG, "Connect failed: status=%d", event->connect.status);
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                s_link_up = false;
                s_connected = false;
                s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                xSemaphoreGive(s_slots_mutex);
            }
            post_ctrl_cmd(BLE_CMD_RESYNC_ADV, 0);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        stop_conn_timers();
        ESP_LOGI(TAG, "Disconnected: reason=0x%02x", event->disconnect.reason);
        bool was_encrypted = false;
        uint8_t fail_cnt = 0;
        if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
            was_encrypted = s_connected;
            fail_cnt = s_enc_fail_count;
            s_link_up = false;
            s_connected = false;
            s_ams_kickoff_pending = false;
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            xSemaphoreGive(s_slots_mutex);
        }
        ble_ams_on_disconnect();
        if (was_encrypted) {
            emit_status_update(true);
        }
        if (fail_cnt >= 2U) {
            ESP_LOGW(TAG, "Backing off advertising for %u ms after %u auth failure(s)",
                     (unsigned)BLE_AUTH_FAIL_BACKOFF_MS, (unsigned)fail_cnt);
            set_adv_backoff_timer(true);
        } else {
            post_ctrl_cmd(BLE_CMD_RESYNC_ADV, 0);
        }
        return 0;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (!s_link_up) {
            post_ctrl_cmd(BLE_CMD_RESYNC_ADV, 0);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        set_sec_req_timer(false);
        if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
            ESP_LOGI(TAG, "Encryption change: status=%d encrypted=%u bonded=%u key_size=%u",
                     event->enc_change.status, desc.sec_state.encrypted,
                     desc.sec_state.bonded, desc.sec_state.key_size);
            if (event->enc_change.status == 0 && desc.sec_state.encrypted) {
                bool changed = false;
                bool was_connected = false;
                if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                    was_connected = s_connected;
                    s_connected = true;
                    s_enc_fail_count = 0;
                    uint8_t slot = s_nvs.active_slot;
                    if (slot < BLE_HID_MAX_SLOTS) {
                        ble_slot_nvs_entry_t *ent = &s_nvs.slots[slot];
                        bool was_pairing = s_pairing_mode;

                        if (desc.sec_state.bonded && (!ent->occupied || was_pairing)) {
                            s_pairing_mode = false;
                            s_pairing_remaining_s = 0;
                            s_nvs.seq_counter++;
                            ent->occupied = 1;
                            ent->peer_addr_type = desc.peer_id_addr.type;
                            memcpy(ent->peer_addr, desc.peer_id_addr.val, 6);
                            if (ent->name[0] == '\0') {
                                snprintf(ent->name, sizeof(ent->name), "Device %u", (unsigned)(slot + 1U));
                                s_name_src[slot] = 0;
                            }
                            /* Deduplicate any stale slot carrying the same peer identity address */
                            for (uint8_t j = 0; j < BLE_HID_MAX_SLOTS; j++) {
                                if (j != slot && s_nvs.slots[j].occupied &&
                                    peer_addr_matches_slot(&desc.peer_id_addr,
                                                           s_nvs.slots[j].peer_addr_type,
                                                           s_nvs.slots[j].peer_addr)) {
                                    s_nvs.slots[j].occupied = 0;
                                    s_nvs.slots[j].gen++;
                                    s_nvs.slots[j].name[0] = '\0';
                                    s_name_src[j] = 0;
                                }
                            }
                            ent->last_used_seq = s_nvs.seq_counter;
                            changed = true;
                        } else if (ent->occupied) {
                            s_pairing_mode = false;
                            s_pairing_remaining_s = 0;
                            s_nvs.seq_counter++;
                            if (ent->last_used_seq != s_nvs.seq_counter) {
                                changed = true;
                            }
                            ent->last_used_seq = s_nvs.seq_counter;
                        }
                    }
                    xSemaphoreGive(s_slots_mutex);
                }

                if (changed) {
                    post_ctrl_cmd(BLE_CMD_BOND_SAVED, 0);
                }
                emit_status_update(!was_connected);
                set_peer_name_timer(true);
            } else if (event->enc_change.status != 0) {
                uint8_t slot = BLE_HID_MAX_SLOTS;
                uint8_t fails = 0;
                if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                    if (s_enc_fail_count < 10U) {
                        s_enc_fail_count++;
                    }
                    fails = s_enc_fail_count;
                    slot = s_nvs.active_slot;
                    xSemaphoreGive(s_slots_mutex);
                }
                ESP_LOGW(TAG, "Encryption failed on slot %u: status=0x%x (fails=%u)",
                         (unsigned)slot, (unsigned)event->enc_change.status, (unsigned)fails);
            }
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU updated: handle=%u mtu=%u",
                 event->mtu.conn_handle, event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "Subscribe: attr=%u notify=%u reason=%u",
                 event->subscribe.attr_handle, event->subscribe.cur_notify, event->subscribe.reason);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
        ble_ams_on_notify_rx(event);
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
            ESP_LOGW(TAG, "Deleted stale bond; retrying pairing");
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    default:
        return 0;
    }
}

/* ---- Core-0 Control Worker Task -------------------------------------------------------- */
static void terminate_conn_or_adv(bool was_connected, uint16_t conn)
{
    if (was_connected && conn != BLE_HS_CONN_HANDLE_NONE) {
        int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        if (rc == 0) {
            /* DISCONNECT event will trigger BLE_CMD_RESYNC_ADV with the new slot/mode. */
            return;
        }
    }
    apply_current_adv();
}

static void handle_cancel_pairing(void)
{
    set_pairing_timer(false);
    set_adv_backoff_timer(false);
    stop_conn_timers();

    bool need_adv = false;
    ble_slots_nvs_t nvs_copy;
    bool have_save = false;

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        s_enc_fail_count = 0;
        if (count_occupied_locked() == 0U) {
            s_pairing_mode = true;
            s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
            s_nvs.active_slot = 0;
            xSemaphoreGive(s_slots_mutex);
            set_pairing_timer(true);
            emit_status_update(true);
            apply_current_adv();
            return;
        }
        s_pairing_mode = false;
        s_pairing_remaining_s = 0;
        uint8_t target = (s_prev_active_slot < BLE_HID_MAX_SLOTS && s_nvs.slots[s_prev_active_slot].occupied)
                             ? s_prev_active_slot
                             : find_mru_slot_locked();
        if (target < BLE_HID_MAX_SLOTS && s_nvs.active_slot != target) {
            s_nvs.active_slot = target;
            nvs_copy = s_nvs;
            have_save = true;
        }
        need_adv = !s_link_up;
        xSemaphoreGive(s_slots_mutex);
    }

    if (have_save) {
        save_slots_nvs(&nvs_copy);
    }
    emit_status_update(true);
    if (need_adv) {
        apply_current_adv();
    }
}

static void ble_ctrl_task(void *arg)
{
    (void)arg;
    ble_ctrl_msg_t msg;

    for (;;) {
        if (xQueueReceive(s_cmd_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (msg.cmd) {
        case BLE_CMD_SELECT_SLOT: {
            if (msg.slot_id >= BLE_HID_MAX_SLOTS) {
                break;
            }
            set_pairing_timer(false);
            set_adv_backoff_timer(false);
            stop_conn_timers();

            bool ok = false;
            bool was_link_up = false;
            bool was_enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            ble_slots_nvs_t nvs_copy;

            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_nvs.slots[msg.slot_id].occupied) {
                    s_enc_fail_count = 0;
                    was_link_up = s_link_up;
                    was_enc = s_connected;
                    conn = s_conn_handle;
                    s_pairing_mode = false;
                    s_pairing_remaining_s = 0;
                    s_nvs.active_slot = msg.slot_id;
                    s_nvs.seq_counter++;
                    s_nvs.slots[msg.slot_id].last_used_seq = s_nvs.seq_counter;
                    nvs_copy = s_nvs;
                    ok = true;
                }
                xSemaphoreGive(s_slots_mutex);
            }
            if (!ok) {
                break;
            }
            save_slots_nvs(&nvs_copy);
            emit_status_update(!was_enc);
            terminate_conn_or_adv(was_link_up, conn);
            break;
        }

        case BLE_CMD_START_PAIRING: {
            set_adv_backoff_timer(false);
            stop_conn_timers();

            bool started = false;
            bool was_link_up = false;
            bool was_enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            ble_slots_nvs_t nvs_copy;

            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                uint8_t free_slot = find_free_slot_locked();
                if (free_slot < BLE_HID_MAX_SLOTS) {
                    s_enc_fail_count = 0;
                    was_link_up = s_link_up;
                    was_enc = s_connected;
                    conn = s_conn_handle;
                    s_prev_active_slot = (s_nvs.slots[s_nvs.active_slot].occupied)
                                             ? s_nvs.active_slot
                                             : find_mru_slot_locked();
                    s_nvs.slots[free_slot].gen++;
                    s_nvs.slots[free_slot].name[0] = '\0';
                    s_name_src[free_slot] = 0;
                    s_nvs.active_slot = free_slot;
                    s_pairing_mode = true;
                    s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
                    nvs_copy = s_nvs;
                    started = true;
                }
                xSemaphoreGive(s_slots_mutex);
            }
            if (!started) {
                break;
            }
            save_slots_nvs(&nvs_copy);
            set_pairing_timer(true);
            emit_status_update(!was_enc);
            terminate_conn_or_adv(was_link_up, conn);
            break;
        }

        case BLE_CMD_CANCEL_PAIRING:
            handle_cancel_pairing();
            break;

        case BLE_CMD_PAIRING_TICK: {
            bool expired = false;
            bool notify = false;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                if (!s_pairing_mode || s_connected) {
                    xSemaphoreGive(s_slots_mutex);
                    set_pairing_timer(false);
                    break;
                }
                if (s_pairing_remaining_s > 1U) {
                    s_pairing_remaining_s--;
                    notify = true;
                } else {
                    expired = true;
                }
                xSemaphoreGive(s_slots_mutex);
            }
            if (expired) {
                handle_cancel_pairing();
            } else if (notify) {
                emit_status_update(false);
            }
            break;
        }

        case BLE_CMD_FORGET_SLOT: {
            if (msg.slot_id >= BLE_HID_MAX_SLOTS) {
                break;
            }
            set_adv_backoff_timer(false);

            bool had_peer = false;
            ble_addr_t del_addr = { 0 };
            bool touched_active = false;
            bool was_link_up_on_slot = false;
            bool was_enc = false;
            bool need_adv = false;
            bool start_pair = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            ble_slots_nvs_t nvs_copy;

            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                was_enc = s_connected;
                ble_slot_nvs_entry_t *ent = &s_nvs.slots[msg.slot_id];
                if (ent->occupied) {
                    del_addr.type = ent->peer_addr_type;
                    memcpy(del_addr.val, ent->peer_addr, 6);
                    had_peer = true;
                }
                ent->occupied = 0;
                ent->gen++;
                ent->last_used_seq = 0;
                ent->name[0] = '\0';
                s_name_src[msg.slot_id] = 0;

                if (s_nvs.active_slot == msg.slot_id) {
                    touched_active = true;
                    s_enc_fail_count = 0;
                    was_link_up_on_slot = s_link_up;
                    conn = s_conn_handle;
                    uint8_t next = find_mru_slot_locked();
                    if (next < BLE_HID_MAX_SLOTS) {
                        s_nvs.active_slot = next;
                        s_pairing_mode = false;
                        s_pairing_remaining_s = 0;
                    } else {
                        s_nvs.active_slot = 0;
                        s_pairing_mode = true;
                        s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
                        start_pair = true;
                    }
                    need_adv = !was_link_up_on_slot;
                }
                nvs_copy = s_nvs;
                xSemaphoreGive(s_slots_mutex);
            }

            if (had_peer) {
                int rc = ble_store_util_delete_peer(&del_addr);
                ESP_LOGI(TAG, "Forgot slot %u (delete_peer rc=%d)", (unsigned)msg.slot_id, rc);
            }
            save_slots_nvs(&nvs_copy);
            if (touched_active) {
                set_pairing_timer(start_pair);
                stop_conn_timers();
            }
            emit_status_update(!was_enc);

            if (was_link_up_on_slot) {
                terminate_conn_or_adv(true, conn);
            } else if (need_adv) {
                apply_current_adv();
            }
            break;
        }

        case BLE_CMD_RESYNC_ADV: {
            bool start_timer = false;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_pairing_mode && !s_link_up) {
                    if (s_pairing_remaining_s == 0U) {
                        s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
                    }
                    start_timer = true;
                }
                xSemaphoreGive(s_slots_mutex);
            }
            set_pairing_timer(start_timer);
            apply_current_adv();
            break;
        }

        case BLE_CMD_SEC_INITIATE: {
            bool link_up = false;
            bool enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                link_up = s_link_up;
                enc = s_connected;
                conn = s_conn_handle;
                xSemaphoreGive(s_slots_mutex);
            }
            if (link_up && !enc && conn != BLE_HS_CONN_HANDLE_NONE) {
                struct ble_gap_conn_desc desc;
                if (ble_gap_conn_find(conn, &desc) == 0 && !desc.sec_state.encrypted) {
                    int sec_rc = ble_gap_security_initiate(conn);
                    if (sec_rc != 0 && sec_rc != BLE_HS_EALREADY) {
                        ESP_LOGW(TAG, "ble_gap_security_initiate rc=%d", sec_rc);
                    }
                }
            }
            break;
        }

        case BLE_CMD_READ_PEER_NAME: {
            bool enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                enc = s_connected;
                conn = s_conn_handle;
                if (enc && conn != BLE_HS_CONN_HANDLE_NONE) {
                    s_ams_kickoff_pending = true;
                }
                xSemaphoreGive(s_slots_mutex);
            }
            if (enc && conn != BLE_HS_CONN_HANDLE_NONE) {
                int rc = ble_gattc_read_by_uuid(conn, 0x0001, 0xFFFF,
                                                &s_uuid_chr_gap_name.u,
                                                on_peer_name_cb, NULL);
                if (rc != 0) {
                    ESP_LOGD(TAG, "ble_gattc_read_by_uuid(0x2A00) rc=%d", rc);
                    maybe_kickoff_ams(conn);
                }
            }
            break;
        }

        case BLE_CMD_AMS_START: {
            bool enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                enc = s_connected;
                conn = s_conn_handle;
                xSemaphoreGive(s_slots_mutex);
            }
            if (enc && conn != BLE_HS_CONN_HANDLE_NONE) {
                ble_ams_start(conn);
            }
            break;
        }

        case BLE_CMD_AMS_EA_NEXT:
            ble_ams_process_ea_next();
            break;

        case BLE_CMD_AMS_TICK:
            ble_ams_process_tick();
            break;

        case BLE_CMD_BOND_SAVED:
        case BLE_CMD_SAVE_NVS: {
            if (msg.cmd == BLE_CMD_BOND_SAVED) {
                set_pairing_timer(false);
            }
            ble_slots_nvs_t nvs_copy;
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                nvs_copy = s_nvs;
                xSemaphoreGive(s_slots_mutex);
                save_slots_nvs(&nvs_copy);
            }
            break;
        }

        case BLE_CMD_CLEAR_ALL: {
            set_adv_backoff_timer(false);
            stop_conn_timers();

            bool was_link_up = false;
            bool was_enc = false;
            uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
            ble_slots_nvs_t nvs_copy;

            (void)ble_store_clear();
            if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
                s_enc_fail_count = 0;
                was_link_up = s_link_up;
                was_enc = s_connected;
                conn = s_conn_handle;
                for (uint8_t i = 0; i < BLE_HID_MAX_SLOTS; i++) {
                    s_nvs.slots[i].occupied = 0;
                    s_nvs.slots[i].gen++;
                    s_nvs.slots[i].last_used_seq = 0;
                    s_nvs.slots[i].name[0] = '\0';
                    s_name_src[i] = 0;
                }
                s_nvs.active_slot = 0;
                s_pairing_mode = true;
                s_pairing_remaining_s = BLE_PAIRING_TIMEOUT_S;
                nvs_copy = s_nvs;
                xSemaphoreGive(s_slots_mutex);
            }
            save_slots_nvs(&nvs_copy);
            set_pairing_timer(true);
            emit_status_update(!was_enc);
            terminate_conn_or_adv(was_link_up, conn);
            break;
        }
        }
    }
}

/* ---- NimBLE Host Callbacks & Tasks ----------------------------------------------------- */
static void on_stack_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE stack reset: reason=%d", reason);
    set_pairing_timer(false);
    set_adv_backoff_timer(false);
    stop_conn_timers();
    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        s_stack_synced = false;
        s_link_up = false;
        s_connected = false;
        s_ams_kickoff_pending = false;
        s_enc_fail_count = 0;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        xSemaphoreGive(s_slots_mutex);
    }
    ble_ams_on_disconnect();
    emit_status_update(true);
}

static void on_stack_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: rc=%d", rc);
        return;
    }

    uint8_t pub_type = 0;
    rc = ble_hs_id_infer_auto(0, &pub_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: rc=%d", rc);
        return;
    }

    if (s_need_clear_legacy_bonds) {
        s_need_clear_legacy_bonds = false;
        (void)ble_store_clear();
        ble_slots_nvs_t nvs_copy;
        if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_copy = s_nvs;
            xSemaphoreGive(s_slots_mutex);
            save_slots_nvs(&nvs_copy);
        }
    }

    reconcile_slots_with_store();

    uint8_t base_mac[6] = { 0 };
    if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, base_mac, NULL) != 0) {
        (void)ble_hs_id_copy_addr(pub_type, base_mac, NULL);
    }

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        memcpy(s_base_mac, base_mac, sizeof(s_base_mac));
        s_stack_synced = true;
        xSemaphoreGive(s_slots_mutex);
    }

    ESP_LOGI(TAG, "BLE synced (base=%02x:%02x:%02x:%02x:%02x:%02x, multi-slot Static Random MAC)",
             base_mac[5], base_mac[4], base_mac[3], base_mac[2], base_mac[1], base_mac[0]);

    emit_status_update(true);
    post_ctrl_cmd(BLE_CMD_RESYNC_ADV, 0);
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---- Non-blocking HID report TX worker ------------------------------------------------- */
static int send_report(uint16_t conn_handle, uint8_t value)
{
    s_last_report = value;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&value, sizeof(value));
    if (om == NULL) {
        return BLE_HS_ENOMEM;
    }
    return ble_gatts_notify_custom(conn_handle, s_report_handle, om);
}

static void hid_tx_task(void *arg)
{
    (void)arg;
    ble_hid_key_t key = 0;

    for (;;) {
        if (xQueueReceive(s_key_queue, &key, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        uint16_t conn = s_conn_handle;
        if (!s_connected || conn == BLE_HS_CONN_HANDLE_NONE) {
            ESP_LOGW(TAG, "Dropping key 0x%02x (not connected)", (unsigned)key);
            continue;
        }

        int rc = send_report(conn, (uint8_t)key);
        if (rc != 0) {
            ESP_LOGW(TAG, "Key down notify failed: key=0x%02x rc=%d", (unsigned)key, rc);
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(CONFIG_DMC_BLE_KEY_HOLD_MS));

        conn = s_conn_handle;
        if (s_connected && conn != BLE_HS_CONN_HANDLE_NONE) {
            rc = send_report(conn, 0x00);
            if (rc != 0) {
                ESP_LOGW(TAG, "Key up notify failed: rc=%d", rc);
            }
        }
    }
}

/* ---- Public API ------------------------------------------------------------------------ */
esp_err_t ble_hid_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_slots_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_slots_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc");

    load_slots_nvs();

    s_key_queue = xQueueCreate(BLE_HID_TX_QUEUE_LEN, sizeof(ble_hid_key_t));
    ESP_RETURN_ON_FALSE(s_key_queue != NULL, ESP_ERR_NO_MEM, TAG, "key queue alloc");

    s_cmd_queue = xQueueCreate(BLE_CTRL_QUEUE_LEN, sizeof(ble_ctrl_msg_t));
    ESP_RETURN_ON_FALSE(s_cmd_queue != NULL, ESP_ERR_NO_MEM, TAG, "cmd queue alloc");

    ESP_RETURN_ON_ERROR(ble_ams_init(ams_post_cb), TAG, "ble_ams_init");

    const struct {
        esp_timer_cb_t      cb;
        const char         *name;
        esp_timer_handle_t *out;
    } k_timers[] = {
        { pairing_timer_cb,     "ble_pair_tmr", &s_pair_timer },
        { adv_backoff_timer_cb, "ble_adv_bo",   &s_adv_backoff_timer },
        { sec_req_timer_cb,     "ble_sec_req",  &s_sec_req_timer },
        { peer_name_timer_cb,   "ble_peer_nm",  &s_peer_name_timer },
    };
    for (size_t i = 0; i < sizeof(k_timers) / sizeof(k_timers[0]); i++) {
        const esp_timer_create_args_t args = {
            .callback = k_timers[i].cb,
            .name = k_timers[i].name,
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&args, k_timers[i].out), TAG,
                            "%s timer create", k_timers[i].name);
    }

    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble_port_init");

    /* Just-Works LE Secure Connections; omit local IRK distribution so per-slot MACs stay isolated */
    ble_hs_cfg.reset_cb = on_stack_reset;
    ble_hs_cfg.sync_cb = on_stack_sync;
    ble_hs_cfg.store_status_cb = ble_hid_store_status_cb;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_svc_gap_device_name_set(CONFIG_DMC_BLE_DEVICE_NAME);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "gap device name set rc=%d", rc);
    rc = ble_svc_gap_device_appearance_set(BLE_APPEARANCE_GENERIC_HID);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "gap appearance set rc=%d", rc);

    rc = ble_gatts_count_cfg(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_count_cfg rc=%d", rc);
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_add_svcs rc=%d", rc);

    BaseType_t ok = xTaskCreatePinnedToCore(hid_tx_task, "ble_hid_tx", BLE_HID_TX_TASK_STACK,
                                            NULL, BLE_HID_TX_TASK_PRIO, NULL, BLE_HID_TX_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "hid_tx_task create");

    ok = xTaskCreatePinnedToCore(ble_ctrl_task, "ble_ctrl", BLE_CTRL_TASK_STACK,
                                 NULL, BLE_CTRL_TASK_PRIO, NULL, BLE_CTRL_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "ble_ctrl_task create");

    nimble_port_freertos_init(nimble_host_task);

    s_inited = true;
    emit_status_update(false);
    ESP_LOGI(TAG, "NimBLE HOGP Consumer Control initialized (4-slot Multi-Host Static MAC)");
    return ESP_OK;
}

void ble_hid_register_state_cb(ble_hid_state_cb_t cb, void *ctx)
{
    if (s_slots_mutex != NULL && xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        s_state_cb = cb;
        s_state_ctx = ctx;
        xSemaphoreGive(s_slots_mutex);
    } else {
        s_state_cb = cb;
        s_state_ctx = ctx;
    }
}

void ble_hid_register_slots_cb(ble_hid_slots_cb_t cb, void *ctx)
{
    ble_hid_status_t snap;
    bool have = false;
    if (s_slots_mutex != NULL && xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        s_slots_cb = cb;
        s_slots_ctx = ctx;
        if (s_inited) {
            build_status_locked(&snap);
            have = true;
        }
        xSemaphoreGive(s_slots_mutex);
    } else {
        s_slots_cb = cb;
        s_slots_ctx = ctx;
    }
    if (have && cb != NULL) {
        cb(&snap, ctx);
    }
}

bool ble_hid_is_connected(void)
{
    return s_connected;
}

void ble_hid_get_status(ble_hid_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_slots_mutex != NULL && xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        build_status_locked(out);
        xSemaphoreGive(s_slots_mutex);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

esp_err_t ble_hid_send_key(ble_hid_key_t key)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(s_connected, ESP_ERR_INVALID_STATE, TAG, "not connected");

    if (xQueueSend(s_key_queue, &key, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t ble_hid_select_slot(uint8_t slot_id)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(slot_id < BLE_HID_MAX_SLOTS, ESP_ERR_INVALID_ARG, TAG, "invalid slot");

    bool occupied = false;
    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        occupied = (s_nvs.slots[slot_id].occupied != 0);
        xSemaphoreGive(s_slots_mutex);
    }
    ESP_RETURN_ON_FALSE(occupied, ESP_ERR_NOT_FOUND, TAG, "slot empty");

    ble_ctrl_msg_t msg = { .cmd = BLE_CMD_SELECT_SLOT, .slot_id = slot_id };
    return (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ble_hid_start_pairing(void)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    bool has_free = false;
    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        has_free = (find_free_slot_locked() < BLE_HID_MAX_SLOTS);
        xSemaphoreGive(s_slots_mutex);
    }
    if (!has_free) {
        return ESP_ERR_NO_MEM;
    }

    ble_ctrl_msg_t msg = { .cmd = BLE_CMD_START_PAIRING, .slot_id = 0 };
    return (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ble_hid_cancel_pairing(void)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ble_ctrl_msg_t msg = { .cmd = BLE_CMD_CANCEL_PAIRING, .slot_id = 0 };
    return (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ble_hid_forget_slot(uint8_t slot_id)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(slot_id < BLE_HID_MAX_SLOTS, ESP_ERR_INVALID_ARG, TAG, "invalid slot");

    ble_ctrl_msg_t msg = { .cmd = BLE_CMD_FORGET_SLOT, .slot_id = slot_id };
    return (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void ble_hid_set_active_slot_name(const char *name)
{
    if (!s_inited || name == NULL || name[0] == '\0') {
        return;
    }

    char clean[BLE_HID_SLOT_NAME_LEN];
    sanitize_device_name(name, clean, sizeof(clean));
    if (clean[0] == '\0') {
        return;
    }

    bool changed = false;
    ble_hid_status_t snap;
    ble_hid_slots_cb_t sl_cb = NULL;
    void *sl_ctx = NULL;

    if (xSemaphoreTake(s_slots_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_connected && s_nvs.active_slot < BLE_HID_MAX_SLOTS &&
            s_nvs.slots[s_nvs.active_slot].occupied) {
            if (strcmp(s_nvs.slots[s_nvs.active_slot].name, clean) != 0) {
                strlcpy(s_nvs.slots[s_nvs.active_slot].name, clean, BLE_HID_SLOT_NAME_LEN);
                s_name_src[s_nvs.active_slot] = 2;
                changed = true;
                build_status_locked(&snap);
                sl_cb = s_slots_cb;
                sl_ctx = s_slots_ctx;
            } else {
                s_name_src[s_nvs.active_slot] = 2;
            }
        }
        xSemaphoreGive(s_slots_mutex);
    }

    if (changed) {
        ESP_LOGI(TAG, "Updated active slot name from companion host: '%s'", clean);
        post_ctrl_cmd(BLE_CMD_SAVE_NVS, 0);
        dispatch_callbacks(NULL, NULL, false, 0, sl_cb, sl_ctx, true, &snap);
    }
}

esp_err_t ble_hid_clear_bonds(void)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ble_ctrl_msg_t msg = { .cmd = BLE_CMD_CLEAR_ALL, .slot_id = 0 };
    return (xQueueSend(s_cmd_queue, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void ble_hid_register_ams_callbacks(ble_ams_update_cb_t on_update, ble_ams_link_cb_t on_link, void *ctx)
{
    ble_ams_register_callbacks(on_update, on_link, ctx);
}

bool ble_hid_ams_is_active(void)
{
    return ble_ams_is_active();
}
