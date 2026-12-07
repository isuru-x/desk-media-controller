#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @name Multi-Wi-Fi limits */
/** @{ */
#define WIFI_OTA_MAX_PROFILES 4U
#define WIFI_OTA_SSID_MAX_LEN 33U
#define WIFI_OTA_BLE_SLOTS    4U
/** @} */

/** @brief Wi-Fi and provisioning lifecycle state. */
typedef enum {
    WIFI_OTA_STATE_OFF = 0,
    WIFI_OTA_STATE_CONNECTING,
    WIFI_OTA_STATE_CONNECTED,
    WIFI_OTA_STATE_SETUP_AP,
} wifi_ota_state_t;

/** @brief Public status snapshot of one saved Wi-Fi network profile. */
typedef struct {
    uint8_t profile_id;
    bool    occupied;
    bool    is_active;
    bool    is_connected;
    char    ssid[WIFI_OTA_SSID_MAX_LEN];
} wifi_ota_profile_info_t;

/** @brief Overall Wi-Fi manager status snapshot pushed to UI and callers. */
typedef struct {
    wifi_ota_state_t        state;
    uint8_t                 active_idx;
    bool                    scanning;
    bool                    hunting;
    char                    ip_str[24];
    wifi_ota_profile_info_t profiles[WIFI_OTA_MAX_PROFILES];
} wifi_ota_status_t;

/** @brief Callback fired on Wi-Fi/AP state changes; ip_str is non-NULL when CONNECTED or SETUP_AP. */
typedef void (*wifi_ota_state_cb_t)(wifi_ota_state_t state, const char *ip_str, void *ctx);

/** @brief Callback fired whenever saved Wi-Fi profiles or hunt/scan state changes. */
typedef void (*wifi_ota_profiles_cb_t)(const wifi_ota_status_t *st, void *ctx);

/**
 * @brief Initialize TCP/IP stack, Wi-Fi STA/SoftAP provisioning, and shared HTTP/OTA server.
 *
 * Loads up to 4 saved Wi-Fi profiles from NVS (migrating legacy single-network credentials or
 * Kconfig defaults if present), falling back to Setup SoftAP (192.168.4.1) if unconfigured
 * or unreachable. Idempotent.
 */
esp_err_t wifi_ota_init(void);

/** @brief Register callback for Wi-Fi state changes (NULL clears it). */
void wifi_ota_register_state_cb(wifi_ota_state_cb_t cb, void *ctx);

/** @brief Register callback for multi-Wi-Fi profile list/status updates (NULL clears it). */
void wifi_ota_register_profiles_cb(wifi_ota_profiles_cb_t cb, void *ctx);

/** @brief Snapshot current Wi-Fi state and all 4 profile slots safely. */
void wifi_ota_get_status(wifi_ota_status_t *out);

/** @brief Return the shared HTTP server handle for registering media_sync routes. */
httpd_handle_t wifi_ota_get_httpd(void);

/** @brief True when connected to a Wi-Fi AP with a valid IPv4 address. */
bool wifi_ota_is_connected(void);

/** @brief Copy active IPv4 string ("192.168.x.x" or "192.168.4.1") into buf. */
esp_err_t wifi_ota_get_ip_str(char *buf, size_t len);

/** @brief Copy the currently selected/connected Wi-Fi SSID into buf (empty string if none). */
esp_err_t wifi_ota_get_active_ssid(char *buf, size_t len);

/** @brief Persist Wi-Fi STA credentials into NVS ("wifi_cfg" namespace, multi-profile + legacy). */
esp_err_t wifi_ota_save_credentials(const char *ssid, const char *password);

/** @brief Clear stored Wi-Fi STA credentials from NVS so Setup AP starts on next boot. */
esp_err_t wifi_ota_clear_credentials(void);

/** @brief Switch live (non-blocking, no reboot) to a saved Wi-Fi profile [0..3]. */
esp_err_t wifi_ota_select_profile(uint8_t profile_id);

/** @brief Delete a saved Wi-Fi profile [0..3], switching away cleanly if it was active. */
esp_err_t wifi_ota_delete_profile(uint8_t profile_id);

/** @brief Switch live into Setup SoftAP (192.168.4.1) so user can add/switch Wi-Fi networks. */
esp_err_t wifi_ota_enter_setup_ap(void);

/** @brief Exit Setup SoftAP and reconnect to the active saved Wi-Fi profile (if any). */
esp_err_t wifi_ota_exit_setup_ap(void);

/** @brief Notify Wi-Fi manager that a BLE host connected on slot [0..3]; may auto-switch Wi-Fi. */
void wifi_ota_on_ble_connected(uint8_t ble_slot);

/** @brief Notify Wi-Fi manager that the BLE host disconnected (cancels any active auto-hunt). */
void wifi_ota_on_ble_disconnected(void);

/** @brief Notify Wi-Fi manager that companion media sync is active on current Wi-Fi for ble_slot. */
void wifi_ota_on_host_synced(uint8_t ble_slot);

/** @brief Notify Wi-Fi manager that companion media sync dropped; triggers delayed auto-hunt if BLE stays up. */
void wifi_ota_on_sync_lost(uint8_t ble_slot, bool ble_still_connected);

#ifdef __cplusplus
}
#endif
