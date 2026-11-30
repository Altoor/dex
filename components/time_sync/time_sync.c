#include "time_sync.h"

#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"

static const char *TAG = "time";

/* 2023-11-14T22:13:20Z. Anything newer is a sane certificate-validation time. */
#define TIME_SYNC_VALID_AFTER 1700000000L

static bool s_started;

static void on_sync(struct timeval *tv)
{
    (void)tv;
    time_t now = 0;
    time(&now);
    ESP_LOGI(TAG, "clock synchronised (%lld)", (long long)now);
}

esp_err_t time_sync_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    if (time_sync_is_valid()) {
        s_started = true;
        return ESP_OK;
    }

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.start = true;
    config.wait_for_sync = false;
    config.sync_cb = on_sync;

    esp_err_t err = esp_netif_sntp_init(&config);
    if (err == ESP_ERR_INVALID_STATE) {
        /* Already initialised by an earlier call or another component. */
        err = esp_netif_sntp_start();
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP start failed: %s", esp_err_to_name(err));
        return err;
    }

    s_started = true;
    ESP_LOGI(TAG, "SNTP started");
    return ESP_OK;
}

bool time_sync_is_valid(void)
{
    time_t now = 0;
    time(&now);
    return now > (time_t)TIME_SYNC_VALID_AFTER;
}
