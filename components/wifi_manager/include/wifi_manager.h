#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi_types.h"

#define WIFI_MANAGER_MAX_NETWORKS 8
#define WIFI_MANAGER_SSID_MAX     33

typedef struct {
    bool sta_connected;
    bool ap_active;
    bool has_credentials; /* at least one saved network */
    bool connecting;      /* an association attempt is in progress */
    uint8_t saved_count;
    char ssid[WIFI_MANAGER_SSID_MAX]; /* connected/connecting, or the only saved */
    char ip[16];
    char ap_ssid[WIFI_MANAGER_SSID_MAX];
    char ap_ip[16];
} wifi_status_t;

typedef struct {
    char ssid[WIFI_MANAGER_SSID_MAX];
    bool active;     /* currently connected */
    bool connecting; /* currently being tried */
} wifi_saved_network_t;

typedef void (*wifi_event_cb_t)(void);

esp_err_t wifi_manager_init(void);

/* Called from the Wi-Fi event task; must not block. */
void wifi_manager_set_event_callback(wifi_event_cb_t callback);

void wifi_manager_get_status(wifi_status_t *status);
bool wifi_manager_sta_connected(void);

/* Bring up the provisioning SoftAP if it is not already running. */
esp_err_t wifi_manager_enable_ap(void);

/*
 * Tear down the SoftAP and captive DNS (called when the QR/settings screen
 * closes). With saved networks the station stays up; without any network
 * Wi-Fi is stopped completely to save power.
 */
esp_err_t wifi_manager_disable_ap(void);

/*
 * Blocking scan. On success returns an allocated array that the caller must
 * release with wifi_manager_free_scan().
 */
esp_err_t wifi_manager_scan(wifi_ap_record_t **records, uint16_t *count);
void wifi_manager_free_scan(wifi_ap_record_t *records);

/*
 * Add or update a saved network (up to WIFI_MANAGER_MAX_NETWORKS) and ask the
 * connection manager to try it. No reboot is required.
 */
esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password);

/* Remove one saved network. Returns ESP_ERR_NOT_FOUND if it was not saved. */
esp_err_t wifi_manager_remove_network(const char *ssid);

/*
 * Copies up to max saved networks into out and returns the total number saved.
 * active/connecting describe the current association attempt.
 */
size_t wifi_manager_get_saved_networks(wifi_saved_network_t *out, size_t max);

/* Forget every saved network (used by the full reset flow). */
esp_err_t wifi_manager_forget_credentials(void);

/* Erase the whole NVS partition (all device settings). Reboot afterwards. */
esp_err_t wifi_manager_factory_reset(void);

/* Best URL for the settings page: STA IP if connected, otherwise SoftAP IP. */
esp_err_t wifi_manager_get_settings_url(char *buffer, size_t len);
