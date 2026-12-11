#include "app_config.h"
#include "battery.h"
#include "board.h"
#include "epaper.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "i2c_bus.h"
#include "net_client.h"
#include "nvs_flash.h"
#include "recorder.h"
#include "storage.h"
#include "time_sync.h"
#include "ui.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "app";

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "erasing incompatible NVS partition");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void on_wifi_event(void)
{
    ui_notify_wifi_changed();
    if (wifi_manager_sta_connected()) {
        ESP_LOGI(TAG, "wifi connected at %lld ms", esp_timer_get_time() / 1000);
        /* HTTPS endpoints (including Tailscale MagicDNS names) need a valid
         * wall clock for certificate validation. */
        time_sync_start();
        net_client_kick(NET_KICK_WIFI);
    }
}

static void on_net_event(void)
{
    ui_notify_net_changed();
}

static void on_recorder_event(void)
{
    ui_notify_recorder_changed();

    recorder_status_t status;
    recorder_get_status(&status);
    if (!status.recording) {
        net_client_kick(NET_KICK_RECORDING);
    }
}

void app_main(void)
{
    int64_t boot_start = esp_timer_get_time();

    /* Latch battery power before anything else can take time. On a battery
     * power-on this must happen before the PWR button is released. */
    ESP_ERROR_CHECK(board_init());

    ESP_LOGI(TAG, "dex starting");
    esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
    if (wake != ESP_SLEEP_WAKEUP_UNDEFINED) {
        ESP_LOGI(TAG, "wake cause %d at %lld ms", (int)wake,
                 (esp_timer_get_time() - boot_start) / 1000);
    }
    ESP_LOGI(TAG, "board ready at %lld ms",
             (esp_timer_get_time() - boot_start) / 1000);

    init_nvs();
    ESP_ERROR_CHECK(app_config_init());
    ESP_ERROR_CHECK(i2c_bus_init());
    ESP_ERROR_CHECK(storage_init());
    ESP_ERROR_CHECK(battery_init());
    ESP_ERROR_CHECK(epd_init());

    wifi_manager_set_event_callback(on_wifi_event);
    esp_err_t err = wifi_manager_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init failed: %s", esp_err_to_name(err));
    }

    if (recorder_init() != ESP_OK) {
        ESP_LOGE(TAG, "recorder init failed");
    }
    recorder_set_event_callback(on_recorder_event);

    if (net_client_init() != ESP_OK) {
        ESP_LOGE(TAG, "network client init failed");
    }
    net_client_set_event_callback(on_net_event);

    err = web_server_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "web server init failed: %s", esp_err_to_name(err));
    }

    /* System PM/DFS is intentionally disabled in sdkconfig: its idle ISR hook
     * can deadlock with a flash erase on the other core (NVS cache/settings). */

    ESP_ERROR_CHECK(ui_start());
    ESP_LOGI(TAG, "ui started at %lld ms",
             (esp_timer_get_time() - boot_start) / 1000);

    /* Boot-time checks: the UI redraws when they finish. */
    net_client_kick(NET_KICK_ACTION);
    if (wifi_manager_sta_connected()) {
        net_client_kick(NET_KICK_WIFI);
    }

    ESP_LOGI(TAG, "ready at %lld ms",
             (esp_timer_get_time() - boot_start) / 1000);
}
