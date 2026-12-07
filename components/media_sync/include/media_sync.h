#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @name Partial update bitmask flags passed to media_sync_update_cb_t */
/** @{ */
#define MEDIA_SYNC_F_TRACK    (1U << 0)
#define MEDIA_SYNC_F_PLAYING  (1U << 1)
#define MEDIA_SYNC_F_PROGRESS (1U << 2)
#define MEDIA_SYNC_F_VOLUME   (1U << 3)
#define MEDIA_SYNC_F_MUTED    (1U << 4)
#define MEDIA_SYNC_F_HOST     (1U << 5)
/** @} */

/** @brief Active media application reported by the companion agent. */
typedef enum {
    MEDIA_SYNC_SRC_NONE = 0,
    MEDIA_SYNC_SRC_SPOTIFY,
    MEDIA_SYNC_SRC_YOUTUBE_MUSIC,
} media_sync_source_t;

/** @brief Snapshot of synced host media state. */
typedef struct {
    char title[96];
    char artist[96];
    char host_name[24];
    media_sync_source_t source;
    bool playing;
    bool muted;
    uint32_t position_s;
    uint32_t duration_s;
    int8_t volume_pct; /**< 0..100 when reported by host, or -1 if unknown */
} media_sync_state_t;

typedef void (*media_sync_update_cb_t)(const media_sync_state_t *state, uint32_t changed_mask, void *ctx);
typedef void (*media_sync_art_cb_t)(const uint8_t *rgb565, size_t len, void *ctx);
typedef void (*media_sync_link_cb_t)(bool active, void *ctx);

/**
 * @brief Register WebSocket (/ws/media) and REST (/api/media, /api/artwork) endpoints on server
 *        and start the 1 Hz playback progress ticker task.
 */
esp_err_t media_sync_init(httpd_handle_t server);

/** @brief Register callbacks invoked when metadata, album art, or sync link state changes. */
void media_sync_register_callbacks(media_sync_update_cb_t on_update,
                                 media_sync_art_cb_t on_art,
                                 media_sync_link_cb_t on_link,
                                 void *ctx);

/** @brief True while a WebSocket companion is connected or HTTP updates arrived recently. */
bool media_sync_is_active(void);

/**
 * @brief Push an action event ("play_pause", "next", "prev", "vol_up", "vol_down", "mute")
 *        over WebSocket so the host companion immediately re-polls OS media/volume state.
 */
void media_sync_notify_action(const char *action_name);

/**
 * @brief Immediately drop active companion sync state and trigger close of any open
 *        WebSocket client (for example when ESP32 Wi-Fi disconnects).
 */
void media_sync_force_disconnect(const char *reason);

#ifdef __cplusplus
}
#endif
