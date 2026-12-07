#include "wifi_ota.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "wifi_ota";

#define WIFI_NVS_NS               "wifi_cfg"
#define WIFI_NVS_SSID             "ssid"
#define WIFI_NVS_PASS             "pass"
#define WIFI_NVS_PROFILES_KEY     "profiles_v1"
#define WIFI_PROFILES_MAGIC       0x57464931U /* "WFI1" */

#define OTA_BUF_BYTES             4096U
#define REBOOT_DELAY_US           800000ULL
#define ESP_IMG_MAGIC             0xE9U
#define DISCOVERY_BCAST_PORT      42100

#define WIFI_CTRL_QUEUE_LEN       16
#define WIFI_CTRL_TASK_STACK      3584
#define WIFI_CTRL_TASK_PRIO       4
#define WIFI_CTRL_TASK_CORE       0

#define SCAN_MAX_APS              24
#define ROAM_RETRY_DELAY_MS       15000U
#define HUNT_LOSS_DELAY_MS        6000U
#define HUNT_CONNECT_DELAY_MS     10000U
#define HUNT_CANDIDATE_WINDOW_MS  12000U
#define HUNT_CONNECT_TIMEOUT_MS   14000U
#define HUNT_COOLDOWN_US          60000000LL

typedef struct {
    uint8_t  occupied;
    uint32_t last_used_seq;
    char     ssid[WIFI_OTA_SSID_MAX_LEN];
    char     pass[65];
} wifi_profile_nvs_entry_t;

typedef struct {
    uint32_t                 magic;
    uint8_t                  active_idx;
    uint8_t                  slot_pref[WIFI_OTA_BLE_SLOTS];
    uint8_t                  slot_has_synced;
    uint8_t                  reserved[2];
    uint32_t                 seq_counter;
    wifi_profile_nvs_entry_t profiles[WIFI_OTA_MAX_PROFILES];
} wifi_profiles_nvs_t;

typedef enum {
    WCMD_STA_START = 0,
    WCMD_STA_DISCONNECTED,
    WCMD_STA_GOT_IP,
    WCMD_RECONNECT_TICK,
    WCMD_CONNECT_PROFILE,
    WCMD_DELETE_PROFILE,
    WCMD_ENTER_SETUP_AP,
    WCMD_EXIT_SETUP_AP,
    WCMD_START_ROAM_SCAN,
    WCMD_START_HUNT,
    WCMD_SCAN_DONE,
    WCMD_HUNT_STEP,
    WCMD_BLE_CONNECTED,
    WCMD_BLE_DISCONNECTED,
    WCMD_HOST_SYNCED,
    WCMD_SYNC_LOST,
} wifi_cmd_id_t;

typedef struct {
    wifi_cmd_id_t cmd;
    uint8_t       arg;
    int64_t       ts_us;
} wifi_cmd_msg_t;

typedef enum {
    SCAN_PURPOSE_NONE = 0,
    SCAN_PURPOSE_ROAM,
    SCAN_PURPOSE_HUNT,
} scan_purpose_t;

/* ---- Runtime State --------------------------------------------------------------------- */
static bool s_inited;
static bool s_wifi_started;
static bool s_connected;
static bool s_ever_connected;
static bool s_ap_mode;
static bool s_scanning;
static bool s_hunting;
static bool s_ota_in_progress;
static bool s_ble_connected;
static bool s_host_synced;
static bool s_hunt_done_session;

static int s_retry_count;
static int s_roam_empty_scans;
static uint8_t s_ble_slot;
static scan_purpose_t s_scan_purpose;
static uint8_t s_roam_failed_idx = 0xFF;
static int64_t s_ignore_disc_before_us;
static int64_t s_last_hunt_us = -HUNT_COOLDOWN_US;

static uint8_t s_hunt_origin_idx = 0xFF;
static uint8_t s_hunt_queue[WIFI_OTA_MAX_PROFILES];
static uint8_t s_hunt_len;
static uint8_t s_hunt_pos;

static char s_ip_str[24] = "0.0.0.0";
static wifi_profiles_nvs_t s_nvs;

static esp_netif_t *s_netif_sta;
static esp_netif_t *s_netif_ap;
static httpd_handle_t s_httpd;
static wifi_ota_state_cb_t s_state_cb;
static void *s_state_ctx;
static wifi_ota_profiles_cb_t s_profiles_cb;
static void *s_profiles_ctx;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_cmd_queue;
static esp_timer_handle_t s_reboot_timer;
static esp_timer_handle_t s_reconnect_timer;
static esp_timer_handle_t s_roam_timer;
static esp_timer_handle_t s_hunt_delay_timer;
static esp_timer_handle_t s_hunt_step_timer;
static esp_timer_handle_t s_deferred_connect_timer;
static volatile int s_deferred_connect_idx = -1;

static const char k_dashboard_html[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Desk Media Controller</title>"
    "<style>"
    "body{font-family:system-ui,sans-serif;background:#0f1218;color:#f2f4f8;margin:0;padding:18px}"
    ".wrap{max-width:480px;margin:0 auto}"
    ".card{background:#1a2030;border-radius:12px;padding:15px;margin-bottom:14px}"
    "h1{font-size:19px;margin:0 0 12px}h2{font-size:14px;margin:0 0 10px;color:#8b94a7}"
    "input{width:100%;box-sizing:border-box;padding:10px;margin:5px 0 9px;border-radius:8px;"
    "border:1px solid #2a3142;background:#0f1218;color:#f2f4f8}"
    "button{background:#3d8bff;color:#fff;border:0;border-radius:8px;padding:10px 14px;"
    "font-weight:600;cursor:pointer;width:100%}"
    ".row{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:8px 10px;"
    "margin-bottom:7px;background:#0f1218;border:1px solid #2a3142;border-radius:8px}"
    ".row.act{border-color:#22c55e}.ssid{font-size:14px;font-weight:600;overflow:hidden;text-overflow:ellipsis}"
    ".tag{font-size:11px;color:#8b94a7}.tag.on{color:#22c55e}"
    ".btns{display:flex;gap:6px}.b2{width:auto;padding:6px 10px;font-size:12px;background:#232b3d}"
    ".b2.del{background:#4b1d24;color:#fca5a5}"
    "progress{width:100%;height:14px;margin-top:10px}"
    ".meta{font-size:13px;color:#8b94a7;line-height:1.55}"
    "</style></head><body><div class='wrap'>"
    "<h1>Desk Media Controller</h1>"
    "<div class='card'><h2>Device Status</h2><div id='st' class='meta'>Loading...</div></div>"
    "<div class='card'><h2>Saved Wi-Fi Networks (up to 4)</h2>"
    "<div id='nets' class='meta'>Loading...</div></div>"
    "<div class='card'><h2>Add / Update Wi-Fi Network</h2>"
    "<input id='ssid' placeholder='Wi-Fi SSID' maxlength='32'>"
    "<input id='pass' type='password' placeholder='Password (blank for open)' maxlength='64'>"
    "<button onclick='saveWifi()'>Save &amp; Connect</button>"
    "<div id='wmsg' class='meta'></div></div>"
    "<div class='card'><h2>Firmware OTA Update</h2>"
    "<input id='fw' type='file' accept='.bin'>"
    "<button onclick='uploadOta()'>Upload &amp; Flash</button>"
    "<progress id='pg' value='0' max='100'></progress>"
    "<div id='omsg' class='meta'></div></div></div>"
    "<script>"
    "function esc(s){return String(s).replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));}"
    "function loadAll(){"
    "fetch('/api/status').then(r=>r.json()).then(d=>{"
    "document.getElementById('st').innerHTML="
    "'App: '+esc(d.app)+' v'+esc(d.version)+' ('+esc(d.idf)+')<br>Slot: '+esc(d.partition)+' &middot; Mode: '+esc(d.mode)"
    "+'<br>SSID: '+(d.ssid?esc(d.ssid):'(none)')+' &middot; IP: '+esc(d.ip)"
    "+'<br>Free Internal: '+d.free_internal+' B &middot; PSRAM: '+d.free_psram+' B';});"
    "fetch('/api/wifi').then(r=>r.json()).then(d=>{"
    "const el=document.getElementById('nets');const ps=d.profiles||[];"
    "if(!ps.length){el.textContent='No saved Wi-Fi networks yet.';return;}"
    "el.innerHTML=ps.map(p=>`<div class='row ${p.connected?'act':''}'>"
    "<div><div class='ssid'>${esc(p.ssid)}</div>"
    "<div class='tag ${p.connected?'on':''}'>${p.connected?'Connected':(p.active?'Connecting...':'Saved')}</div></div>"
    "<div class='btns'>${p.connected?'':`<button class='b2' onclick='connWifi(${p.id})'>Connect</button>`}"
    "<button class='b2 del' onclick='delWifi(${p.id})'>Delete</button></div></div>`).join('');});}"
    "loadAll();"
    "function connWifi(id){"
    "document.getElementById('wmsg').textContent='Switching Wi-Fi live...';"
    "fetch('/api/wifi/connect',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({id})})"
    ".then(r=>r.json()).then(d=>{document.getElementById('wmsg').textContent=d.status?('Switching to slot '+id+'...'):d.error;"
    "setTimeout(loadAll,2500);});}"
    "function delWifi(id){"
    "fetch('/api/wifi/delete',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({id})})"
    ".then(()=>setTimeout(loadAll,400));}"
    "function saveWifi(){const s=document.getElementById('ssid').value.trim(),"
    "p=document.getElementById('pass').value;"
    "if(!s){document.getElementById('wmsg').textContent='Enter SSID';return;}"
    "fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({ssid:s,password:p})}).then(r=>r.json()).then(d=>{"
    "document.getElementById('wmsg').textContent=d.status==='saved'?'Saved! Switching live (check new IP on screen)...':(d.error||'Error');"
    "setTimeout(loadAll,3000);});}"
    "function uploadOta(){const f=document.getElementById('fw').files[0];"
    "if(!f){document.getElementById('omsg').textContent='Select .bin file';return;}"
    "const x=new XMLHttpRequest();x.open('POST','/api/ota');"
    "x.upload.onprogress=e=>{if(e.lengthComputable)"
    "document.getElementById('pg').value=Math.round(e.loaded*100/e.total);};"
    "x.onload=()=>{document.getElementById('omsg').textContent=x.responseText;};"
    "x.onerror=()=>{document.getElementById('omsg').textContent='Upload failed';};"
    "document.getElementById('omsg').textContent='Uploading...';x.send(f);}"
    "</script></body></html>";

/* ---- Helpers --------------------------------------------------------------------------- */
static void post_cmd(wifi_cmd_id_t cmd, uint8_t arg)
{
    if (s_cmd_queue == NULL) {
        return;
    }
    wifi_cmd_msg_t msg = {
        .cmd = cmd,
        .arg = arg,
        .ts_us = esp_timer_get_time(),
    };
    (void)xQueueSend(s_cmd_queue, &msg, 0);
}

static uint8_t count_occupied_locked(void)
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        if (s_nvs.profiles[i].occupied && s_nvs.profiles[i].ssid[0] != '\0') {
            n++;
        }
    }
    return n;
}

static uint8_t find_mru_profile_locked(uint8_t exclude_idx)
{
    uint8_t best = 0xFF;
    uint32_t best_seq = 0;
    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        if (i == exclude_idx || !s_nvs.profiles[i].occupied || s_nvs.profiles[i].ssid[0] == '\0') {
            continue;
        }
        if (best == 0xFF || s_nvs.profiles[i].last_used_seq >= best_seq) {
            best = i;
            best_seq = s_nvs.profiles[i].last_used_seq;
        }
    }
    return best;
}

static void build_status_locked(wifi_ota_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_inited && !s_wifi_started) {
        out->state = WIFI_OTA_STATE_OFF;
    } else if (s_ap_mode) {
        out->state = WIFI_OTA_STATE_SETUP_AP;
    } else if (s_connected) {
        out->state = WIFI_OTA_STATE_CONNECTED;
    } else {
        out->state = WIFI_OTA_STATE_CONNECTING;
    }
    out->active_idx = s_nvs.active_idx;
    out->scanning = s_scanning;
    out->hunting = s_hunting;
    strlcpy(out->ip_str, s_ip_str, sizeof(out->ip_str));

    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        wifi_ota_profile_info_t *dst = &out->profiles[i];
        const wifi_profile_nvs_entry_t *src = &s_nvs.profiles[i];
        dst->profile_id = i;
        dst->occupied = (src->occupied != 0 && src->ssid[0] != '\0');
        dst->is_active = (dst->occupied && !s_ap_mode && i == s_nvs.active_idx);
        dst->is_connected = (dst->is_active && s_connected);
        if (dst->occupied) {
            strlcpy(dst->ssid, src->ssid, sizeof(dst->ssid));
        }
    }
}

static void notify_state_value(wifi_ota_state_t state, const char *ip)
{
    wifi_ota_state_cb_t cb = s_state_cb;
    void *ctx = s_state_ctx;
    if (cb != NULL) {
        cb(state, ip, ctx);
    }
}

static void emit_profiles(void)
{
    wifi_ota_profiles_cb_t cb = s_profiles_cb;
    void *ctx = s_profiles_ctx;
    if (cb == NULL) {
        return;
    }
    wifi_ota_status_t snap;
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        build_status_locked(&snap);
        xSemaphoreGive(s_lock);
        cb(&snap, ctx);
    }
}

static esp_err_t mirror_legacy_nvs(const char *ssid, const char *pass)
{
    nvs_handle_t h = 0;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h), TAG, "nvs_open legacy");
    esp_err_t err = nvs_set_str(h, WIFI_NVS_SSID, ssid ? ssid : "");
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_NVS_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static esp_err_t persist_profiles_nvs_locked(void)
{
    s_nvs.magic = WIFI_PROFILES_MAGIC;
    nvs_handle_t h = 0;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h), TAG, "nvs_open profiles");
    esp_err_t err = nvs_set_blob(h, WIFI_NVS_PROFILES_KEY, &s_nvs, sizeof(s_nvs));
    if (err == ESP_OK) {
        if (s_nvs.active_idx < WIFI_OTA_MAX_PROFILES &&
            s_nvs.profiles[s_nvs.active_idx].occupied &&
            s_nvs.profiles[s_nvs.active_idx].ssid[0] != '\0') {
            (void)nvs_set_str(h, WIFI_NVS_SSID, s_nvs.profiles[s_nvs.active_idx].ssid);
            (void)nvs_set_str(h, WIFI_NVS_PASS, s_nvs.profiles[s_nvs.active_idx].pass);
        } else {
            (void)nvs_erase_key(h, WIFI_NVS_SSID);
            (void)nvs_erase_key(h, WIFI_NVS_PASS);
        }
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static esp_err_t save_profile_locked(const char *ssid, const char *pass, uint8_t *out_idx)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) >= WIFI_OTA_SSID_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *pw = (pass != NULL) ? pass : "";
    if (strlen(pw) > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t idx = 0xFF;
    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        if (s_nvs.profiles[i].occupied && strcmp(s_nvs.profiles[i].ssid, ssid) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == 0xFF) {
        for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
            if (!s_nvs.profiles[i].occupied) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= WIFI_OTA_MAX_PROFILES) {
        return ESP_ERR_NO_MEM;
    }

    s_nvs.profiles[idx].occupied = 1;
    s_nvs.profiles[idx].last_used_seq = ++s_nvs.seq_counter;
    strlcpy(s_nvs.profiles[idx].ssid, ssid, sizeof(s_nvs.profiles[idx].ssid));
    strlcpy(s_nvs.profiles[idx].pass, pw, sizeof(s_nvs.profiles[idx].pass));
    if (s_nvs.active_idx >= WIFI_OTA_MAX_PROFILES || !s_nvs.profiles[s_nvs.active_idx].occupied) {
        s_nvs.active_idx = idx;
    }

    esp_err_t err = persist_profiles_nvs_locked();
    if (err == ESP_OK) {
        (void)mirror_legacy_nvs(ssid, pw);
        if (out_idx != NULL) {
            *out_idx = idx;
        }
    }
    return err;
}

static void init_empty_nvs_struct(wifi_profiles_nvs_t *n)
{
    memset(n, 0, sizeof(*n));
    n->magic = WIFI_PROFILES_MAGIC;
    n->active_idx = 0xFF;
    memset(n->slot_pref, 0xFF, sizeof(n->slot_pref));
}

static void load_profiles(void)
{
    init_empty_nvs_struct(&s_nvs);

    nvs_handle_t h = 0;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        wifi_profiles_nvs_t loaded;
        size_t len = sizeof(loaded);
        if (nvs_get_blob(h, WIFI_NVS_PROFILES_KEY, &loaded, &len) == ESP_OK &&
            len == sizeof(loaded) && loaded.magic == WIFI_PROFILES_MAGIC) {
            s_nvs = loaded;
            nvs_close(h);

            for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
                s_nvs.profiles[i].ssid[WIFI_OTA_SSID_MAX_LEN - 1] = '\0';
                s_nvs.profiles[i].pass[64] = '\0';
                if (!s_nvs.profiles[i].occupied || s_nvs.profiles[i].ssid[0] == '\0') {
                    memset(&s_nvs.profiles[i], 0, sizeof(s_nvs.profiles[i]));
                }
            }
            if (s_nvs.active_idx >= WIFI_OTA_MAX_PROFILES || !s_nvs.profiles[s_nvs.active_idx].occupied) {
                s_nvs.active_idx = find_mru_profile_locked(0xFF);
            }
            for (uint8_t s = 0; s < WIFI_OTA_BLE_SLOTS; s++) {
                uint8_t p = s_nvs.slot_pref[s];
                if (p >= WIFI_OTA_MAX_PROFILES || !s_nvs.profiles[p].occupied) {
                    s_nvs.slot_pref[s] = 0xFF;
                }
            }
            ESP_LOGI(TAG, "Loaded %u Wi-Fi profile(s) from NVS (active=%u)",
                     (unsigned)count_occupied_locked(), (unsigned)s_nvs.active_idx);
            return;
        }

        /* Migrate legacy single-network keys if present. */
        char leg_ssid[WIFI_OTA_SSID_MAX_LEN] = { 0 };
        char leg_pass[65] = { 0 };
        size_t slen = sizeof(leg_ssid);
        esp_err_t s_err = nvs_get_str(h, WIFI_NVS_SSID, leg_ssid, &slen);
        if (s_err == ESP_OK && leg_ssid[0] != '\0') {
            size_t plen = sizeof(leg_pass);
            (void)nvs_get_str(h, WIFI_NVS_PASS, leg_pass, &plen);
        }
        nvs_close(h);

        if (s_err == ESP_OK && leg_ssid[0] != '\0') {
            s_nvs.profiles[0].occupied = 1;
            s_nvs.profiles[0].last_used_seq = 1;
            strlcpy(s_nvs.profiles[0].ssid, leg_ssid, sizeof(s_nvs.profiles[0].ssid));
            strlcpy(s_nvs.profiles[0].pass, leg_pass, sizeof(s_nvs.profiles[0].pass));
            s_nvs.active_idx = 0;
            s_nvs.seq_counter = 1;
            (void)persist_profiles_nvs_locked();
            ESP_LOGI(TAG, "Migrated legacy Wi-Fi '%s' to profile 0", leg_ssid);
            return;
        }
    }

    if (CONFIG_DMC_WIFI_SSID[0] != '\0') {
        s_nvs.profiles[0].occupied = 1;
        s_nvs.profiles[0].last_used_seq = 1;
        strlcpy(s_nvs.profiles[0].ssid, CONFIG_DMC_WIFI_SSID, sizeof(s_nvs.profiles[0].ssid));
        strlcpy(s_nvs.profiles[0].pass, CONFIG_DMC_WIFI_PASSWORD, sizeof(s_nvs.profiles[0].pass));
        s_nvs.active_idx = 0;
        s_nvs.seq_counter = 1;
        (void)persist_profiles_nvs_locked();
        ESP_LOGI(TAG, "Migrated Kconfig Wi-Fi '%s' to profile 0", CONFIG_DMC_WIFI_SSID);
    }
}

/* ---- Timers & Broadcast Helper --------------------------------------------------------- */
static void stop_timer_safe(esp_timer_handle_t t)
{
    if (t != NULL) {
        (void)esp_timer_stop(t);
    }
}

static void start_oneshot_timer(esp_timer_handle_t *slot, esp_timer_cb_t cb, const char *name, uint32_t delay_ms)
{
    if (*slot == NULL) {
        const esp_timer_create_args_t args = {
            .callback = cb,
            .name = name,
        };
        if (esp_timer_create(&args, slot) != ESP_OK) {
            return;
        }
    }
    (void)esp_timer_stop(*slot);
    (void)esp_timer_start_once(*slot, (uint64_t)delay_ms * 1000ULL);
}

static void cancel_all_sta_timers(void)
{
    stop_timer_safe(s_reconnect_timer);
    stop_timer_safe(s_roam_timer);
    stop_timer_safe(s_hunt_delay_timer);
    stop_timer_safe(s_hunt_step_timer);
}

static void cancel_hunt_timers(void)
{
    stop_timer_safe(s_hunt_delay_timer);
    stop_timer_safe(s_hunt_step_timer);
}

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Restarting device now");
    esp_restart();
}

static void schedule_reboot(void)
{
    if (s_reboot_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = reboot_timer_cb,
            .name = "ota_reboot",
        };
        if (esp_timer_create(&args, &s_reboot_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    (void)esp_timer_stop(s_reboot_timer);
    (void)esp_timer_start_once(s_reboot_timer, REBOOT_DELAY_US);
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    post_cmd(WCMD_RECONNECT_TICK, 0);
}

static void roam_timer_cb(void *arg)
{
    (void)arg;
    post_cmd(WCMD_START_ROAM_SCAN, 0);
}

static void hunt_delay_timer_cb(void *arg)
{
    (void)arg;
    post_cmd(WCMD_START_HUNT, 0);
}

static void hunt_step_timer_cb(void *arg)
{
    (void)arg;
    post_cmd(WCMD_HUNT_STEP, 0);
}

static void deferred_connect_cb(void *arg)
{
    (void)arg;
    int idx = s_deferred_connect_idx;
    s_deferred_connect_idx = -1;
    if (idx >= 0 && idx < (int)WIFI_OTA_MAX_PROFILES) {
        post_cmd(WCMD_CONNECT_PROFILE, (uint8_t)idx);
    }
}

static void json_escape_str(const char *in, char *out, size_t out_sz)
{
    if (out_sz == 0) {
        return;
    }
    size_t di = 0;
    if (in != NULL) {
        for (size_t i = 0; in[i] != '\0' && di + 2 < out_sz; i++) {
            char c = in[i];
            if (c == '"' || c == '\\') {
                out[di++] = '\\';
                out[di++] = c;
            } else if ((unsigned char)c >= 0x20U) {
                out[di++] = c;
            }
        }
    }
    out[di] = '\0';
}

static void broadcast_udp_presence(const char *ip, const char *ssid)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return;
    }
    int yes = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

    char esc_ssid[80];
    json_escape_str(ssid, esc_ssid, sizeof(esc_ssid));

    char payload[192];
    int n = snprintf(payload, sizeof(payload),
                     "{\"app\":\"desk_media_controller\",\"ip\":\"%s\",\"port\":%d,\"ssid\":\"%s\"}",
                     ip, CONFIG_DMC_HTTP_PORT, esc_ssid);
    if (n > 0 && (size_t)n < sizeof(payload)) {
        struct sockaddr_in dst = {
            .sin_family = AF_INET,
            .sin_port = htons(DISCOVERY_BCAST_PORT),
        };
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        (void)sendto(sock, payload, (size_t)n, 0, (const struct sockaddr *)&dst, sizeof(dst));
    }
    close(sock);
}

/* ---- Core Wi-Fi State Transitions (Executed Serialized in wifi_ctrl_task) -------------- */
static esp_err_t enter_setup_ap_exec(void)
{
    cancel_all_sta_timers();

    if (s_scanning) {
        (void)esp_wifi_scan_stop();
    }

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strlcpy((char *)ap_cfg.ap.ssid, CONFIG_DMC_WIFI_SETUP_AP_SSID, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(CONFIG_DMC_WIFI_SETUP_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;

    if (s_wifi_started) {
        ESP_RETURN_ON_ERROR(esp_wifi_stop(), TAG, "wifi stop for AP");
        s_wifi_started = false;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_connected = false;
        s_ap_mode = true;
        s_scanning = false;
        s_hunting = false;
        s_scan_purpose = SCAN_PURPOSE_NONE;
        strlcpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str));
        xSemaphoreGive(s_lock);
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "set AP mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg), TAG, "set AP cfg");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start AP");
    s_wifi_started = true;

    ESP_LOGI(TAG, "Setup SoftAP started: SSID='%s', open http://192.168.4.1 to configure Wi-Fi",
             CONFIG_DMC_WIFI_SETUP_AP_SSID);
    notify_state_value(WIFI_OTA_STATE_SETUP_AP, "192.168.4.1");
    emit_profiles();
    return ESP_OK;
}

static esp_err_t connect_profile_exec(uint8_t idx, bool part_of_hunt)
{
    char ssid[WIFI_OTA_SSID_MAX_LEN] = { 0 };
    char pass[65] = { 0 };
    bool was_ap = false;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    if (idx >= WIFI_OTA_MAX_PROFILES || !s_nvs.profiles[idx].occupied || s_nvs.profiles[idx].ssid[0] == '\0') {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    strlcpy(ssid, s_nvs.profiles[idx].ssid, sizeof(ssid));
    strlcpy(pass, s_nvs.profiles[idx].pass, sizeof(pass));
    s_nvs.active_idx = idx;
    was_ap = s_ap_mode;
    s_ap_mode = false;
    s_connected = false;
    s_scanning = false;
    s_scan_purpose = SCAN_PURPOSE_NONE;
    if (!part_of_hunt) {
        s_hunting = false;
        s_retry_count = 0;
        s_roam_empty_scans = 0;
    }
    strlcpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
    xSemaphoreGive(s_lock);

    stop_timer_safe(s_reconnect_timer);
    stop_timer_safe(s_roam_timer);
    if (!part_of_hunt) {
        cancel_hunt_timers();
    }

    wifi_config_t sta_cfg;
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    strlcpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode = (pass[0] != '\0') ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;

    if (was_ap || !s_wifi_started) {
        if (s_wifi_started) {
            ESP_RETURN_ON_ERROR(esp_wifi_stop(), TAG, "stop AP before STA");
            s_wifi_started = false;
        }
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set STA mode");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg), TAG, "set STA cfg");
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start STA");
        s_wifi_started = true;
    } else {
        (void)esp_wifi_scan_stop();
        s_ignore_disc_before_us = esp_timer_get_time() + 150000LL;
        (void)esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(150));
        s_ignore_disc_before_us = esp_timer_get_time() + 20000LL;
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg), TAG, "set STA cfg");
        esp_err_t cerr = esp_wifi_connect();
        if (cerr != ESP_OK && cerr != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(TAG, "esp_wifi_connect('%s') returned %s", ssid, esp_err_to_name(cerr));
        }
    }

    ESP_LOGI(TAG, "Connecting STA to profile %u ('%s')%s",
             (unsigned)idx, ssid, part_of_hunt ? " [hunt]" : "");
    notify_state_value(WIFI_OTA_STATE_CONNECTING, NULL);
    emit_profiles();
    return ESP_OK;
}

static void start_scan_exec(scan_purpose_t purpose)
{
    bool ap = false;
    bool ota = false;
    bool already_scanning = false;
    bool ble = false;
    bool synced = false;
    uint8_t cnt = 0;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        ap = s_ap_mode;
        ota = s_ota_in_progress;
        already_scanning = s_scanning;
        ble = s_ble_connected;
        synced = s_host_synced;
        cnt = count_occupied_locked();
        xSemaphoreGive(s_lock);
    }

    if (ap || ota || !s_wifi_started || already_scanning || cnt == 0) {
        return;
    }
    if (purpose == SCAN_PURPOSE_HUNT) {
        int64_t now_us = esp_timer_get_time();
        if (!ble || synced || cnt < 2 || (now_us - s_last_hunt_us) < HUNT_COOLDOWN_US) {
            return;
        }
    }

    const wifi_scan_config_t scan_cfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 40, .max = 100 },
        .show_hidden = false,
    };

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_scanning = true;
        s_scan_purpose = purpose;
        if (purpose == SCAN_PURPOSE_HUNT) {
            s_hunting = true;
            s_hunt_origin_idx = s_nvs.active_idx;
            s_hunt_len = 0;
            s_hunt_pos = 0;
            s_last_hunt_us = esp_timer_get_time();
        }
        xSemaphoreGive(s_lock);
    }
    emit_profiles();

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, false);
    if (err == ESP_ERR_WIFI_STATE) {
        s_ignore_disc_before_us = esp_timer_get_time() + 150000LL;
        (void)esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(150));
        s_ignore_disc_before_us = esp_timer_get_time() + 20000LL;
        err = esp_wifi_scan_start(&scan_cfg, false);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan start failed (%s)", esp_err_to_name(err));
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_scanning = false;
            s_scan_purpose = SCAN_PURPOSE_NONE;
            if (purpose == SCAN_PURPOSE_HUNT) {
                s_hunting = false;
                s_hunt_done_session = true;
            }
            xSemaphoreGive(s_lock);
        }
        emit_profiles();
        if (purpose == SCAN_PURPOSE_ROAM) {
            start_oneshot_timer(&s_roam_timer, roam_timer_cb, "wifi_roam", ROAM_RETRY_DELAY_MS);
        }
        return;
    }

    ESP_LOGI(TAG, "Started non-blocking 2.4 GHz scan (%s)",
             purpose == SCAN_PURPOSE_HUNT ? "auto-hunt" : "roam");
}

static void handle_scan_done_exec(void)
{
    scan_purpose_t purpose = SCAN_PURPOSE_NONE;
    uint8_t active_idx = 0xFF;
    uint8_t hunt_origin = 0xFF;
    char saved_ssids[WIFI_OTA_MAX_PROFILES][WIFI_OTA_SSID_MAX_LEN] = { { 0 } };
    bool saved_occ[WIFI_OTA_MAX_PROFILES] = { false };

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        purpose = s_scan_purpose;
        s_scanning = false;
        s_scan_purpose = SCAN_PURPOSE_NONE;
        active_idx = s_nvs.active_idx;
        hunt_origin = s_hunt_origin_idx;
        for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
            if (s_nvs.profiles[i].occupied && s_nvs.profiles[i].ssid[0] != '\0') {
                saved_occ[i] = true;
                strlcpy(saved_ssids[i], s_nvs.profiles[i].ssid, sizeof(saved_ssids[i]));
            }
        }
        xSemaphoreGive(s_lock);
    }

    if (purpose == SCAN_PURPOSE_NONE) {
        esp_wifi_clear_ap_list();
        return;
    }

    uint16_t ap_num = 0;
    (void)esp_wifi_scan_get_ap_num(&ap_num);
    uint16_t fetch_num = (ap_num > SCAN_MAX_APS) ? SCAN_MAX_APS : ap_num;
    int8_t best_rssi[WIFI_OTA_MAX_PROFILES];
    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        best_rssi[i] = -128;
    }

    if (fetch_num > 0) {
        wifi_ap_record_t *recs = calloc(fetch_num, sizeof(wifi_ap_record_t));
        if (recs != NULL) {
            if (esp_wifi_scan_get_ap_records(&fetch_num, recs) == ESP_OK) {
                for (uint16_t a = 0; a < fetch_num; a++) {
                    const char *ap_ssid = (const char *)recs[a].ssid;
                    if (ap_ssid[0] == '\0') {
                        continue;
                    }
                    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
                        if (saved_occ[i] && strcmp(ap_ssid, saved_ssids[i]) == 0) {
                            if (recs[a].rssi > best_rssi[i]) {
                                best_rssi[i] = recs[a].rssi;
                            }
                        }
                    }
                }
            }
            free(recs);
        } else {
            esp_wifi_clear_ap_list();
        }
    } else {
        esp_wifi_clear_ap_list();
    }

    if (purpose == SCAN_PURPOSE_ROAM) {
        uint8_t best_diff = 0xFF;
        uint8_t best_any = 0xFF;
        for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
            if (best_rssi[i] <= -127) {
                continue;
            }
            if (best_any == 0xFF || best_rssi[i] > best_rssi[best_any]) {
                best_any = i;
            }
            if (i != s_roam_failed_idx && (best_diff == 0xFF || best_rssi[i] > best_rssi[best_diff])) {
                best_diff = i;
            }
        }
        uint8_t chosen = (best_diff != 0xFF) ? best_diff : best_any;
        if (chosen != 0xFF) {
            ESP_LOGI(TAG, "Roam scan picked profile %u ('%s', %d dBm)",
                     (unsigned)chosen, saved_ssids[chosen], (int)best_rssi[chosen]);
            s_roam_failed_idx = 0xFF;
            s_roam_empty_scans = 0;
            (void)connect_profile_exec(chosen, false);
        } else {
            s_roam_empty_scans++;
            ESP_LOGW(TAG, "Roam scan: no saved SSID visible (attempt %d)", s_roam_empty_scans);
            if (!s_ever_connected && s_roam_empty_scans >= 2) {
                ESP_LOGW(TAG, "Never connected and no saved AP visible; entering Setup AP");
                (void)enter_setup_ap_exec();
            } else {
                emit_profiles();
                start_oneshot_timer(&s_roam_timer, roam_timer_cb, "wifi_roam", ROAM_RETRY_DELAY_MS);
            }
        }
        return;
    }

    /* SCAN_PURPOSE_HUNT */
    uint8_t cand[WIFI_OTA_MAX_PROFILES];
    uint8_t n_cand = 0;
    for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        if (i != hunt_origin && best_rssi[i] > -127) {
            cand[n_cand++] = i;
        }
    }
    /* Sort descending by RSSI */
    for (uint8_t i = 0; i < n_cand; i++) {
        for (uint8_t j = i + 1; j < n_cand; j++) {
            if (best_rssi[cand[j]] > best_rssi[cand[i]]) {
                uint8_t tmp = cand[i];
                cand[i] = cand[j];
                cand[j] = tmp;
            }
        }
    }

    if (n_cand == 0 || !s_ble_connected || s_host_synced || s_ap_mode || s_ota_in_progress) {
        ESP_LOGI(TAG, "Auto-hunt skipped/finished (candidates=%u, ble=%d, synced=%d)",
                 (unsigned)n_cand, s_ble_connected, s_host_synced);
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_hunting = false;
            s_hunt_done_session = true;
            xSemaphoreGive(s_lock);
        }
        if (active_idx < WIFI_OTA_MAX_PROFILES && !s_connected) {
            (void)connect_profile_exec(active_idx, false);
        } else {
            emit_profiles();
        }
        return;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        memcpy(s_hunt_queue, cand, n_cand);
        s_hunt_len = n_cand;
        s_hunt_pos = 0;
        xSemaphoreGive(s_lock);
    }

    ESP_LOGI(TAG, "Auto-hunt trying candidate %u/'%s' (%d dBm)",
             (unsigned)cand[0], saved_ssids[cand[0]], (int)best_rssi[cand[0]]);
    (void)connect_profile_exec(cand[0], true);
    start_oneshot_timer(&s_hunt_step_timer, hunt_step_timer_cb, "wifi_hunt_step", HUNT_CONNECT_TIMEOUT_MS);
}

static void handle_hunt_step_exec(void)
{
    bool active_hunt = false;
    uint8_t next_pos = 0;
    uint8_t origin = 0xFF;
    uint8_t target = 0xFF;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        active_hunt = s_hunting && s_ble_connected && !s_host_synced && !s_ap_mode && !s_ota_in_progress;
        if (active_hunt) {
            s_hunt_pos++;
            next_pos = s_hunt_pos;
            origin = s_hunt_origin_idx;
            if (next_pos < s_hunt_len) {
                target = s_hunt_queue[next_pos];
            }
        }
        xSemaphoreGive(s_lock);
    }

    if (!active_hunt) {
        stop_timer_safe(s_hunt_step_timer);
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_hunting = false;
            xSemaphoreGive(s_lock);
        }
        emit_profiles();
        return;
    }

    if (target < WIFI_OTA_MAX_PROFILES) {
        ESP_LOGI(TAG, "Auto-hunt advancing to candidate slot %u", (unsigned)target);
        (void)connect_profile_exec(target, true);
        start_oneshot_timer(&s_hunt_step_timer, hunt_step_timer_cb, "wifi_hunt_step", HUNT_CONNECT_TIMEOUT_MS);
        return;
    }

    ESP_LOGI(TAG, "Auto-hunt exhausted %u candidate(s); restoring profile %u",
             (unsigned)s_hunt_len, (unsigned)origin);
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_hunting = false;
        s_hunt_done_session = true;
        s_last_hunt_us = esp_timer_get_time();
        xSemaphoreGive(s_lock);
    }
    if (origin < WIFI_OTA_MAX_PROFILES) {
        (void)connect_profile_exec(origin, false);
    } else {
        emit_profiles();
    }
}

static void handle_delete_profile_exec(uint8_t profile_id)
{
    if (profile_id >= WIFI_OTA_MAX_PROFILES) {
        return;
    }
    bool was_active = false;
    uint8_t fallback = 0xFF;
    char removed_ssid[WIFI_OTA_SSID_MAX_LEN] = { 0 };

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (!s_nvs.profiles[profile_id].occupied) {
            xSemaphoreGive(s_lock);
            return;
        }
        strlcpy(removed_ssid, s_nvs.profiles[profile_id].ssid, sizeof(removed_ssid));
        was_active = (!s_ap_mode && s_nvs.active_idx == profile_id);
        memset(&s_nvs.profiles[profile_id], 0, sizeof(s_nvs.profiles[profile_id]));

        for (uint8_t s = 0; s < WIFI_OTA_BLE_SLOTS; s++) {
            if (s_nvs.slot_pref[s] == profile_id) {
                s_nvs.slot_pref[s] = 0xFF;
            }
        }
        fallback = find_mru_profile_locked(0xFF);
        if (was_active) {
            s_nvs.active_idx = fallback;
        }
        (void)persist_profiles_nvs_locked();
        xSemaphoreGive(s_lock);
    }

    ESP_LOGI(TAG, "Deleted Wi-Fi profile %u ('%s')", (unsigned)profile_id, removed_ssid);

    if (was_active) {
        if (fallback < WIFI_OTA_MAX_PROFILES) {
            (void)connect_profile_exec(fallback, false);
        } else {
            (void)enter_setup_ap_exec();
        }
    } else {
        emit_profiles();
    }
}

static void wifi_ctrl_task(void *arg)
{
    (void)arg;
    wifi_cmd_msg_t msg;

    while (xQueueReceive(s_cmd_queue, &msg, portMAX_DELAY) == pdTRUE) {
        switch (msg.cmd) {
        case WCMD_STA_START:
            if (!s_ap_mode && s_wifi_started) {
                (void)esp_wifi_connect();
                notify_state_value(WIFI_OTA_STATE_CONNECTING, NULL);
                emit_profiles();
            }
            break;

        case WCMD_RECONNECT_TICK:
            if (!s_ap_mode && s_wifi_started && !s_connected) {
                (void)esp_wifi_connect();
            }
            break;

        case WCMD_STA_DISCONNECTED: {
            if (s_ap_mode || s_scanning) {
                break;
            }
            if (msg.ts_us <= s_ignore_disc_before_us) {
                break;
            }
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_connected = false;
                strlcpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
                xSemaphoreGive(s_lock);
            }
            stop_timer_safe(s_hunt_delay_timer);
            notify_state_value(WIFI_OTA_STATE_CONNECTING, NULL);
            emit_profiles();

            if (s_hunting) {
                post_cmd(WCMD_HUNT_STEP, 0);
                break;
            }

            s_retry_count++;
            uint8_t occ = 0;
            uint8_t act = 0xFF;
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                occ = count_occupied_locked();
                act = s_nvs.active_idx;
                xSemaphoreGive(s_lock);
            }

            if (occ >= 2 && s_retry_count >= 2) {
                s_roam_failed_idx = act;
                start_scan_exec(SCAN_PURPOSE_ROAM);
                break;
            }

            static const uint32_t k_backoff_ms[] = { 2000U, 4000U, 8000U, 15000U, 15000U };
            if (s_ever_connected || occ >= 2) {
                uint32_t delay_ms = k_backoff_ms[(s_retry_count <= 5) ? (s_retry_count - 1) : 4];
                ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u); reconnecting in %" PRIu32 " ms (attempt %d)",
                         (unsigned)msg.arg, delay_ms, s_retry_count);
                start_oneshot_timer(&s_reconnect_timer, reconnect_timer_cb, "wifi_reconn", delay_ms);
            } else if (s_retry_count <= CONFIG_DMC_WIFI_STA_MAX_RETRIES) {
                uint32_t delay_ms = k_backoff_ms[(s_retry_count <= 5) ? (s_retry_count - 1) : 4];
                ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u); retry %d/%d in %" PRIu32 " ms",
                         (unsigned)msg.arg, s_retry_count, CONFIG_DMC_WIFI_STA_MAX_RETRIES, delay_ms);
                start_oneshot_timer(&s_reconnect_timer, reconnect_timer_cb, "wifi_reconn", delay_ms);
            } else {
                ESP_LOGW(TAG, "STA failed after %d retries; falling back to Setup AP",
                         CONFIG_DMC_WIFI_STA_MAX_RETRIES);
                (void)enter_setup_ap_exec();
            }
            break;
        }

        case WCMD_STA_GOT_IP: {
            stop_timer_safe(s_reconnect_timer);
            stop_timer_safe(s_roam_timer);

            char cur_ip[24] = { 0 };
            char cur_ssid[WIFI_OTA_SSID_MAX_LEN] = { 0 };
            bool hunting = false;
            bool arm_hunt = false;

            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                esp_netif_ip_info_t ip_info;
                if (s_netif_sta != NULL && esp_netif_get_ip_info(s_netif_sta, &ip_info) == ESP_OK) {
                    snprintf(cur_ip, sizeof(cur_ip), IPSTR, IP2STR(&ip_info.ip));
                } else {
                    strlcpy(cur_ip, s_ip_str, sizeof(cur_ip));
                }
                strlcpy(s_ip_str, cur_ip, sizeof(s_ip_str));
                s_connected = true;
                s_ever_connected = true;
                s_ap_mode = false;
                s_retry_count = 0;
                s_roam_empty_scans = 0;

                if (s_nvs.active_idx < WIFI_OTA_MAX_PROFILES && s_nvs.profiles[s_nvs.active_idx].occupied) {
                    strlcpy(cur_ssid, s_nvs.profiles[s_nvs.active_idx].ssid, sizeof(cur_ssid));
                    s_nvs.profiles[s_nvs.active_idx].last_used_seq = ++s_nvs.seq_counter;
                    (void)persist_profiles_nvs_locked();
                }

                hunting = s_hunting;
                if (!hunting && s_ble_connected && !s_host_synced && !s_hunt_done_session &&
                    !s_ota_in_progress && s_ble_slot < WIFI_OTA_BLE_SLOTS &&
                    (s_nvs.slot_has_synced & (1U << s_ble_slot)) != 0U &&
                    count_occupied_locked() >= 2 &&
                    (esp_timer_get_time() - s_last_hunt_us) >= HUNT_COOLDOWN_US) {
                    arm_hunt = true;
                }
                xSemaphoreGive(s_lock);
            }

            ESP_LOGI(TAG, "Wi-Fi connected: SSID='%s' IP=%s (http://%s/)", cur_ssid, cur_ip, cur_ip);
            broadcast_udp_presence(cur_ip, cur_ssid);
            notify_state_value(WIFI_OTA_STATE_CONNECTED, cur_ip);
            emit_profiles();

            if (hunting) {
                start_oneshot_timer(&s_hunt_step_timer, hunt_step_timer_cb,
                                    "wifi_hunt_step", HUNT_CANDIDATE_WINDOW_MS);
            } else if (arm_hunt) {
                start_oneshot_timer(&s_hunt_delay_timer, hunt_delay_timer_cb,
                                    "wifi_hunt_delay", HUNT_CONNECT_DELAY_MS);
            }
            break;
        }

        case WCMD_CONNECT_PROFILE:
            (void)connect_profile_exec(msg.arg, false);
            break;

        case WCMD_DELETE_PROFILE:
            handle_delete_profile_exec(msg.arg);
            break;

        case WCMD_ENTER_SETUP_AP:
            (void)enter_setup_ap_exec();
            break;

        case WCMD_EXIT_SETUP_AP: {
            uint8_t idx = 0xFF;
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                idx = (s_nvs.active_idx < WIFI_OTA_MAX_PROFILES && s_nvs.profiles[s_nvs.active_idx].occupied)
                          ? s_nvs.active_idx
                          : find_mru_profile_locked(0xFF);
                xSemaphoreGive(s_lock);
            }
            if (idx < WIFI_OTA_MAX_PROFILES) {
                (void)connect_profile_exec(idx, false);
            }
            break;
        }

        case WCMD_START_ROAM_SCAN:
            start_scan_exec(SCAN_PURPOSE_ROAM);
            break;

        case WCMD_START_HUNT:
            start_scan_exec(SCAN_PURPOSE_HUNT);
            break;

        case WCMD_SCAN_DONE:
            handle_scan_done_exec();
            break;

        case WCMD_HUNT_STEP:
            handle_hunt_step_exec();
            break;

        case WCMD_BLE_CONNECTED: {
            uint8_t slot = msg.arg;
            uint8_t target = 0xFF;
            bool arm_hunt = false;

            cancel_hunt_timers();
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_ble_connected = true;
                s_ble_slot = slot;
                s_hunting = false;
                s_hunt_done_session = false;

                if (!s_ap_mode && !s_ota_in_progress && !s_host_synced && slot < WIFI_OTA_BLE_SLOTS) {
                    uint8_t pref = s_nvs.slot_pref[slot];
                    if (pref < WIFI_OTA_MAX_PROFILES && s_nvs.profiles[pref].occupied &&
                        pref != s_nvs.active_idx) {
                        target = pref;
                    } else if ((s_nvs.slot_has_synced & (1U << slot)) != 0U && s_connected &&
                               count_occupied_locked() >= 2 &&
                               (esp_timer_get_time() - s_last_hunt_us) >= HUNT_COOLDOWN_US) {
                        arm_hunt = true;
                    }
                }
                xSemaphoreGive(s_lock);
            }

            if (target < WIFI_OTA_MAX_PROFILES) {
                ESP_LOGI(TAG, "BLE slot %u prefers Wi-Fi profile %u -> switching",
                         (unsigned)slot, (unsigned)target);
                (void)connect_profile_exec(target, false);
            } else if (arm_hunt) {
                start_oneshot_timer(&s_hunt_delay_timer, hunt_delay_timer_cb,
                                    "wifi_hunt_delay", HUNT_CONNECT_DELAY_MS);
            }
            break;
        }

        case WCMD_BLE_DISCONNECTED:
            cancel_hunt_timers();
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_ble_connected = false;
                s_host_synced = false;
                if (s_hunting) {
                    s_hunting = false;
                }
                xSemaphoreGive(s_lock);
            }
            emit_profiles();
            break;

        case WCMD_HOST_SYNCED: {
            uint8_t slot = msg.arg;
            bool was_hunting = false;
            cancel_hunt_timers();

            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_host_synced = true;
                was_hunting = s_hunting;
                s_hunting = false;
                s_hunt_done_session = false;
                if (slot < WIFI_OTA_BLE_SLOTS && s_nvs.active_idx < WIFI_OTA_MAX_PROFILES &&
                    s_nvs.profiles[s_nvs.active_idx].occupied) {
                    uint8_t prev_mask = s_nvs.slot_has_synced;
                    uint8_t prev_pref = s_nvs.slot_pref[slot];
                    s_nvs.slot_has_synced |= (uint8_t)(1U << slot);
                    s_nvs.slot_pref[slot] = s_nvs.active_idx;
                    if (s_nvs.slot_has_synced != prev_mask || s_nvs.slot_pref[slot] != prev_pref) {
                        (void)persist_profiles_nvs_locked();
                        ESP_LOGI(TAG, "Learned Wi-Fi preference: BLE slot %u -> profile %u ('%s')",
                                 (unsigned)slot, (unsigned)s_nvs.active_idx,
                                 s_nvs.profiles[s_nvs.active_idx].ssid);
                    }
                }
                xSemaphoreGive(s_lock);
            }
            if (was_hunting) {
                emit_profiles();
            }
            break;
        }

        case WCMD_SYNC_LOST: {
            uint8_t slot = msg.arg;
            bool arm_hunt = false;
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_host_synced = false;
                if (s_ble_connected && s_connected && !s_ap_mode && !s_ota_in_progress && !s_hunting &&
                    slot < WIFI_OTA_BLE_SLOTS && count_occupied_locked() >= 2 &&
                    (esp_timer_get_time() - s_last_hunt_us) >= HUNT_COOLDOWN_US) {
                    arm_hunt = true;
                }
                xSemaphoreGive(s_lock);
            }
            if (arm_hunt) {
                start_oneshot_timer(&s_hunt_delay_timer, hunt_delay_timer_cb,
                                    "wifi_hunt_delay", HUNT_LOSS_DELAY_MS);
            }
            break;
        }
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            post_cmd(WCMD_STA_START, 0);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *disc = (const wifi_event_sta_disconnected_t *)data;
            post_cmd(WCMD_STA_DISCONNECTED, disc ? disc->reason : 0);
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            post_cmd(WCMD_SCAN_DONE, 0);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        post_cmd(WCMD_STA_GOT_IP, 0);
    }
}

/* ---- HTTP Handlers --------------------------------------------------------------------- */
static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t handle_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, k_dashboard_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_status_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *part = esp_ota_get_running_partition();

    wifi_ota_status_t st;
    wifi_ota_get_status(&st);

    char ssid_buf[WIFI_OTA_SSID_MAX_LEN] = { 0 };
    uint8_t prof_count = 0;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        prof_count = count_occupied_locked();
        if (!s_ap_mode && s_nvs.active_idx < WIFI_OTA_MAX_PROFILES && s_nvs.profiles[s_nvs.active_idx].occupied) {
            strlcpy(ssid_buf, s_nvs.profiles[s_nvs.active_idx].ssid, sizeof(ssid_buf));
        }
        xSemaphoreGive(s_lock);
    }

    cJSON *root = cJSON_CreateObject();
    ESP_RETURN_ON_FALSE(root != NULL, ESP_ERR_NO_MEM, TAG, "json alloc");

    cJSON_AddStringToObject(root, "app", app->project_name);
    cJSON_AddStringToObject(root, "version", app->version);
    cJSON_AddStringToObject(root, "idf", app->idf_ver);
    cJSON_AddStringToObject(root, "partition", part ? part->label : "unknown");
    cJSON_AddStringToObject(root, "mode",
                            (st.state == WIFI_OTA_STATE_SETUP_AP) ? "ap"
                            : (st.state == WIFI_OTA_STATE_CONNECTED ? "sta" : "connecting"));
    cJSON_AddStringToObject(root, "ip", st.ip_str);
    cJSON_AddStringToObject(root, "ssid", ssid_buf);
    cJSON_AddNumberToObject(root, "profiles_count", (double)prof_count);
    cJSON_AddNumberToObject(root, "free_internal", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "free_psram", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_NO_MEM, TAG, "json print");

    esp_err_t err = send_json(req, "200 OK", out);
    cJSON_free(out);
    return err;
}

static esp_err_t handle_wifi_get(httpd_req_t *req)
{
    wifi_ota_status_t st;
    wifi_ota_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    ESP_RETURN_ON_FALSE(root != NULL, ESP_ERR_NO_MEM, TAG, "json alloc");
    cJSON_AddStringToObject(root, "mode",
                            (st.state == WIFI_OTA_STATE_SETUP_AP) ? "ap"
                            : (st.state == WIFI_OTA_STATE_CONNECTED ? "sta" : "connecting"));
    cJSON_AddStringToObject(root, "ip", st.ip_str);
    cJSON_AddNumberToObject(root, "active_id", (double)st.active_idx);
    cJSON_AddBoolToObject(root, "hunting", st.hunting);

    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
        if (!st.profiles[i].occupied) {
            continue;
        }
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", (double)st.profiles[i].profile_id);
        cJSON_AddStringToObject(item, "ssid", st.profiles[i].ssid);
        cJSON_AddBoolToObject(item, "active", st.profiles[i].is_active);
        cJSON_AddBoolToObject(item, "connected", st.profiles[i].is_connected);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(root, "profiles", arr);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_NO_MEM, TAG, "json print");

    esp_err_t err = send_json(req, "200 OK", out);
    cJSON_free(out);
    return err;
}

static cJSON *parse_small_json_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        return NULL;
    }
    char buf[513];
    int received = httpd_req_recv(req, buf, (size_t)req->content_len);
    if (received <= 0) {
        return NULL;
    }
    buf[received] = '\0';
    return cJSON_Parse(buf);
}

static esp_err_t handle_wifi_post(httpd_req_t *req)
{
    cJSON *root = parse_small_json_body(req);
    if (root == NULL) {
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid JSON or length\"}");
    }

    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(root, "password");
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0' || strlen(ssid->valuestring) > 32) {
        cJSON_Delete(root);
        return send_json(req, "400 Bad Request", "{\"error\":\"ssid must be 1..32 chars\"}");
    }

    const char *pw = (cJSON_IsString(pass) && strlen(pass->valuestring) <= 64) ? pass->valuestring : "";
    uint8_t saved_idx = 0xFF;
    esp_err_t err = ESP_FAIL;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        err = save_profile_locked(ssid->valuestring, pw, &saved_idx);
        xSemaphoreGive(s_lock);
    }
    cJSON_Delete(root);

    if (err == ESP_ERR_NO_MEM) {
        return send_json(req, "409 Conflict", "{\"error\":\"all 4 Wi-Fi slots full; delete one first\"}");
    }
    if (err != ESP_OK || saved_idx >= WIFI_OTA_MAX_PROFILES) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"failed to save NVS\"}");
    }

    emit_profiles();
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"status\":\"saved\",\"id\":%u,\"switching\":true}", (unsigned)saved_idx);
    err = send_json(req, "200 OK", resp);

    s_deferred_connect_idx = (int)saved_idx;
    start_oneshot_timer(&s_deferred_connect_timer, deferred_connect_cb, "wifi_def_conn", 500);
    return err;
}

static esp_err_t handle_wifi_connect_post(httpd_req_t *req)
{
    cJSON *root = parse_small_json_body(req);
    if (root == NULL) {
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid JSON\"}");
    }

    int target = -1;
    const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *j_ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (cJSON_IsNumber(j_id) && j_id->valueint >= 0 && j_id->valueint < (int)WIFI_OTA_MAX_PROFILES) {
            uint8_t idx = (uint8_t)j_id->valueint;
            if (s_nvs.profiles[idx].occupied) {
                target = (int)idx;
            }
        } else if (cJSON_IsString(j_ssid)) {
            for (uint8_t i = 0; i < WIFI_OTA_MAX_PROFILES; i++) {
                if (s_nvs.profiles[i].occupied && strcmp(s_nvs.profiles[i].ssid, j_ssid->valuestring) == 0) {
                    target = (int)i;
                    break;
                }
            }
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_Delete(root);

    if (target < 0) {
        return send_json(req, "404 Not Found", "{\"error\":\"Wi-Fi profile not found\"}");
    }

    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"switching\",\"id\":%d}", target);
    esp_err_t err = send_json(req, "200 OK", resp);

    s_deferred_connect_idx = target;
    start_oneshot_timer(&s_deferred_connect_timer, deferred_connect_cb, "wifi_def_conn", 400);
    return err;
}

static esp_err_t handle_wifi_delete_post(httpd_req_t *req)
{
    cJSON *root = parse_small_json_body(req);
    if (root == NULL) {
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid JSON\"}");
    }

    int target = -1;
    const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (cJSON_IsNumber(j_id) && j_id->valueint >= 0 && j_id->valueint < (int)WIFI_OTA_MAX_PROFILES) {
            uint8_t idx = (uint8_t)j_id->valueint;
            if (s_nvs.profiles[idx].occupied) {
                target = (int)idx;
            }
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_Delete(root);

    if (target < 0) {
        return send_json(req, "404 Not Found", "{\"error\":\"Wi-Fi profile not found\"}");
    }

    post_cmd(WCMD_DELETE_PROFILE, (uint8_t)target);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"deleted\",\"id\":%d}", target);
    return send_json(req, "200 OK", resp);
}

static esp_err_t handle_ota_post(httpd_req_t *req)
{
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (update_part == NULL) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"no OTA partition available\"}");
    }

    if (req->content_len <= 0 || (size_t)req->content_len > update_part->size) {
        ESP_LOGE(TAG, "OTA invalid size: %d (slot limit %" PRIu32 ")", req->content_len, update_part->size);
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid firmware size\"}");
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (s_ota_in_progress) {
            xSemaphoreGive(s_lock);
            return send_json(req, "409 Conflict", "{\"error\":\"OTA already in progress\"}");
        }
        s_ota_in_progress = true;
        xSemaphoreGive(s_lock);
    }
    cancel_hunt_timers();

    uint8_t *buf = heap_caps_malloc(OTA_BUF_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(OTA_BUF_BYTES);
    }
    if (buf == NULL) {
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_ota_in_progress = false;
            xSemaphoreGive(s_lock);
        }
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }

    esp_ota_handle_t ota_handle = 0;
    bool ota_started = false;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        free(buf);
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_ota_in_progress = false;
            xSemaphoreGive(s_lock);
        }
        return send_json(req, "500 Internal Server Error", "{\"error\":\"ota begin failed\"}");
    }
    ota_started = true;

    size_t remaining = (size_t)req->content_len;
    size_t written = 0;
    size_t next_log = 128U * 1024U;
    bool checked_magic = false;
    int timeouts = 0;

    ESP_LOGI(TAG, "Starting OTA write to '%s' (%u bytes)...", update_part->label, (unsigned)remaining);

    while (remaining > 0) {
        size_t to_read = (remaining > OTA_BUF_BYTES) ? OTA_BUF_BYTES : remaining;
        int n = httpd_req_recv(req, (char *)buf, to_read);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 5) {
                continue;
            }
            ESP_LOGE(TAG, "OTA receive timed out");
            goto ota_fail;
        }
        if (n <= 0) {
            ESP_LOGE(TAG, "OTA receive aborted (n=%d)", n);
            goto ota_fail;
        }
        timeouts = 0;

        if (!checked_magic) {
            if (buf[0] != ESP_IMG_MAGIC) {
                ESP_LOGE(TAG, "Invalid ESP32 image header byte 0x%02x (expected 0xE9)", buf[0]);
                goto ota_bad_img;
            }
            checked_magic = true;
        }

        err = esp_ota_write(ota_handle, buf, (size_t)n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            goto ota_fail;
        }

        written += (size_t)n;
        remaining -= (size_t)n;
        if (written >= next_log || remaining == 0) {
            ESP_LOGI(TAG, "OTA progress: %u / %d bytes", (unsigned)written, req->content_len);
            next_log += 128U * 1024U;
        }
    }

    free(buf);
    buf = NULL;

    err = esp_ota_end(ota_handle);
    ota_started = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_ota_in_progress = false;
            xSemaphoreGive(s_lock);
        }
        return send_json(req, "400 Bad Request", "{\"error\":\"image validation failed\"}");
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_ota_in_progress = false;
            xSemaphoreGive(s_lock);
        }
        return send_json(req, "500 Internal Server Error", "{\"error\":\"set boot partition failed\"}");
    }

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"partition\":\"%s\",\"rebooting\":true}",
             update_part->label);
    ESP_LOGI(TAG, "OTA complete: next boot slot is '%s'. Rebooting...", update_part->label);
    err = send_json(req, "200 OK", resp);
    schedule_reboot();
    return err;

ota_bad_img:
    if (ota_started) {
        esp_ota_abort(ota_handle);
    }
    free(buf);
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_ota_in_progress = false;
        xSemaphoreGive(s_lock);
    }
    return send_json(req, "400 Bad Request", "{\"error\":\"not an ESP32 .bin firmware image\"}");

ota_fail:
    if (ota_started) {
        esp_ota_abort(ota_handle);
    }
    free(buf);
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        s_ota_in_progress = false;
        xSemaphoreGive(s_lock);
    }
    return send_json(req, "500 Internal Server Error", "{\"error\":\"ota transfer failed\"}");
}

static esp_err_t start_httpd(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_DMC_HTTP_PORT;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &cfg), TAG, "httpd_start");

    static const httpd_uri_t uris[] = {
        { .uri = "/",                 .method = HTTP_GET,  .handler = handle_root_get         },
        { .uri = "/api/status",       .method = HTTP_GET,  .handler = handle_status_get       },
        { .uri = "/api/wifi",         .method = HTTP_GET,  .handler = handle_wifi_get         },
        { .uri = "/api/wifi",         .method = HTTP_POST, .handler = handle_wifi_post        },
        { .uri = "/api/wifi/connect", .method = HTTP_POST, .handler = handle_wifi_connect_post },
        { .uri = "/api/wifi/delete",  .method = HTTP_POST, .handler = handle_wifi_delete_post },
        { .uri = "/api/ota",          .method = HTTP_POST, .handler = handle_ota_post         },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_httpd, &uris[i]), TAG, "register %s", uris[i].uri);
    }

    ESP_LOGI(TAG, "HTTP server listening on port %d", cfg.server_port);
    return ESP_OK;
}

/* ---- Public API ------------------------------------------------------------------------ */
esp_err_t wifi_ota_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc");

    s_cmd_queue = xQueueCreate(WIFI_CTRL_QUEUE_LEN, sizeof(wifi_cmd_msg_t));
    ESP_RETURN_ON_FALSE(s_cmd_queue != NULL, ESP_ERR_NO_MEM, TAG, "cmd queue alloc");

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(s_netif_sta != NULL && s_netif_ap != NULL, ESP_FAIL, TAG, "netif create");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set storage");

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            wifi_event_handler, NULL, NULL),
                        TAG, "reg wifi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                            wifi_event_handler, NULL, NULL),
                        TAG, "reg ip events");

    ESP_RETURN_ON_ERROR(start_httpd(), TAG, "start_httpd");

    load_profiles();

    BaseType_t ok = xTaskCreatePinnedToCore(wifi_ctrl_task, "wifi_ctrl", WIFI_CTRL_TASK_STACK,
                                            NULL, WIFI_CTRL_TASK_PRIO, NULL, WIFI_CTRL_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "wifi_ctrl create");

    if (s_nvs.active_idx < WIFI_OTA_MAX_PROFILES && s_nvs.profiles[s_nvs.active_idx].occupied) {
        ESP_RETURN_ON_ERROR(connect_profile_exec(s_nvs.active_idx, false), TAG, "initial STA connect");
    } else {
        ESP_RETURN_ON_ERROR(enter_setup_ap_exec(), TAG, "initial Setup AP");
    }

    s_inited = true;
    emit_profiles();
    return ESP_OK;
}

void wifi_ota_register_state_cb(wifi_ota_state_cb_t cb, void *ctx)
{
    s_state_cb = cb;
    s_state_ctx = ctx;
}

void wifi_ota_register_profiles_cb(wifi_ota_profiles_cb_t cb, void *ctx)
{
    s_profiles_cb = cb;
    s_profiles_ctx = ctx;
}

void wifi_ota_get_status(wifi_ota_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        build_status_locked(out);
        xSemaphoreGive(s_lock);
    } else {
        memset(out, 0, sizeof(*out));
        out->state = WIFI_OTA_STATE_OFF;
        out->active_idx = 0xFF;
    }
}

httpd_handle_t wifi_ota_get_httpd(void)
{
    return s_httpd;
}

bool wifi_ota_is_connected(void)
{
    bool conn = false;
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        conn = s_connected;
        xSemaphoreGive(s_lock);
    }
    return conn;
}

esp_err_t wifi_ota_get_ip_str(char *buf, size_t len)
{
    ESP_RETURN_ON_FALSE(buf != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG, "bad buf");
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        strlcpy(buf, s_ip_str, len);
        xSemaphoreGive(s_lock);
    } else {
        strlcpy(buf, s_ip_str, len);
    }
    return ESP_OK;
}

esp_err_t wifi_ota_get_active_ssid(char *buf, size_t len)
{
    ESP_RETURN_ON_FALSE(buf != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG, "bad buf");
    buf[0] = '\0';
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (!s_ap_mode && s_nvs.active_idx < WIFI_OTA_MAX_PROFILES &&
            s_nvs.profiles[s_nvs.active_idx].occupied) {
            strlcpy(buf, s_nvs.profiles[s_nvs.active_idx].ssid, len);
        }
        xSemaphoreGive(s_lock);
    }
    return ESP_OK;
}

esp_err_t wifi_ota_save_credentials(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(ssid != NULL && ssid[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty ssid");
    if (s_lock == NULL) {
        uint8_t idx = 0xFF;
        init_empty_nvs_struct(&s_nvs);
        return save_profile_locked(ssid, password, &idx);
    }

    esp_err_t err = ESP_FAIL;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        uint8_t idx = 0xFF;
        err = save_profile_locked(ssid, password, &idx);
        xSemaphoreGive(s_lock);
    }
    if (err == ESP_OK) {
        emit_profiles();
    }
    return err;
}

esp_err_t wifi_ota_clear_credentials(void)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_all(h);
        err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK && s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        init_empty_nvs_struct(&s_nvs);
        xSemaphoreGive(s_lock);
        emit_profiles();
    }
    return err;
}

esp_err_t wifi_ota_select_profile(uint8_t profile_id)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not inited");
    ESP_RETURN_ON_FALSE(profile_id < WIFI_OTA_MAX_PROFILES, ESP_ERR_INVALID_ARG, TAG, "bad profile id");

    bool occupied = false;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        occupied = (s_nvs.profiles[profile_id].occupied != 0 && s_nvs.profiles[profile_id].ssid[0] != '\0');
        xSemaphoreGive(s_lock);
    }
    ESP_RETURN_ON_FALSE(occupied, ESP_ERR_NOT_FOUND, TAG, "empty profile");

    post_cmd(WCMD_CONNECT_PROFILE, profile_id);
    return ESP_OK;
}

esp_err_t wifi_ota_delete_profile(uint8_t profile_id)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not inited");
    ESP_RETURN_ON_FALSE(profile_id < WIFI_OTA_MAX_PROFILES, ESP_ERR_INVALID_ARG, TAG, "bad profile id");

    post_cmd(WCMD_DELETE_PROFILE, profile_id);
    return ESP_OK;
}

esp_err_t wifi_ota_enter_setup_ap(void)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not inited");
    post_cmd(WCMD_ENTER_SETUP_AP, 0);
    return ESP_OK;
}

esp_err_t wifi_ota_exit_setup_ap(void)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not inited");
    bool has_any = false;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        has_any = (count_occupied_locked() > 0U);
        xSemaphoreGive(s_lock);
    }
    ESP_RETURN_ON_FALSE(has_any, ESP_ERR_NOT_FOUND, TAG, "no saved profiles");
    post_cmd(WCMD_EXIT_SETUP_AP, 0);
    return ESP_OK;
}

void wifi_ota_on_ble_connected(uint8_t ble_slot)
{
    if (s_inited) {
        post_cmd(WCMD_BLE_CONNECTED, ble_slot);
    }
}

void wifi_ota_on_ble_disconnected(void)
{
    if (s_inited) {
        post_cmd(WCMD_BLE_DISCONNECTED, 0);
    }
}

void wifi_ota_on_host_synced(uint8_t ble_slot)
{
    if (s_inited) {
        post_cmd(WCMD_HOST_SYNCED, ble_slot);
    }
}

void wifi_ota_on_sync_lost(uint8_t ble_slot, bool ble_still_connected)
{
    if (!s_inited) {
        return;
    }
    if (!ble_still_connected) {
        post_cmd(WCMD_BLE_DISCONNECTED, 0);
    } else {
        post_cmd(WCMD_SYNC_LOST, ble_slot);
    }
}
