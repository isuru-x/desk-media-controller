#include "media_sync.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "wifi_ota.h"

static const char *TAG = "media_sync";

#define MEDIA_ARTWORK_BYTES       (84U * 84U * 2U)
#define MEDIA_WS_MAX_BYTES        16384U
#define MEDIA_HTTP_MAX_BYTES      1024U
#define MEDIA_WS_STALE_TIMEOUT_MS 12000U
#define MEDIA_STALE_TIMEOUT_MS    35000U
#define MEDIA_MAX_TIME_S          86399U
#define MEDIA_TICK_TASK_STACK     3584
#define MEDIA_TICK_TASK_PRIO      3
#define MEDIA_TICK_TASK_CORE      1
#define MEDIA_DISCOVERY_PORT      42100
#define MEDIA_DISCOVERY_REQ       "DMC_DISCOVER_V1"

static httpd_handle_t s_httpd;
static SemaphoreHandle_t s_mutex;
static bool s_inited;
static bool s_active;
static TickType_t s_last_rx_tick;
static int s_ws_fd = -1;

static media_sync_state_t s_state = {
    .volume_pct = -1,
};

static media_sync_update_cb_t s_on_update;
static media_sync_art_cb_t s_on_art;
static media_sync_link_cb_t s_on_link;
static void *s_cb_ctx;

typedef struct {
    int fd;
    char msg[64];
} ws_action_work_t;

/* ---- Helpers --------------------------------------------------------------------------- */
static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static media_sync_source_t parse_source(const char *s)
{
    if (s == NULL) {
        return MEDIA_SYNC_SRC_NONE;
    }
    if (strcmp(s, "spotify") == 0) {
        return MEDIA_SYNC_SRC_SPOTIFY;
    }
    if (strcmp(s, "youtube_music") == 0 || strcmp(s, "ytmusic") == 0) {
        return MEDIA_SYNC_SRC_YOUTUBE_MUSIC;
    }
    return MEDIA_SYNC_SRC_NONE;
}

static void mark_activity_and_notify_link(void)
{
    bool became_active = false;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        s_last_rx_tick = xTaskGetTickCount();
        if (!s_active) {
            s_active = true;
            became_active = true;
        }
        xSemaphoreGive(s_mutex);
    }
    if (became_active && s_on_link != NULL) {
        s_on_link(true, s_cb_ctx);
    }
}

static esp_err_t apply_json_payload(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t changed = 0;
    bool became_active = false;
    media_sync_state_t snapshot;

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        s_last_rx_tick = xTaskGetTickCount();
        if (!s_active) {
            s_active = true;
            became_active = true;
        }

        const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(root, "title");
        if (cJSON_IsString(j_title)) {
            if (became_active || strncmp(s_state.title, j_title->valuestring, sizeof(s_state.title) - 1) != 0) {
                strlcpy(s_state.title, j_title->valuestring, sizeof(s_state.title));
                changed |= MEDIA_SYNC_F_TRACK;
            }
        }

        const cJSON *j_artist = cJSON_GetObjectItemCaseSensitive(root, "artist");
        if (cJSON_IsString(j_artist)) {
            if (became_active || strncmp(s_state.artist, j_artist->valuestring, sizeof(s_state.artist) - 1) != 0) {
                strlcpy(s_state.artist, j_artist->valuestring, sizeof(s_state.artist));
                changed |= MEDIA_SYNC_F_TRACK;
            }
        }

        const cJSON *j_src = cJSON_GetObjectItemCaseSensitive(root, "source");
        if (cJSON_IsString(j_src)) {
            media_sync_source_t src = parse_source(j_src->valuestring);
            if (became_active || s_state.source != src) {
                s_state.source = src;
                changed |= MEDIA_SYNC_F_TRACK;
            }
        }

        const cJSON *j_play = cJSON_GetObjectItemCaseSensitive(root, "playing");
        if (cJSON_IsBool(j_play)) {
            bool playing = cJSON_IsTrue(j_play);
            if (became_active || s_state.playing != playing) {
                s_state.playing = playing;
                changed |= MEDIA_SYNC_F_PLAYING;
            }
        }

        const cJSON *j_muted = cJSON_GetObjectItemCaseSensitive(root, "muted");
        if (cJSON_IsBool(j_muted) || cJSON_IsNumber(j_muted)) {
            bool muted = cJSON_IsBool(j_muted) ? cJSON_IsTrue(j_muted) : (j_muted->valuedouble != 0.0);
            if (became_active || s_state.muted != muted) {
                s_state.muted = muted;
                changed |= MEDIA_SYNC_F_MUTED;
            }
        }

        const cJSON *j_host = cJSON_GetObjectItemCaseSensitive(root, "host");
        if (cJSON_IsString(j_host) && j_host->valuestring[0] != '\0') {
            if (became_active || strncmp(s_state.host_name, j_host->valuestring, sizeof(s_state.host_name) - 1) != 0) {
                strlcpy(s_state.host_name, j_host->valuestring, sizeof(s_state.host_name));
                changed |= MEDIA_SYNC_F_HOST;
            }
        }

        const cJSON *j_dur = cJSON_GetObjectItemCaseSensitive(root, "duration");
        if (cJSON_IsNumber(j_dur) && j_dur->valuedouble >= 0) {
            uint32_t dur = (j_dur->valuedouble > (double)MEDIA_MAX_TIME_S)
                               ? MEDIA_MAX_TIME_S
                               : (uint32_t)j_dur->valuedouble;
            if (became_active || s_state.duration_s != dur) {
                s_state.duration_s = dur;
                changed |= MEDIA_SYNC_F_PROGRESS;
            }
        }

        const cJSON *j_pos = cJSON_GetObjectItemCaseSensitive(root, "position");
        if (cJSON_IsNumber(j_pos) && j_pos->valuedouble >= 0) {
            uint32_t pos = (j_pos->valuedouble > (double)MEDIA_MAX_TIME_S)
                               ? MEDIA_MAX_TIME_S
                               : (uint32_t)j_pos->valuedouble;
            if (s_state.duration_s > 0 && pos > s_state.duration_s) {
                pos = s_state.duration_s;
            }
            if (became_active || s_state.position_s != pos) {
                s_state.position_s = pos;
                changed |= MEDIA_SYNC_F_PROGRESS;
            }
        } else if (s_state.duration_s > 0 && s_state.position_s > s_state.duration_s) {
            s_state.position_s = s_state.duration_s;
            changed |= MEDIA_SYNC_F_PROGRESS;
        }

        const cJSON *j_vol = cJSON_GetObjectItemCaseSensitive(root, "volume");
        if (cJSON_IsNumber(j_vol)) {
            int v = j_vol->valueint;
            int8_t clamped = (v < 0) ? -1 : ((v > 100) ? 100 : (int8_t)v);
            if (became_active || s_state.volume_pct != clamped) {
                s_state.volume_pct = clamped;
                changed |= MEDIA_SYNC_F_VOLUME;
            }
        }

        snapshot = s_state;
        xSemaphoreGive(s_mutex);
    }

    cJSON_Delete(root);

    if (became_active && s_on_link != NULL) {
        s_on_link(true, s_cb_ctx);
    }
    if (became_active || (changed & (MEDIA_SYNC_F_TRACK | MEDIA_SYNC_F_PLAYING | MEDIA_SYNC_F_MUTED)) != 0U) {
        ESP_LOGI(TAG, "Sync: %s | src=%d | '%s' - '%s' | vol=%d muted=%d",
                 snapshot.playing ? "PLAY" : "PAUSE", (int)snapshot.source,
                 snapshot.title, snapshot.artist,
                 (int)snapshot.volume_pct, (int)snapshot.muted);
    }
    if (changed != 0 && s_on_update != NULL) {
        s_on_update(&snapshot, changed, s_cb_ctx);
    }
    return ESP_OK;
}

/* ---- HTTP & WebSocket Handlers --------------------------------------------------------- */
static esp_err_t handle_ws_media(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        int fd = httpd_req_to_sockfd(req);
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            s_ws_fd = fd;
            xSemaphoreGive(s_mutex);
        }
        ESP_LOGI(TAG, "WebSocket client connected (fd=%d)", fd);
        mark_activity_and_notify_link();
        return ESP_OK;
    }

    int fd = httpd_req_to_sockfd(req);
    httpd_ws_frame_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "WS frame header error: %s", esp_err_to_name(ret));
        return ret;
    }

    if (pkt.len > MEDIA_WS_MAX_BYTES) {
        ESP_LOGW(TAG, "WS frame too large (%u bytes)", (unsigned)pkt.len);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = NULL;
    if (pkt.len > 0) {
        buf = heap_caps_malloc(pkt.len + 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            return ESP_ERR_NO_MEM;
        }
        pkt.payload = buf;
        ret = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (ret != ESP_OK) {
            heap_caps_free(buf);
            return ret;
        }
        buf[pkt.len] = '\0';
    }

    if (pkt.type != HTTPD_WS_TYPE_CLOSE) {
        bool newly_bound = false;
        int old_fd = -1;
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            s_last_rx_tick = xTaskGetTickCount();
            if (s_ws_fd != fd) {
                old_fd = s_ws_fd;
                s_ws_fd = fd;
                newly_bound = true;
            }
            xSemaphoreGive(s_mutex);
        }
        if (old_fd >= 0 && old_fd != fd && s_httpd != NULL) {
            ESP_LOGI(TAG, "Replacing previous WS client (fd=%d -> %d)", old_fd, fd);
            (void)httpd_sess_trigger_close(s_httpd, old_fd);
        }
        if (newly_bound) {
            ESP_LOGI(TAG, "WebSocket client active (fd=%d)", fd);
        }
    }

    if (pkt.type == HTTPD_WS_TYPE_TEXT && buf != NULL) {
        if (apply_json_payload((const char *)buf) != ESP_OK) {
            ESP_LOGW(TAG, "Ignored malformed WS JSON");
        }
    } else if (pkt.type == HTTPD_WS_TYPE_BINARY) {
        ESP_LOGI(TAG, "Artwork WS frame (%u bytes)", (unsigned)pkt.len);
        mark_activity_and_notify_link();
        if (s_on_art != NULL) {
            s_on_art((pkt.len == MEDIA_ARTWORK_BYTES) ? buf : NULL,
                     (pkt.len == MEDIA_ARTWORK_BYTES) ? pkt.len : 0,
                     s_cb_ctx);
        }
    } else if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        bool lost = false;
        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            if (s_ws_fd == fd) {
                s_ws_fd = -1;
                if (s_active) {
                    s_active = false;
                    memset(&s_state, 0, sizeof(s_state));
                    s_state.volume_pct = -1;
                    lost = true;
                }
            }
            xSemaphoreGive(s_mutex);
        }
        ESP_LOGI(TAG, "WebSocket client closed");
        if (lost && s_on_link != NULL) {
            s_on_link(false, s_cb_ctx);
        }
    }

    if (buf != NULL) {
        heap_caps_free(buf);
    }
    return ESP_OK;
}

static esp_err_t handle_media_post(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > (int)MEDIA_HTTP_MAX_BYTES) {
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid JSON size\"}");
    }

    char buf[MEDIA_HTTP_MAX_BYTES + 1U];
    int n = httpd_req_recv(req, buf, (size_t)req->content_len);
    if (n <= 0) {
        return send_json(req, "400 Bad Request", "{\"error\":\"read failed\"}");
    }
    buf[n] = '\0';

    if (apply_json_payload(buf) != ESP_OK) {
        return send_json(req, "400 Bad Request", "{\"error\":\"invalid JSON\"}");
    }
    return send_json(req, "200 OK", "{\"status\":\"ok\"}");
}

static esp_err_t handle_artwork_post(httpd_req_t *req)
{
    if (req->content_len == 0) {
        mark_activity_and_notify_link();
        if (s_on_art != NULL) {
            s_on_art(NULL, 0, s_cb_ctx);
        }
        return send_json(req, "200 OK", "{\"status\":\"cleared\"}");
    }

    if ((size_t)req->content_len != MEDIA_ARTWORK_BYTES) {
        return send_json(req, "400 Bad Request", "{\"error\":\"expected 14112 bytes (84x84 RGB565)\"}");
    }

    uint8_t *buf = heap_caps_malloc(MEDIA_ARTWORK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }

    size_t off = 0;
    int timeouts = 0;
    while (off < MEDIA_ARTWORK_BYTES) {
        int n = httpd_req_recv(req, (char *)(buf + off), MEDIA_ARTWORK_BYTES - off);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) {
            continue;
        }
        if (n <= 0) {
            heap_caps_free(buf);
            return send_json(req, "400 Bad Request", "{\"error\":\"incomplete artwork upload\"}");
        }
        off += (size_t)n;
        timeouts = 0;
    }

    mark_activity_and_notify_link();
    if (s_on_art != NULL) {
        s_on_art(buf, MEDIA_ARTWORK_BYTES, s_cb_ctx);
    }
    heap_caps_free(buf);
    return send_json(req, "200 OK", "{\"status\":\"ok\"}");
}

/* ---- Background ticker & async WS notify ----------------------------------------------- */
static void ws_send_work(void *arg)
{
    ws_action_work_t *work = (ws_action_work_t *)arg;
    if (work == NULL) {
        return;
    }

    if (s_httpd != NULL && work->fd >= 0 &&
        httpd_ws_get_fd_info(s_httpd, work->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)work->msg,
            .len = strlen(work->msg),
        };
        (void)httpd_ws_send_frame_async(s_httpd, work->fd, &frame);
    }
    free(work);
}

static void escape_json_copy(const char *in, char *out, size_t out_sz)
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

static int open_discovery_socket(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "Discovery UDP socket create failed");
        return -1;
    }
    int yes = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(MEDIA_DISCOVERY_PORT),
    };
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "Discovery UDP bind:%d failed (errno=%d)", MEDIA_DISCOVERY_PORT, errno);
        close(sock);
        return -1;
    }
    ESP_LOGI(TAG, "UDP discovery listening on port %d", MEDIA_DISCOVERY_PORT);
    return sock;
}

static void handle_discovery_probe(int disc_sock)
{
    char rx[64];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);
    ssize_t n = recvfrom(disc_sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &from_len);
    const size_t req_len = sizeof(MEDIA_DISCOVERY_REQ) - 1U;
    if (n < (ssize_t)req_len || memcmp(rx, MEDIA_DISCOVERY_REQ, req_len) != 0) {
        return;
    }
    if (!wifi_ota_is_connected()) {
        return;
    }

    char ip_buf[24] = { 0 };
    char ssid_buf[WIFI_OTA_SSID_MAX_LEN] = { 0 };
    char esc_ssid[80] = { 0 };
    (void)wifi_ota_get_ip_str(ip_buf, sizeof(ip_buf));
    (void)wifi_ota_get_active_ssid(ssid_buf, sizeof(ssid_buf));
    escape_json_copy(ssid_buf, esc_ssid, sizeof(esc_ssid));

    char reply[192];
    int rlen = snprintf(reply, sizeof(reply),
                        "{\"app\":\"desk_media_controller\",\"ip\":\"%s\",\"port\":%d,\"ssid\":\"%s\"}",
                        ip_buf, CONFIG_DMC_HTTP_PORT, esc_ssid);
    if (rlen > 0 && (size_t)rlen < sizeof(reply)) {
        (void)sendto(disc_sock, reply, (size_t)rlen, 0, (const struct sockaddr *)&from, from_len);
    }
}

static void media_tick_task(void *arg)
{
    (void)arg;
    const TickType_t ws_stale_ticks = pdMS_TO_TICKS(MEDIA_WS_STALE_TIMEOUT_MS);
    const TickType_t stale_ticks = pdMS_TO_TICKS(MEDIA_STALE_TIMEOUT_MS);
    const TickType_t tick_period = pdMS_TO_TICKS(1000);
    int disc_sock = open_discovery_socket();
    TickType_t next_tick = xTaskGetTickCount() + tick_period;

    for (;;) {
        for (;;) {
            TickType_t now_t = xTaskGetTickCount();
            int32_t rem_ticks = (int32_t)(next_tick - now_t);
            if (rem_ticks <= 0) {
                next_tick = now_t + tick_period;
                break;
            }
            if (disc_sock < 0) {
                vTaskDelay((TickType_t)rem_ticks);
                next_tick = xTaskGetTickCount() + tick_period;
                disc_sock = open_discovery_socket();
                break;
            }
            uint32_t rem_ms = (uint32_t)rem_ticks * portTICK_PERIOD_MS;
            if (rem_ms == 0U) {
                rem_ms = 1U;
            }
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(disc_sock, &rfds);
            struct timeval tv = {
                .tv_sec = (long)(rem_ms / 1000U),
                .tv_usec = (long)((rem_ms % 1000U) * 1000U),
            };
            int sel = select(disc_sock + 1, &rfds, NULL, NULL, &tv);
            if (sel > 0 && FD_ISSET(disc_sock, &rfds)) {
                handle_discovery_probe(disc_sock);
            } else if (sel < 0 && errno != EINTR) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        }

        bool went_stale = false;
        bool prog_tick = false;
        int stale_fd = -1;
        media_sync_state_t snapshot;

        if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            TickType_t now = xTaskGetTickCount();
            if (s_ws_fd >= 0) {
                bool ws_alive = (s_httpd != NULL &&
                                 httpd_ws_get_fd_info(s_httpd, s_ws_fd) == HTTPD_WS_CLIENT_WEBSOCKET);
                bool ws_timed_out = ((now - s_last_rx_tick) > ws_stale_ticks);
                if (!ws_alive || ws_timed_out) {
                    stale_fd = (ws_timed_out && ws_alive) ? s_ws_fd : -1;
                    s_ws_fd = -1;
                    if (s_active) {
                        s_active = false;
                        memset(&s_state, 0, sizeof(s_state));
                        s_state.volume_pct = -1;
                        went_stale = true;
                    }
                } else if (s_active && s_state.playing && s_state.duration_s > 0 &&
                           s_state.position_s < s_state.duration_s) {
                    s_state.position_s++;
                    snapshot = s_state;
                    prog_tick = true;
                }
            } else if (s_active) {
                if ((now - s_last_rx_tick) > stale_ticks) {
                    s_active = false;
                    memset(&s_state, 0, sizeof(s_state));
                    s_state.volume_pct = -1;
                    went_stale = true;
                } else if (s_state.playing && s_state.duration_s > 0 &&
                           s_state.position_s < s_state.duration_s) {
                    s_state.position_s++;
                    snapshot = s_state;
                    prog_tick = true;
                }
            }
            xSemaphoreGive(s_mutex);
        }

        if (stale_fd >= 0 && s_httpd != NULL) {
            ESP_LOGW(TAG, "WS RX watchdog timeout -> closing stale socket (fd=%d)", stale_fd);
            (void)httpd_sess_trigger_close(s_httpd, stale_fd);
        }

        if (went_stale && s_on_link != NULL) {
            ESP_LOGI(TAG, "Companion link inactive");
            s_on_link(false, s_cb_ctx);
        } else if (prog_tick && s_on_update != NULL) {
            s_on_update(&snapshot, MEDIA_SYNC_F_PROGRESS, s_cb_ctx);
        }
    }
}

/* ---- Public API ------------------------------------------------------------------------ */
esp_err_t media_sync_init(httpd_handle_t server)
{
    if (s_inited) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(server != NULL, ESP_ERR_INVALID_ARG, TAG, "null httpd");

    s_httpd = server;
    s_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc");

    static const httpd_uri_t ws_uri = {
        .uri = "/ws/media",
        .method = HTTP_GET,
        .handler = handle_ws_media,
        .is_websocket = true,
    };
    static const httpd_uri_t media_uri = {
        .uri = "/api/media",
        .method = HTTP_POST,
        .handler = handle_media_post,
    };
    static const httpd_uri_t art_uri = {
        .uri = "/api/artwork",
        .method = HTTP_POST,
        .handler = handle_artwork_post,
    };

    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_httpd, &ws_uri), TAG, "reg /ws/media");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_httpd, &media_uri), TAG, "reg /api/media");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_httpd, &art_uri), TAG, "reg /api/artwork");

    BaseType_t ok = xTaskCreatePinnedToCore(media_tick_task, "media_tick", MEDIA_TICK_TASK_STACK,
                                            NULL, MEDIA_TICK_TASK_PRIO, NULL, MEDIA_TICK_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "media_tick create");

    s_inited = true;
    ESP_LOGI(TAG, "Media sync endpoints registered (/ws/media, /api/media, /api/artwork)");
    return ESP_OK;
}

void media_sync_register_callbacks(media_sync_update_cb_t on_update,
                                 media_sync_art_cb_t on_art,
                                 media_sync_link_cb_t on_link,
                                 void *ctx)
{
    s_on_update = on_update;
    s_on_art = on_art;
    s_on_link = on_link;
    s_cb_ctx = ctx;
}

bool media_sync_is_active(void)
{
    bool active = false;
    if (s_mutex != NULL && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        active = s_active;
        xSemaphoreGive(s_mutex);
    }
    return active;
}

void media_sync_notify_action(const char *action_name)
{
    if (!s_inited || s_httpd == NULL || action_name == NULL) {
        return;
    }

    int fd = -1;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        fd = s_ws_fd;
        xSemaphoreGive(s_mutex);
    }
    if (fd < 0) {
        return;
    }

    ws_action_work_t *work = malloc(sizeof(ws_action_work_t));
    if (work == NULL) {
        return;
    }
    work->fd = fd;
    snprintf(work->msg, sizeof(work->msg), "{\"event\":\"action\",\"action\":\"%s\"}", action_name);

    if (httpd_queue_work(s_httpd, ws_send_work, work) != ESP_OK) {
        free(work);
    }
}

void media_sync_force_disconnect(const char *reason)
{
    if (!s_inited || s_mutex == NULL) {
        return;
    }

    int fd = -1;
    bool was_active = false;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        fd = s_ws_fd;
        was_active = s_active;
        s_ws_fd = -1;
        s_active = false;
        memset(&s_state, 0, sizeof(s_state));
        s_state.volume_pct = -1;
        xSemaphoreGive(s_mutex);
    }

    if (fd >= 0 && s_httpd != NULL) {
        (void)httpd_sess_trigger_close(s_httpd, fd);
    }
    if (was_active) {
        ESP_LOGI(TAG, "Forced disconnect (%s)", reason ? reason : "unknown");
        if (s_on_link != NULL) {
            s_on_link(false, s_cb_ctx);
        }
    }
}
