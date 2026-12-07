#include "ble_ams_priv.h"

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "os/os_mbuf.h"

static const char *TAG = "ble_ams";

#define AMS_MAX_TIME_S        86399U
#define AMS_MAX_CHR_DEFS      8U
#define AMS_NOTIFY_FLAG_TRUNC 0x01U

/* AMS Entity & Attribute IDs */
#define AMS_ENTITY_PLAYER     0x00U
#define AMS_PLAYER_NAME       0x00U
#define AMS_PLAYER_PB_INFO    0x01U
#define AMS_PLAYER_VOLUME     0x02U

#define AMS_ENTITY_TRACK      0x02U
#define AMS_TRACK_ARTIST      0x00U
#define AMS_TRACK_ALBUM       0x01U
#define AMS_TRACK_TITLE       0x02U
#define AMS_TRACK_DURATION    0x03U

/* Pending extended Entity Attribute read bits */
#define AMS_EA_BIT_PLAYER_NAME (1U << 0)
#define AMS_EA_BIT_TRACK_TITLE (1U << 1)
#define AMS_EA_BIT_TRACK_ART   (1U << 2)

/* Apple Media Service (AMS) 128-bit UUIDs in NimBLE LSB-first byte order */
/* Service: 89D3502B-0F36-433A-8EF4-C502AD55F8DC */
static const ble_uuid128_t s_uuid_svc_ams = BLE_UUID128_INIT(
    0xDC, 0xF8, 0x55, 0xAD, 0x02, 0xC5, 0xF4, 0x8E,
    0x3A, 0x43, 0x36, 0x0F, 0x2B, 0x50, 0xD3, 0x89
);

/* Entity Update: 2F7CABCE-808D-411F-9A0C-BB92BA96C102 */
static const ble_uuid128_t s_uuid_chr_eu = BLE_UUID128_INIT(
    0x02, 0xC1, 0x96, 0xBA, 0x92, 0xBB, 0x0C, 0x9A,
    0x1F, 0x41, 0x8D, 0x80, 0xCE, 0xAB, 0x7C, 0x2F
);

/* Entity Attribute: C6B2F38C-23AB-46D8-A6AB-A3A870BBD5D7 */
static const ble_uuid128_t s_uuid_chr_ea = BLE_UUID128_INIT(
    0xD7, 0xD5, 0xBB, 0x70, 0xA8, 0xA3, 0xAB, 0xA6,
    0xD8, 0x46, 0xAB, 0x23, 0x8C, 0xF3, 0xB2, 0xC6
);

static const ble_uuid16_t s_uuid_dsc_cccd = BLE_UUID16_INIT(BLE_GATT_DSC_CLT_CFG_UUID16);

typedef enum {
    AMS_STATE_IDLE = 0,
    AMS_STATE_DISC_SVC,
    AMS_STATE_DISC_CHRS,
    AMS_STATE_DISC_DSCS,
    AMS_STATE_WRITE_CCCD,
    AMS_STATE_SUB_PLAYER,
    AMS_STATE_SUB_TRACK,
    AMS_STATE_READY,
} ams_fsm_state_t;

typedef struct {
    ams_fsm_state_t state;
    uint16_t        conn_handle;
    uint16_t        svc_start;
    uint16_t        svc_end;
    uint16_t        eu_val_handle;
    uint16_t        eu_end_handle;
    uint16_t        eu_cccd_handle;
    uint16_t        ea_val_handle;
    uint16_t        chr_defs[AMS_MAX_CHR_DEFS];
    uint8_t         chr_cnt;
    uint8_t         ea_pending_mask;
    bool            ea_busy;
    uint8_t         ea_cur_entity;
    uint8_t         ea_cur_attr;
    bool            active;
    ble_ams_state_t media;
} ams_ctx_t;

static SemaphoreHandle_t s_mutex;
static esp_timer_handle_t s_tick_timer;
static ble_ams_post_fn_t s_post_fn;
static ble_ams_update_cb_t s_on_update;
static ble_ams_link_cb_t s_on_link;
static void *s_cb_ctx;
static ams_ctx_t s_ams;

/* ---- Forward Declarations -------------------------------------------------------------- */
static int on_disc_svc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                          const struct ble_gatt_svc *service, void *arg);
static int on_disc_chr_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                          const struct ble_gatt_chr *chr, void *arg);
static int on_disc_dsc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                          uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg);
static int on_write_cccd_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg);
static int on_sub_player_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg);
static int on_sub_track_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg);
static int on_ea_write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr, void *arg);
static int on_ea_read_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg);

/* ---- Helpers --------------------------------------------------------------------------- */
static void reset_ams_locked(void)
{
    memset(&s_ams, 0, sizeof(s_ams));
    s_ams.state = AMS_STATE_IDLE;
    s_ams.conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_ams.media.volume_pct = -1;
}

static void tick_timer_cb(void *arg)
{
    (void)arg;
    if (s_post_fn != NULL) {
        s_post_fn(BLE_AMS_POST_TICK);
    }
}

static void update_tick_timer(bool run)
{
    if (s_tick_timer == NULL) {
        return;
    }
    if (run) {
        if (!esp_timer_is_active(s_tick_timer)) {
            (void)esp_timer_start_periodic(s_tick_timer, 1000000ULL);
        }
    } else {
        (void)esp_timer_stop(s_tick_timer);
    }
}

static bool contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static ble_ams_source_t classify_player_source(const char *player_name)
{
    if (contains_ci(player_name, "spotify")) {
        return BLE_AMS_SRC_SPOTIFY;
    }
    if (contains_ci(player_name, "youtube music") ||
        contains_ci(player_name, "ytmusic") ||
        contains_ci(player_name, "yt music")) {
        return BLE_AMS_SRC_YOUTUBE_MUSIC;
    }
    return BLE_AMS_SRC_NONE;
}

static uint32_t clamp_sec_float(const char *s, bool *valid)
{
    if (s == NULL || s[0] == '\0') {
        *valid = false;
        return 0;
    }
    char *endp = NULL;
    float f = strtof(s, &endp);
    if (endp == s || isnan(f) || isinf(f)) {
        *valid = false;
        return 0;
    }
    *valid = true;
    if (f <= 0.0f) {
        return 0;
    }
    if (f >= (float)AMS_MAX_TIME_S) {
        return AMS_MAX_TIME_S;
    }
    return (uint32_t)f;
}

static uint32_t apply_attr_value_locked(uint8_t entity, uint8_t attr, const char *val)
{
    uint32_t changed = 0;

    if (entity == AMS_ENTITY_PLAYER) {
        if (attr == AMS_PLAYER_NAME) {
            if (strncmp(s_ams.media.player_name, val, sizeof(s_ams.media.player_name) - 1) != 0) {
                strlcpy(s_ams.media.player_name, val, sizeof(s_ams.media.player_name));
            }
            ble_ams_source_t src = classify_player_source(s_ams.media.player_name);
            if (s_ams.media.source != src) {
                s_ams.media.source = src;
                changed |= BLE_AMS_F_TRACK;
            }
        } else if (attr == AMS_PLAYER_PB_INFO) {
            /* Format: "<state>,<rate>,<elapsed>" */
            const char *c1 = strchr(val, ',');
            const char *c2 = (c1 != NULL) ? strchr(c1 + 1, ',') : NULL;
            long st_num = strtol(val, NULL, 10);
            float rate_f = 0.0f;
            if (c1 != NULL) {
                char *endp = NULL;
                rate_f = strtof(c1 + 1, &endp);
                if (endp == c1 + 1 || isnan(rate_f) || isinf(rate_f)) {
                    rate_f = 0.0f;
                }
            }
            bool playing = (st_num == 1L && rate_f > 0.01f);
            if (s_ams.media.playing != playing) {
                s_ams.media.playing = playing;
                changed |= BLE_AMS_F_PLAYING;
            }

            if (c2 != NULL) {
                bool ok = false;
                uint32_t pos = clamp_sec_float(c2 + 1, &ok);
                if (ok) {
                    if (s_ams.media.duration_s > 0 && pos > s_ams.media.duration_s) {
                        pos = s_ams.media.duration_s;
                    }
                    if (s_ams.media.position_s != pos) {
                        s_ams.media.position_s = pos;
                        changed |= BLE_AMS_F_PROGRESS;
                    }
                }
            }
        } else if (attr == AMS_PLAYER_VOLUME) {
            char *endp = NULL;
            float vf = strtof(val, &endp);
            if (endp != val && !isnan(vf) && !isinf(vf)) {
                if (vf < 0.0f) {
                    vf = 0.0f;
                } else if (vf > 1.0f) {
                    vf = 1.0f;
                }
                int8_t pct = (int8_t)(vf * 100.0f + 0.5f);
                bool muted = (pct == 0);
                if (s_ams.media.volume_pct != pct) {
                    s_ams.media.volume_pct = pct;
                    changed |= BLE_AMS_F_VOLUME;
                }
                if (s_ams.media.muted != muted) {
                    s_ams.media.muted = muted;
                    changed |= BLE_AMS_F_MUTED;
                }
            }
        }
    } else if (entity == AMS_ENTITY_TRACK) {
        if (attr == AMS_TRACK_ARTIST) {
            if (strncmp(s_ams.media.artist, val, sizeof(s_ams.media.artist) - 1) != 0) {
                strlcpy(s_ams.media.artist, val, sizeof(s_ams.media.artist));
                changed |= BLE_AMS_F_TRACK;
            }
        } else if (attr == AMS_TRACK_TITLE) {
            if (strncmp(s_ams.media.title, val, sizeof(s_ams.media.title) - 1) != 0) {
                strlcpy(s_ams.media.title, val, sizeof(s_ams.media.title));
                changed |= BLE_AMS_F_TRACK;
            }
        } else if (attr == AMS_TRACK_DURATION) {
            bool ok = false;
            uint32_t dur = clamp_sec_float(val, &ok);
            if (!ok || dur == 0U) {
                if (s_ams.media.duration_s != 0U || s_ams.media.position_s != 0U) {
                    s_ams.media.duration_s = 0;
                    s_ams.media.position_s = 0;
                    changed |= BLE_AMS_F_PROGRESS;
                }
            } else {
                if (s_ams.media.duration_s != dur) {
                    s_ams.media.duration_s = dur;
                    changed |= BLE_AMS_F_PROGRESS;
                }
                if (s_ams.media.position_s > s_ams.media.duration_s) {
                    s_ams.media.position_s = s_ams.media.duration_s;
                    changed |= BLE_AMS_F_PROGRESS;
                }
            }
        }
    }

    return changed;
}

static void abort_discovery_to_idle(uint16_t conn_handle)
{
    if (s_mutex != NULL && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == BLE_HS_CONN_HANDLE_NONE || conn_handle == s_ams.conn_handle) {
            s_ams.state = AMS_STATE_IDLE;
        }
        xSemaphoreGive(s_mutex);
    }
}

/* ---- GATT Discovery & Subscription Chain ----------------------------------------------- */
static int on_disc_svc_cb(uint16_t conn_handle,
                          const struct ble_gatt_error *error,
                          const struct ble_gatt_svc *service,
                          void *arg)
{
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;

    if (status == 0 && service != NULL) {
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_SVC) {
                s_ams.svc_start = service->start_handle;
                s_ams.svc_end = service->end_handle;
            }
            xSemaphoreGive(s_mutex);
        }
        return 0;
    }

    if (status == BLE_HS_EDONE) {
        uint16_t start = 0;
        uint16_t end = 0;
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_SVC) {
                start = s_ams.svc_start;
                end = s_ams.svc_end;
                if (start != 0 && end >= start) {
                    s_ams.state = AMS_STATE_DISC_CHRS;
                } else {
                    s_ams.state = AMS_STATE_IDLE;
                }
            }
            xSemaphoreGive(s_mutex);
        }

        if (start == 0 || end < start) {
            ESP_LOGI(TAG, "AMS service not present (non-iOS peer)");
            return 0;
        }

        int rc = ble_gattc_disc_all_chrs(conn_handle, start, end, on_disc_chr_cb, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_gattc_disc_all_chrs rc=%d", rc);
            abort_discovery_to_idle(conn_handle);
        }
        return 0;
    }

    ESP_LOGD(TAG, "AMS svc discovery ended status=%d", status);
    abort_discovery_to_idle(conn_handle);
    return 0;
}

static int on_disc_chr_cb(uint16_t conn_handle,
                          const struct ble_gatt_error *error,
                          const struct ble_gatt_chr *chr,
                          void *arg)
{
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;

    if (status == 0 && chr != NULL) {
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_CHRS) {
                if (s_ams.chr_cnt < AMS_MAX_CHR_DEFS) {
                    s_ams.chr_defs[s_ams.chr_cnt++] = chr->def_handle;
                }
                if (ble_uuid_cmp(&chr->uuid.u, &s_uuid_chr_eu.u) == 0) {
                    s_ams.eu_val_handle = chr->val_handle;
                } else if (ble_uuid_cmp(&chr->uuid.u, &s_uuid_chr_ea.u) == 0) {
                    s_ams.ea_val_handle = chr->val_handle;
                }
            }
            xSemaphoreGive(s_mutex);
        }
        return 0;
    }

    if (status == BLE_HS_EDONE) {
        uint16_t eu_val = 0;
        uint16_t eu_end = 0;
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_CHRS) {
                eu_val = s_ams.eu_val_handle;
                uint16_t next_def = (s_ams.svc_end < 0xFFFFU) ? (uint16_t)(s_ams.svc_end + 1U) : 0xFFFFU;
                for (uint8_t i = 0; i < s_ams.chr_cnt; i++) {
                    if (s_ams.chr_defs[i] > eu_val && s_ams.chr_defs[i] < next_def) {
                        next_def = s_ams.chr_defs[i];
                    }
                }
                eu_end = (next_def > 0U && next_def - 1U <= s_ams.svc_end)
                             ? (uint16_t)(next_def - 1U)
                             : s_ams.svc_end;
                s_ams.eu_end_handle = eu_end;

                if (eu_val != 0 && eu_end >= eu_val) {
                    s_ams.state = AMS_STATE_DISC_DSCS;
                } else {
                    s_ams.state = AMS_STATE_IDLE;
                }
            }
            xSemaphoreGive(s_mutex);
        }

        if (eu_val == 0 || eu_end < eu_val) {
            ESP_LOGW(TAG, "AMS Entity Update characteristic missing");
            return 0;
        }

        int rc = ble_gattc_disc_all_dscs(conn_handle, eu_val, eu_end, on_disc_dsc_cb, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_gattc_disc_all_dscs rc=%d", rc);
            abort_discovery_to_idle(conn_handle);
        }
        return 0;
    }

    ESP_LOGW(TAG, "AMS chr discovery failed status=%d", status);
    abort_discovery_to_idle(conn_handle);
    return 0;
}

static int on_disc_dsc_cb(uint16_t conn_handle,
                          const struct ble_gatt_error *error,
                          uint16_t chr_val_handle,
                          const struct ble_gatt_dsc *dsc,
                          void *arg)
{
    (void)chr_val_handle;
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;

    if (status == 0 && dsc != NULL) {
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_DSCS &&
                ble_uuid_cmp(&dsc->uuid.u, &s_uuid_dsc_cccd.u) == 0) {
                s_ams.eu_cccd_handle = dsc->handle;
            }
            xSemaphoreGive(s_mutex);
        }
        return 0;
    }

    if (status == BLE_HS_EDONE) {
        uint16_t cccd = 0;
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_DISC_DSCS) {
                cccd = s_ams.eu_cccd_handle;
                s_ams.state = (cccd != 0) ? AMS_STATE_WRITE_CCCD : AMS_STATE_IDLE;
            }
            xSemaphoreGive(s_mutex);
        }

        if (cccd == 0) {
            ESP_LOGW(TAG, "AMS Entity Update CCCD missing");
            return 0;
        }

        static const uint8_t k_enable[2] = { 0x01, 0x00 };
        int rc = ble_gattc_write_flat(conn_handle, cccd, k_enable, sizeof(k_enable),
                                      on_write_cccd_cb, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "AMS CCCD write failed rc=%d", rc);
            abort_discovery_to_idle(conn_handle);
        }
        return 0;
    }

    ESP_LOGW(TAG, "AMS dsc discovery failed status=%d", status);
    abort_discovery_to_idle(conn_handle);
    return 0;
}

static int on_write_cccd_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr,
                            void *arg)
{
    (void)attr;
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;
    if (status != 0) {
        ESP_LOGW(TAG, "AMS CCCD write status=%d", status);
        abort_discovery_to_idle(conn_handle);
        return 0;
    }

    uint16_t eu_val = 0;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_WRITE_CCCD) {
            eu_val = s_ams.eu_val_handle;
            s_ams.state = AMS_STATE_SUB_PLAYER;
        }
        xSemaphoreGive(s_mutex);
    }
    if (eu_val == 0) {
        return 0;
    }

    /* Subscribe Player Entity: Name (0), PlaybackInfo (1), Volume (2) */
    static const uint8_t k_sub_player[] = {
        AMS_ENTITY_PLAYER, AMS_PLAYER_NAME, AMS_PLAYER_PB_INFO, AMS_PLAYER_VOLUME
    };
    int rc = ble_gattc_write_flat(conn_handle, eu_val, k_sub_player, sizeof(k_sub_player),
                                  on_sub_player_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "AMS subscribe player failed rc=%d", rc);
        abort_discovery_to_idle(conn_handle);
    }
    return 0;
}

static int on_sub_player_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr,
                            void *arg)
{
    (void)attr;
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;
    if (status != 0) {
        ESP_LOGW(TAG, "AMS subscribe player status=%d", status);
        abort_discovery_to_idle(conn_handle);
        return 0;
    }

    uint16_t eu_val = 0;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_SUB_PLAYER) {
            eu_val = s_ams.eu_val_handle;
            s_ams.state = AMS_STATE_SUB_TRACK;
        }
        xSemaphoreGive(s_mutex);
    }
    if (eu_val == 0) {
        return 0;
    }

    /* Subscribe Track Entity: Artist (0), Title (2), Duration (3) */
    static const uint8_t k_sub_track[] = {
        AMS_ENTITY_TRACK, AMS_TRACK_ARTIST, AMS_TRACK_TITLE, AMS_TRACK_DURATION
    };
    int rc = ble_gattc_write_flat(conn_handle, eu_val, k_sub_track, sizeof(k_sub_track),
                                  on_sub_track_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "AMS subscribe track failed rc=%d", rc);
        abort_discovery_to_idle(conn_handle);
    }
    return 0;
}

static int on_sub_track_cb(uint16_t conn_handle,
                           const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr,
                           void *arg)
{
    (void)attr;
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;
    if (status != 0) {
        ESP_LOGW(TAG, "AMS subscribe track status=%d", status);
        abort_discovery_to_idle(conn_handle);
        return 0;
    }

    bool became_active = false;
    bool need_ea = false;
    bool need_tick = false;
    ble_ams_state_t snap;
    ble_ams_link_cb_t link_cb = NULL;
    ble_ams_update_cb_t upd_cb = NULL;
    void *ctx = NULL;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_SUB_TRACK) {
            s_ams.state = AMS_STATE_READY;
            s_ams.active = true;
            became_active = true;
            need_ea = (s_ams.ea_pending_mask != 0U && !s_ams.ea_busy && s_ams.ea_val_handle != 0);
            need_tick = (s_ams.media.playing && s_ams.media.duration_s > 0U);
            snap = s_ams.media;
            link_cb = s_on_link;
            upd_cb = s_on_update;
            ctx = s_cb_ctx;
        }
        xSemaphoreGive(s_mutex);
    }

    if (became_active) {
        ESP_LOGI(TAG, "Apple Media Service (AMS) active");
        update_tick_timer(need_tick);
        if (link_cb != NULL) {
            link_cb(true, ctx);
        }
        /* Push any attributes that already arrived before SUB_TRACK completed */
        if (upd_cb != NULL && (snap.title[0] != '\0' || snap.artist[0] != '\0' ||
                               snap.playing || snap.volume_pct >= 0 || snap.duration_s > 0)) {
            uint32_t mask = BLE_AMS_F_TRACK | BLE_AMS_F_PLAYING | BLE_AMS_F_PROGRESS |
                            ((snap.volume_pct >= 0) ? (BLE_AMS_F_VOLUME | BLE_AMS_F_MUTED) : 0U);
            upd_cb(&snap, mask, ctx);
        }
        if (need_ea && s_post_fn != NULL) {
            s_post_fn(BLE_AMS_POST_EA_NEXT);
        }
    }
    return 0;
}

/* ---- Entity Attribute Extended Read Path ----------------------------------------------- */
static void finish_ea_cycle(bool kick_next)
{
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        s_ams.ea_busy = false;
        kick_next = kick_next && (s_ams.state == AMS_STATE_READY && s_ams.ea_pending_mask != 0U);
        xSemaphoreGive(s_mutex);
    }
    if (kick_next && s_post_fn != NULL) {
        s_post_fn(BLE_AMS_POST_EA_NEXT);
    }
}

static int on_ea_read_cb(uint16_t conn_handle,
                         const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr,
                         void *arg)
{
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;
    bool kick_next = false;

    if (status == 0 && attr != NULL && attr->om != NULL) {
        char val[96];
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len >= sizeof(val)) {
            len = sizeof(val) - 1U;
        }
        if (len > 0 && ble_hs_mbuf_to_flat(attr->om, val, len, NULL) == 0) {
            val[len] = '\0';
            uint32_t changed = 0;
            bool should_emit = false;
            ble_ams_state_t snap;
            ble_ams_update_cb_t upd_cb = NULL;
            void *ctx = NULL;

            if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
                if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_READY) {
                    changed = apply_attr_value_locked(s_ams.ea_cur_entity, s_ams.ea_cur_attr, val);
                    if (changed != 0 && s_ams.active) {
                        should_emit = true;
                        snap = s_ams.media;
                        upd_cb = s_on_update;
                        ctx = s_cb_ctx;
                    }
                }
                s_ams.ea_busy = false;
                kick_next = (s_ams.state == AMS_STATE_READY && s_ams.ea_pending_mask != 0U);
                xSemaphoreGive(s_mutex);
            }

            if (should_emit && upd_cb != NULL) {
                upd_cb(&snap, changed, ctx);
            }
            if (kick_next && s_post_fn != NULL) {
                s_post_fn(BLE_AMS_POST_EA_NEXT);
            }
            return 0;
        }
    }

    finish_ea_cycle(true);
    return 0;
}

static int on_ea_write_cb(uint16_t conn_handle,
                          const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr,
                          void *arg)
{
    (void)attr;
    (void)arg;
    int status = (error != NULL) ? error->status : BLE_HS_EUNKNOWN;
    if (status != 0) {
        finish_ea_cycle(true);
        return 0;
    }

    uint16_t ea_val = 0;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == s_ams.conn_handle && s_ams.state == AMS_STATE_READY) {
            ea_val = s_ams.ea_val_handle;
        }
        xSemaphoreGive(s_mutex);
    }
    if (ea_val == 0) {
        finish_ea_cycle(false);
        return 0;
    }

    int rc = ble_gattc_read(conn_handle, ea_val, on_ea_read_cb, NULL);
    if (rc != 0) {
        finish_ea_cycle(true);
    }
    return 0;
}

/* ---- Public / Internal Hooks ----------------------------------------------------------- */
esp_err_t ble_ams_init(ble_ams_post_fn_t post_fn)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc");
    }
    if (s_tick_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = tick_timer_cb,
            .name = "ams_tick",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&args, &s_tick_timer), TAG, "timer create");
    }
    s_post_fn = post_fn;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        reset_ams_locked();
        xSemaphoreGive(s_mutex);
    }
    return ESP_OK;
}

void ble_ams_register_callbacks(ble_ams_update_cb_t on_update, ble_ams_link_cb_t on_link, void *ctx)
{
    if (s_mutex != NULL && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        s_on_update = on_update;
        s_on_link = on_link;
        s_cb_ctx = ctx;
        xSemaphoreGive(s_mutex);
    } else {
        s_on_update = on_update;
        s_on_link = on_link;
        s_cb_ctx = ctx;
    }
}

bool ble_ams_is_active(void)
{
    bool active = false;
    if (s_mutex != NULL && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        active = s_ams.active;
        xSemaphoreGive(s_mutex);
    }
    return active;
}

void ble_ams_start(uint16_t conn_handle)
{
    if (s_mutex == NULL || conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (s_ams.conn_handle == conn_handle && s_ams.state != AMS_STATE_IDLE) {
        xSemaphoreGive(s_mutex);
        return;
    }
    reset_ams_locked();
    s_ams.state = AMS_STATE_DISC_SVC;
    s_ams.conn_handle = conn_handle;
    xSemaphoreGive(s_mutex);

    update_tick_timer(false);

    int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &s_uuid_svc_ams.u, on_disc_svc_cb, NULL);
    if (rc != 0) {
        ESP_LOGD(TAG, "ble_gattc_disc_svc_by_uuid(AMS) rc=%d", rc);
        abort_discovery_to_idle(conn_handle);
    }
}

void ble_ams_on_notify_rx(const struct ble_gap_event *event)
{
    if (s_mutex == NULL || event == NULL || event->notify_rx.om == NULL) {
        return;
    }

    uint16_t conn_handle = event->notify_rx.conn_handle;
    uint16_t attr_handle = event->notify_rx.attr_handle;

    uint8_t buf[160];
    uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
    if (len < 3) {
        return;
    }
    if (len >= sizeof(buf)) {
        len = sizeof(buf) - 1U;
    }
    if (ble_hs_mbuf_to_flat(event->notify_rx.om, buf, len, NULL) != 0) {
        return;
    }
    buf[len] = '\0';

    uint8_t entity = buf[0];
    uint8_t attr = buf[1];
    uint8_t flags = buf[2];
    const char *val = (const char *)&buf[3];

    uint32_t changed = 0;
    bool should_emit = false;
    bool tick_run = false;
    bool kick_ea = false;
    ble_ams_state_t snap;
    ble_ams_update_cb_t upd_cb = NULL;
    void *ctx = NULL;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (conn_handle == s_ams.conn_handle &&
            s_ams.eu_val_handle != 0 &&
            attr_handle == s_ams.eu_val_handle) {
            changed = apply_attr_value_locked(entity, attr, val);
            tick_run = (s_ams.active && s_ams.media.playing && s_ams.media.duration_s > 0U);
            if (changed != 0 && s_ams.active) {
                should_emit = true;
                snap = s_ams.media;
                upd_cb = s_on_update;
                ctx = s_cb_ctx;
            }
            if ((flags & AMS_NOTIFY_FLAG_TRUNC) != 0U && s_ams.ea_val_handle != 0U) {
                uint8_t bit = 0;
                if (entity == AMS_ENTITY_PLAYER && attr == AMS_PLAYER_NAME) {
                    bit = AMS_EA_BIT_PLAYER_NAME;
                } else if (entity == AMS_ENTITY_TRACK && attr == AMS_TRACK_TITLE) {
                    bit = AMS_EA_BIT_TRACK_TITLE;
                } else if (entity == AMS_ENTITY_TRACK && attr == AMS_TRACK_ARTIST) {
                    bit = AMS_EA_BIT_TRACK_ART;
                }
                if (bit != 0) {
                    s_ams.ea_pending_mask |= bit;
                    if (s_ams.state == AMS_STATE_READY && !s_ams.ea_busy) {
                        kick_ea = true;
                    }
                }
            }
        }
        xSemaphoreGive(s_mutex);
    }

    if ((changed & (BLE_AMS_F_PLAYING | BLE_AMS_F_PROGRESS)) != 0U) {
        update_tick_timer(tick_run);
    }
    if (should_emit && upd_cb != NULL) {
        upd_cb(&snap, changed, ctx);
    }
    if (kick_ea && s_post_fn != NULL) {
        s_post_fn(BLE_AMS_POST_EA_NEXT);
    }
}

void ble_ams_on_disconnect(void)
{
    update_tick_timer(false);

    if (s_mutex == NULL) {
        return;
    }

    bool was_active = false;
    ble_ams_link_cb_t link_cb = NULL;
    void *ctx = NULL;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        was_active = s_ams.active;
        link_cb = s_on_link;
        ctx = s_cb_ctx;
        reset_ams_locked();
        xSemaphoreGive(s_mutex);
    }

    if (was_active) {
        ESP_LOGI(TAG, "Apple Media Service (AMS) disconnected");
        if (link_cb != NULL) {
            link_cb(false, ctx);
        }
    }
}

void ble_ams_process_ea_next(void)
{
    if (s_mutex == NULL) {
        return;
    }

    uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
    uint16_t ea_val = 0;
    uint8_t pair[2] = { 0, 0 };
    bool send = false;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_ams.state == AMS_STATE_READY && !s_ams.ea_busy &&
            s_ams.ea_val_handle != 0 && s_ams.conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            uint8_t bit = 0;
            if ((s_ams.ea_pending_mask & AMS_EA_BIT_TRACK_TITLE) != 0U) {
                bit = AMS_EA_BIT_TRACK_TITLE;
                pair[0] = AMS_ENTITY_TRACK;
                pair[1] = AMS_TRACK_TITLE;
            } else if ((s_ams.ea_pending_mask & AMS_EA_BIT_TRACK_ART) != 0U) {
                bit = AMS_EA_BIT_TRACK_ART;
                pair[0] = AMS_ENTITY_TRACK;
                pair[1] = AMS_TRACK_ARTIST;
            } else if ((s_ams.ea_pending_mask & AMS_EA_BIT_PLAYER_NAME) != 0U) {
                bit = AMS_EA_BIT_PLAYER_NAME;
                pair[0] = AMS_ENTITY_PLAYER;
                pair[1] = AMS_PLAYER_NAME;
            }
            if (bit != 0) {
                s_ams.ea_pending_mask &= (uint8_t)~bit;
                s_ams.ea_busy = true;
                s_ams.ea_cur_entity = pair[0];
                s_ams.ea_cur_attr = pair[1];
                conn = s_ams.conn_handle;
                ea_val = s_ams.ea_val_handle;
                send = true;
            }
        }
        xSemaphoreGive(s_mutex);
    }

    if (!send) {
        return;
    }

    int rc = ble_gattc_write_flat(conn, ea_val, pair, sizeof(pair), on_ea_write_cb, NULL);
    if (rc != 0) {
        finish_ea_cycle(false);
    }
}

void ble_ams_process_tick(void)
{
    if (s_mutex == NULL) {
        return;
    }

    bool stop_tmr = false;
    bool emit = false;
    ble_ams_state_t snap;
    ble_ams_update_cb_t upd_cb = NULL;
    void *ctx = NULL;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (!s_ams.active || !s_ams.media.playing || s_ams.media.duration_s == 0U) {
            stop_tmr = true;
        } else if (s_ams.media.position_s < s_ams.media.duration_s) {
            s_ams.media.position_s++;
            snap = s_ams.media;
            upd_cb = s_on_update;
            ctx = s_cb_ctx;
            emit = true;
        }
        xSemaphoreGive(s_mutex);
    }

    if (stop_tmr) {
        update_tick_timer(false);
    }
    if (emit && upd_cb != NULL) {
        upd_cb(&snap, BLE_AMS_F_PROGRESS, ctx);
    }
}
