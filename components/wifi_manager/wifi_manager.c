#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi";

#define NVS_NAMESPACE "dex"
#define NVS_KEY_COUNT "wifi_count"
#define NVS_KEY_SSID_LEGACY "wifi_ssid"
#define NVS_KEY_PASS_LEGACY "wifi_pass"

#define AP_DEFAULT_IP "192.168.4.1"
#define PASSWORD_MAX 65

#define CONNECTED_BIT (1UL << 0)
#define FAILED_BIT (1UL << 1)

#define CONNECT_TIMEOUT_MS 15000
/* Slow background retry; disconnects and user actions still kick immediately. */
#define RETRY_INTERVAL_MS (5 * 60 * 1000)
#define SCAN_LOCK_TIMEOUT_MS 10000

typedef struct {
    char ssid[WIFI_MANAGER_SSID_MAX];
    char password[PASSWORD_MAX];
} wifi_network_t;

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static volatile bool s_wifi_started;
static volatile bool s_ap_active;
static volatile bool s_dns_run;
static volatile int s_dns_sock = -1;
static SemaphoreHandle_t s_dns_done;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_scan_lock;
static SemaphoreHandle_t s_conn_kick;
static EventGroupHandle_t s_conn_events;

static wifi_network_t s_networks[WIFI_MANAGER_MAX_NETWORKS];
static size_t s_count;

static bool s_sta_connected;
static bool s_connecting;
static char s_connected_ssid[WIFI_MANAGER_SSID_MAX];
static char s_connecting_ssid[WIFI_MANAGER_SSID_MAX];
static char s_ip[16];
static char s_ap_ssid[WIFI_MANAGER_SSID_MAX];

static wifi_event_cb_t s_event_cb;

static void notify(void)
{
    if (s_event_cb) {
        s_event_cb();
    }
}

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void kick_connect(void)
{
    if (s_conn_kick) {
        xSemaphoreGive(s_conn_kick);
    }
}

static void copy_ip(esp_netif_t *netif, char *out, size_t len)
{
    out[0] = '\0';
    if (netif == NULL) {
        return;
    }

    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
        esp_ip4addr_ntoa(&info.ip, out, (int)len);
    }
}

/* Keep a public resolver as a backup. The DHCP-provided DNS is still tried
 * first, so LAN names keep working; this only helps when the local resolver
 * cannot answer (for example, it blocks or fails a public Funnel name). */
static void ensure_dns_fallback(void)
{
    if (s_sta_netif == NULL) {
        return;
    }

    esp_netif_dns_info_t current;
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &current) ==
            ESP_OK &&
        current.ip.type == ESP_IPADDR_TYPE_V4) {
        char dns[IP4ADDR_STRLEN_MAX];
        esp_ip4addr_ntoa(&current.ip.u_addr.ip4, dns, sizeof(dns));
        ESP_LOGI(TAG, "DHCP DNS %s", dns);
    }

    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &current) !=
            ESP_OK ||
        ESP_IP_IS_ANY(current.ip)) {
        esp_netif_dns_info_t backup = { .ip = ESP_IP4ADDR_INIT(1, 1, 1, 1) };
        if (esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &backup) ==
            ESP_OK) {
            ESP_LOGI(TAG, "DNS backup set to 1.1.1.1");
        }
    }

    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_FALLBACK, &current) !=
            ESP_OK ||
        ESP_IP_IS_ANY(current.ip)) {
        esp_netif_dns_info_t fallback = { .ip = ESP_IP4ADDR_INIT(8, 8, 8, 8) };
        if (esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_FALLBACK,
                                   &fallback) == ESP_OK) {
            ESP_LOGI(TAG, "DNS fallback set to 8.8.8.8");
        }
    }
}

static void nvs_network_key(char *buffer, size_t len, char prefix, size_t index)
{
    snprintf(buffer, len, "wifi_%c%u", prefix, (unsigned)index);
}

/* Caller must hold s_lock. */
static esp_err_t persist_locked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, NVS_KEY_COUNT, (uint8_t)s_count);

    for (size_t i = 0; err == ESP_OK && i < WIFI_MANAGER_MAX_NETWORKS; i++) {
        char key[16];
        if (i < s_count) {
            nvs_network_key(key, sizeof(key), 's', i);
            err = nvs_set_str(handle, key, s_networks[i].ssid);
            if (err == ESP_OK) {
                nvs_network_key(key, sizeof(key), 'p', i);
                err = nvs_set_str(handle, key, s_networks[i].password);
            }
        } else {
            nvs_network_key(key, sizeof(key), 's', i);
            esp_err_t e = nvs_erase_key(handle, key);
            if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) {
                err = e;
            }
            if (err == ESP_OK) {
                nvs_network_key(key, sizeof(key), 'p', i);
                e = nvs_erase_key(handle, key);
                if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) {
                    err = e;
                }
            }
        }
    }

    if (err == ESP_OK) {
        esp_err_t e = nvs_erase_key(handle, NVS_KEY_SSID_LEGACY);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) {
            err = e;
        }
    }
    if (err == ESP_OK) {
        esp_err_t e = nvs_erase_key(handle, NVS_KEY_PASS_LEGACY);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) {
            err = e;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static size_t load_networks(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return 0;
    }

    size_t loaded = 0;
    uint8_t stored = 0;
    esp_err_t err = nvs_get_u8(handle, NVS_KEY_COUNT, &stored);

    if (err == ESP_OK) {
        if (stored > WIFI_MANAGER_MAX_NETWORKS) {
            stored = WIFI_MANAGER_MAX_NETWORKS;
        }

        for (size_t i = 0; i < stored; i++) {
            char key[16];
            char ssid[WIFI_MANAGER_SSID_MAX] = "";
            char password[PASSWORD_MAX] = "";
            size_t len = sizeof(ssid);

            nvs_network_key(key, sizeof(key), 's', i);
            if (nvs_get_str(handle, key, ssid, &len) != ESP_OK ||
                ssid[0] == '\0' || strlen(ssid) > 32) {
                continue;
            }

            len = sizeof(password);
            nvs_network_key(key, sizeof(key), 'p', i);
            if (nvs_get_str(handle, key, password, &len) != ESP_OK) {
                password[0] = '\0';
            }

            memcpy(s_networks[loaded].ssid, ssid, strlen(ssid) + 1);
            memcpy(s_networks[loaded].password, password, strlen(password) + 1);
            loaded++;
        }
    }

    bool migrate = false;
    if (loaded == 0) {
        char ssid[WIFI_MANAGER_SSID_MAX] = "";
        size_t len = sizeof(ssid);
        if (nvs_get_str(handle, NVS_KEY_SSID_LEGACY, ssid, &len) == ESP_OK &&
            ssid[0] != '\0' && strlen(ssid) <= 32) {
            char password[PASSWORD_MAX] = "";
            len = sizeof(password);
            if (nvs_get_str(handle, NVS_KEY_PASS_LEGACY, password, &len) !=
                ESP_OK) {
                password[0] = '\0';
            }

            memcpy(s_networks[0].ssid, ssid, strlen(ssid) + 1);
            memcpy(s_networks[0].password, password, strlen(password) + 1);
            loaded = 1;
            migrate = true;
            ESP_LOGI(TAG, "migrating legacy network \"%s\"", ssid);
        }
    }

    nvs_close(handle);
    s_count = loaded;

    if (migrate) {
        lock();
        if (persist_locked() != ESP_OK) {
            ESP_LOGW(TAG, "could not persist migrated network");
        }
        unlock();
    }

    for (size_t i = 0; i < loaded; i++) {
        ESP_LOGI(TAG, "saved network %u: \"%s\"", (unsigned)i, s_networks[i].ssid);
    }
    return loaded;
}

static void apply_ap_config(void)
{
    wifi_config_t config = {0};
    size_t ssid_len = strlen(s_ap_ssid);
    if (ssid_len > sizeof(config.ap.ssid)) {
        ssid_len = sizeof(config.ap.ssid);
    }

    memcpy(config.ap.ssid, s_ap_ssid, ssid_len);
    config.ap.ssid_len = (uint8_t)ssid_len;
    config.ap.channel = 6;
    config.ap.max_connection = 4;
    config.ap.authmode = WIFI_AUTH_OPEN;
    config.ap.pmf_cfg.required = false;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP config failed: %s", esp_err_to_name(err));
    }
}

static esp_err_t scan_internal(wifi_ap_record_t **records, uint16_t *count)
{
    *records = NULL;
    *count = 0;

    if (xSemaphoreTake(s_scan_lock, pdMS_TO_TICKS(SCAN_LOCK_TIMEOUT_MS)) !=
        pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    const wifi_scan_config_t config = {
        .show_hidden = false,
    };

    err = esp_wifi_scan_start(&config, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        goto out;
    }

    uint16_t found = 0;
    err = esp_wifi_scan_get_ap_num(&found);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan count failed: %s", esp_err_to_name(err));
        goto out;
    }
    if (found == 0) {
        goto out;
    }
    if (found > 32) {
        found = 32;
    }

    wifi_ap_record_t *list = calloc(found, sizeof(*list));
    if (list == NULL) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }

    uint16_t got = found;
    err = esp_wifi_scan_get_ap_records(&got, list);
    if (err != ESP_OK) {
        free(list);
        goto out;
    }

    *records = list;
    *count = got;

out:
    xSemaphoreGive(s_scan_lock);
    return err;
}

static bool try_connect(const char *ssid, const char *password)
{
    wifi_config_t config = {0};
    size_t ssid_len = strlen(ssid);
    size_t pass_len = strlen(password);

    if (ssid_len > sizeof(config.sta.ssid)) {
        ssid_len = sizeof(config.sta.ssid);
    }
    if (pass_len > sizeof(config.sta.password)) {
        pass_len = sizeof(config.sta.password);
    }

    memcpy(config.sta.ssid, ssid, ssid_len);
    memcpy(config.sta.password, password, pass_len);
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "STA config for \"%s\" failed: %s", ssid,
                 esp_err_to_name(err));
        return false;
    }

    lock();
    memcpy(s_connecting_ssid, ssid, strlen(ssid) + 1);
    s_connecting = true;
    unlock();
    xEventGroupClearBits(s_conn_events, CONNECTED_BIT | FAILED_BIT);
    notify();

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect to \"%s\" failed: %s", ssid, esp_err_to_name(err));
        lock();
        s_connecting = false;
        s_connecting_ssid[0] = '\0';
        unlock();
        notify();
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(
        s_conn_events, CONNECTED_BIT | FAILED_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    if (bits & CONNECTED_BIT) {
        return true;
    }

    /* A late disconnect event could otherwise be mistaken for a failure of
     * the next candidate, so drain it before moving on. */
    esp_wifi_disconnect();
    xEventGroupWaitBits(s_conn_events, FAILED_BIT, pdFALSE, pdFALSE,
                        pdMS_TO_TICKS(2000));

    lock();
    s_connecting = false;
    s_connecting_ssid[0] = '\0';
    unlock();
    notify();
    return false;
}

static bool network_is_saved(const char *ssid)
{
    bool found = false;

    lock();
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_networks[i].ssid, ssid) == 0) {
            found = true;
            break;
        }
    }
    unlock();
    return found;
}

static void connect_round(void)
{
    if (!s_wifi_started) {
        return;
    }

    wifi_network_t networks[WIFI_MANAGER_MAX_NETWORKS];
    size_t count = 0;

    lock();
    bool connected = s_sta_connected;
    count = s_count;
    memcpy(networks, s_networks, count * sizeof(networks[0]));
    unlock();

    if (connected || count == 0) {
        return;
    }

    wifi_ap_record_t *records = NULL;
    uint16_t record_count = 0;
    if (scan_internal(&records, &record_count) != ESP_OK) {
        records = NULL;
        record_count = 0;
    }

    int8_t best_rssi[WIFI_MANAGER_MAX_NETWORKS];
    for (size_t i = 0; i < WIFI_MANAGER_MAX_NETWORKS; i++) {
        best_rssi[i] = -128;
    }

    for (uint16_t r = 0; r < record_count; r++) {
        for (size_t i = 0; i < count; i++) {
            if (strncmp((const char *)records[r].ssid, networks[i].ssid,
                        sizeof(records[r].ssid)) == 0 &&
                records[r].rssi > best_rssi[i]) {
                best_rssi[i] = records[r].rssi;
            }
        }
    }
    wifi_manager_free_scan(records);

    /* Strongest visible network first; then the remaining saved networks in
     * their stored order so hidden APs still get a chance. */
    bool used[WIFI_MANAGER_MAX_NETWORKS] = {0};
    size_t order[WIFI_MANAGER_MAX_NETWORKS];
    size_t order_count = 0;

    for (;;) {
        int pick = -1;
        int8_t top = -128;
        for (size_t i = 0; i < count; i++) {
            if (!used[i] && best_rssi[i] > -128 && best_rssi[i] > top) {
                top = best_rssi[i];
                pick = (int)i;
            }
        }
        if (pick < 0) {
            break;
        }
        used[pick] = true;
        order[order_count++] = (size_t)pick;
    }
    for (size_t i = 0; i < count; i++) {
        if (!used[i]) {
            used[i] = true;
            order[order_count++] = i;
        }
    }

    for (size_t k = 0; k < order_count; k++) {
        size_t i = order[k];
        if (wifi_manager_sta_connected()) {
            break;
        }
        if (!s_wifi_started) {
            break;
        }
        if (!network_is_saved(networks[i].ssid)) {
            /* Removed while this round was scanning. */
            continue;
        }

        ESP_LOGI(TAG, "trying \"%s\" (%s)", networks[i].ssid,
                 best_rssi[i] > -128 ? "visible" : "not seen");
        if (try_connect(networks[i].ssid, networks[i].password)) {
            if (network_is_saved(networks[i].ssid)) {
                break;
            }
            /* Removed during association; drop it and try the next one. */
            esp_wifi_disconnect();
        }
    }
}

static void connect_task(void *arg)
{
    (void)arg;

    for (;;) {
        /* A kick asks for an immediate attempt; the timeout still provides a
         * slow poll so a router that comes back is eventually found. */
        if (xSemaphoreTake(s_conn_kick, pdMS_TO_TICKS(RETRY_INTERVAL_MS)) ==
            pdTRUE) {
            /* Give an HTTP response being written a moment to leave the
             * device before a scan can briefly disturb the SoftAP. */
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        connect_round();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *data)
{
    (void)arg;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "station started");
            kick_connect();
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *event =
                (wifi_event_sta_disconnected_t *)data;
            ESP_LOGW(TAG, "disconnected (reason %d)", event ? event->reason : -1);

            bool was_connecting;
            lock();
            was_connecting = s_connecting;
            s_sta_connected = false;
            s_ip[0] = '\0';
            unlock();

            if (was_connecting) {
                xEventGroupSetBits(s_conn_events, FAILED_BIT);
            } else {
                kick_connect();
            }
            notify();
            break;
        }

        case WIFI_EVENT_AP_START:
            s_ap_active = true;
            notify();
            break;

        case WIFI_EVENT_AP_STOP:
            s_ap_active = false;
            notify();
            break;

        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;

        lock();
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&event->ip_info.ip));
        s_sta_connected = true;
        if (s_connecting_ssid[0] != '\0') {
            memcpy(s_connected_ssid, s_connecting_ssid,
                   strlen(s_connecting_ssid) + 1);
        }
        s_connecting = false;
        s_connecting_ssid[0] = '\0';
        unlock();

        ensure_dns_fallback();

        xEventGroupSetBits(s_conn_events, CONNECTED_BIT);
        ESP_LOGI(TAG, "connected to \"%s\", IP %s", s_connected_ssid, s_ip);
        notify();
    }
}

static void dns_task(void *arg)
{
    (void)arg;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "captive DNS socket failed");
        s_dns_run = false;
        goto done;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "captive DNS bind failed");
        close(sock);
        s_dns_run = false;
        goto done;
    }

    /* Short receive timeout so stop_dns() is observed promptly. */
    struct timeval tv = {
        .tv_sec = 0,
        .tv_usec = 500 * 1000,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    s_dns_sock = sock;
    ESP_LOGI(TAG, "captive DNS listening on :53");

    while (s_dns_run) {
        uint8_t query[512];
        uint8_t response[512];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);

        int len = recvfrom(sock, query, sizeof(query), 0, (struct sockaddr *)&from,
                           &from_len);
        if (!s_dns_run) {
            break;
        }
        if (len < 12) {
            continue;
        }

        int pos = 12;
        bool done = false;
        while (pos < len && !done) {
            uint8_t label = query[pos];
            if (label == 0) {
                pos++;
                done = true;
            } else if ((label & 0xC0) == 0xC0) {
                pos += 2;
                done = true;
            } else {
                pos += label + 1;
            }
        }

        if (!done || pos + 4 > len) {
            continue;
        }

        uint16_t qtype = (uint16_t)((query[pos] << 8) | query[pos + 1]);
        int question_end = pos + 4;

        memcpy(response, query, (size_t)question_end);
        response[2] = 0x81; /* QR + RD */
        response[3] = 0x80; /* RA */
        response[6] = 0;
        response[7] = 0;
        response[8] = 0;
        response[9] = 0;
        response[10] = 0;
        response[11] = 0;

        int out_len = question_end;

        if (qtype == 1 && out_len + 16 <= (int)sizeof(response)) {
            response[6] = 0;
            response[7] = 1; /* one answer */
            response[out_len++] = 0xC0;
            response[out_len++] = 0x0C; /* pointer to question name */
            response[out_len++] = 0x00;
            response[out_len++] = 0x01; /* A */
            response[out_len++] = 0x00;
            response[out_len++] = 0x01; /* IN */
            response[out_len++] = 0x00;
            response[out_len++] = 0x00;
            response[out_len++] = 0x00;
            response[out_len++] = 0x3C; /* TTL 60s */
            response[out_len++] = 0x00;
            response[out_len++] = 0x04;
            response[out_len++] = 192;
            response[out_len++] = 168;
            response[out_len++] = 4;
            response[out_len++] = 1;
        }

        sendto(sock, response, (size_t)out_len, 0, (struct sockaddr *)&from,
               from_len);
    }

    /* Only clear the shared handle if a newer task has not replaced it. */
    if (s_dns_sock == sock) {
        s_dns_sock = -1;
    }
    close(sock);
    ESP_LOGI(TAG, "captive DNS stopped");

done:
    if (s_dns_done) {
        xSemaphoreGive(s_dns_done);
    }
    vTaskDelete(NULL);
}

static void start_dns(void)
{
    if (s_dns_run) {
        return;
    }
    s_dns_run = true;

    /* Clear any completion token left by a previous task. */
    if (s_dns_done) {
        xSemaphoreTake(s_dns_done, 0);
    }

    if (xTaskCreate(dns_task, "captive_dns", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start captive DNS task");
        s_dns_run = false;
    }
}

static void stop_dns(void)
{
    if (!s_dns_run) {
        return;
    }
    s_dns_run = false;

    /* Unblock recvfrom() now; the task closes its descriptor. */
    if (s_dns_sock >= 0) {
        shutdown(s_dns_sock, SHUT_RDWR);
    }

    /* Wait for the task to leave before a new one can bind port 53. */
    if (s_dns_done) {
        xSemaphoreTake(s_dns_done, pdMS_TO_TICKS(2000));
    }
    s_dns_sock = -1;
}

esp_err_t wifi_manager_enable_ap(void)
{
    if (s_ap_active) {
        return ESP_OK;
    }

    if (!s_wifi_started) {
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG,
                            "set APSTA mode");
        apply_ap_config();
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start wifi");
        s_wifi_started = true;
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    } else {
        wifi_mode_t mode = WIFI_MODE_NULL;
        ESP_RETURN_ON_ERROR(esp_wifi_get_mode(&mode), TAG, "get wifi mode");
        if (mode != WIFI_MODE_APSTA) {
            ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG,
                                "switch to APSTA");
        }
        apply_ap_config();
    }

    s_ap_active = true;
    start_dns();
    kick_connect();
    ESP_LOGI(TAG, "provisioning AP \"%s\" up at %s", s_ap_ssid, AP_DEFAULT_IP);
    return ESP_OK;
}

esp_err_t wifi_manager_disable_ap(void)
{
    if (!s_ap_active) {
        return ESP_OK;
    }

    stop_dns();

    if (s_wifi_started) {
        bool have_networks;
        lock();
        have_networks = s_count > 0;
        unlock();

        if (have_networks) {
            esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "could not switch back to STA: %s",
                         esp_err_to_name(err));
            }
            kick_connect();
        } else {
            esp_wifi_stop();
            s_wifi_started = false;

            lock();
            s_sta_connected = false;
            s_connecting = false;
            s_connected_ssid[0] = '\0';
            s_connecting_ssid[0] = '\0';
            s_ip[0] = '\0';
            unlock();
            xEventGroupClearBits(s_conn_events, CONNECTED_BIT | FAILED_BIT);
        }
    }

    s_ap_active = false;
    ESP_LOGI(TAG, "provisioning AP stopped");
    notify();
    return ESP_OK;
}

esp_err_t wifi_manager_init(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "event loop");
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(s_sta_netif && s_ap_netif, ESP_FAIL, TAG, "create netifs");

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "wifi storage");

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL),
                        TAG, "wifi event handler");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL),
                        TAG, "ip event handler");

    s_lock = xSemaphoreCreateMutex();
    s_scan_lock = xSemaphoreCreateMutex();
    s_conn_kick = xSemaphoreCreateBinary();
    s_conn_events = xEventGroupCreate();
    s_dns_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_lock && s_scan_lock && s_conn_kick && s_conn_events &&
                            s_dns_done,
                        ESP_ERR_NO_MEM, TAG, "create sync primitives");

    uint8_t mac[6] = {0};
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), TAG, "read MAC");
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "dex-%02x%02x", mac[4], mac[5]);

    load_networks();

    if (xTaskCreate(connect_task, "wifi_connect", 6144, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    if (s_count > 0) {
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set STA mode");
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start wifi");
        s_wifi_started = true;
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    } else {
        /* Keep Wi-Fi (and its radio) off until the QR/settings screen opens. */
        ESP_LOGI(TAG, "no saved networks yet; Wi-Fi idle until setup");
    }

    ESP_LOGI(TAG, "ready (%u saved network%s, AP SSID %s)", (unsigned)s_count,
             s_count == 1 ? "" : "s", s_ap_ssid);
    return ESP_OK;
}

void wifi_manager_set_event_callback(wifi_event_cb_t callback)
{
    s_event_cb = callback;
}

void wifi_manager_get_status(wifi_status_t *status)
{
    if (status == NULL) {
        return;
    }

    memset(status, 0, sizeof(*status));

    lock();
    status->sta_connected = s_sta_connected;
    status->connecting = s_connecting;
    status->has_credentials = s_count > 0;
    status->saved_count = (uint8_t)s_count;

    if (s_sta_connected) {
        snprintf(status->ssid, sizeof(status->ssid), "%s", s_connected_ssid);
        snprintf(status->ip, sizeof(status->ip), "%s", s_ip);
    } else if (s_connecting) {
        snprintf(status->ssid, sizeof(status->ssid), "%s", s_connecting_ssid);
    } else if (s_count == 1) {
        snprintf(status->ssid, sizeof(status->ssid), "%s", s_networks[0].ssid);
    }
    unlock();

    status->ap_active = s_ap_active;
    snprintf(status->ap_ssid, sizeof(status->ap_ssid), "%s", s_ap_ssid);
    copy_ip(s_ap_netif, status->ap_ip, sizeof(status->ap_ip));
    if (status->ap_ip[0] == '\0') {
        snprintf(status->ap_ip, sizeof(status->ap_ip), "%s", AP_DEFAULT_IP);
    }
}

bool wifi_manager_sta_connected(void)
{
    lock();
    bool connected = s_sta_connected;
    unlock();
    return connected;
}

esp_err_t wifi_manager_scan(wifi_ap_record_t **records, uint16_t *count)
{
    ESP_RETURN_ON_FALSE(records && count, ESP_ERR_INVALID_ARG, TAG,
                        "invalid scan args");
    *records = NULL;
    *count = 0;

    ESP_RETURN_ON_FALSE(s_wifi_started, ESP_ERR_INVALID_STATE, TAG,
                        "wifi not started");

    return scan_internal(records, count);
}

void wifi_manager_free_scan(wifi_ap_record_t *records)
{
    free(records);
}

esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(ssid != NULL, ESP_ERR_INVALID_ARG, TAG, "missing ssid");
    size_t ssid_len = strlen(ssid);
    size_t pass_len = password ? strlen(password) : 0;
    ESP_RETURN_ON_FALSE(ssid_len > 0 && ssid_len <= 32, ESP_ERR_INVALID_ARG, TAG,
                        "ssid must be 1..32 bytes");
    ESP_RETURN_ON_FALSE(pass_len <= 64, ESP_ERR_INVALID_ARG, TAG,
                        "password too long");

    wifi_network_t backup[WIFI_MANAGER_MAX_NETWORKS];
    size_t old_count;

    lock();
    memcpy(backup, s_networks, sizeof(s_networks));
    old_count = s_count;

    size_t index = s_count;
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_networks[i].ssid, ssid) == 0) {
            index = i;
            break;
        }
    }

    if (index == s_count) {
        if (s_count >= WIFI_MANAGER_MAX_NETWORKS) {
            unlock();
            ESP_LOGW(TAG, "all %u network slots are full",
                     (unsigned)WIFI_MANAGER_MAX_NETWORKS);
            return ESP_ERR_INVALID_STATE;
        }
        s_count++;
    }

    memcpy(s_networks[index].ssid, ssid, ssid_len + 1);
    memcpy(s_networks[index].password, password ? password : "",
           pass_len + 1);

    esp_err_t err = persist_locked();
    if (err != ESP_OK) {
        memcpy(s_networks, backup, sizeof(s_networks));
        s_count = old_count;
    }
    unlock();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved network \"%s\" (%u/%u)", ssid,
                 (unsigned)s_count, (unsigned)WIFI_MANAGER_MAX_NETWORKS);
        kick_connect();
    }
    return err;
}

esp_err_t wifi_manager_remove_network(const char *ssid)
{
    ESP_RETURN_ON_FALSE(ssid != NULL && ssid[0] != '\0', ESP_ERR_INVALID_ARG,
                        TAG, "missing ssid");

    wifi_network_t backup[WIFI_MANAGER_MAX_NETWORKS];
    size_t old_count;
    bool was_active = false;
    bool was_connecting = false;

    lock();
    memcpy(backup, s_networks, sizeof(s_networks));
    old_count = s_count;

    size_t index = s_count;
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_networks[i].ssid, ssid) == 0) {
            index = i;
            break;
        }
    }

    if (index == s_count) {
        unlock();
        return ESP_ERR_NOT_FOUND;
    }

    was_active = s_sta_connected && strcmp(s_connected_ssid, ssid) == 0;
    was_connecting = s_connecting && strcmp(s_connecting_ssid, ssid) == 0;

    for (size_t i = index; i + 1 < s_count; i++) {
        s_networks[i] = s_networks[i + 1];
    }
    s_count--;
    memset(&s_networks[s_count], 0, sizeof(s_networks[0]));

    esp_err_t err = persist_locked();
    if (err != ESP_OK) {
        memcpy(s_networks, backup, sizeof(s_networks));
        s_count = old_count;
    }
    unlock();

    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "removed network \"%s\"", ssid);
    if (was_active || was_connecting) {
        esp_wifi_disconnect();
    }
    kick_connect();
    return ESP_OK;
}

size_t wifi_manager_get_saved_networks(wifi_saved_network_t *out, size_t max)
{
    if (out == NULL || max == 0) {
        return 0;
    }

    lock();
    size_t total = s_count;
    size_t copy = total < max ? total : max;
    for (size_t i = 0; i < copy; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].ssid, sizeof(out[i].ssid), "%s", s_networks[i].ssid);
        out[i].active =
            s_sta_connected && strcmp(s_connected_ssid, s_networks[i].ssid) == 0;
        out[i].connecting =
            s_connecting &&
            strcmp(s_connecting_ssid, s_networks[i].ssid) == 0;
    }
    unlock();
    return total;
}

esp_err_t wifi_manager_forget_credentials(void)
{
    lock();
    bool was_active = s_sta_connected || s_connecting;
    memset(s_networks, 0, sizeof(s_networks));
    s_count = 0;
    esp_err_t err = persist_locked();
    unlock();

    if (err == ESP_OK) {
        if (was_active && s_wifi_started) {
            esp_wifi_disconnect();
        }
        kick_connect();
    }
    return err;
}

esp_err_t wifi_manager_factory_reset(void)
{
    ESP_LOGW(TAG, "erasing all NVS settings");
    return nvs_flash_erase();
}

esp_err_t wifi_manager_get_settings_url(char *buffer, size_t len)
{
    ESP_RETURN_ON_FALSE(buffer && len > 0, ESP_ERR_INVALID_ARG, TAG,
                        "invalid url buffer");

    bool connected;
    char ip[16];

    lock();
    connected = s_sta_connected;
    snprintf(ip, sizeof(ip), "%s", s_ip);
    unlock();

    if (connected && ip[0] != '\0') {
        snprintf(buffer, len, "http://%s/", ip);
        return ESP_OK;
    }

    char ap_ip[16] = AP_DEFAULT_IP;
    copy_ip(s_ap_netif, ap_ip, sizeof(ap_ip));
    if (ap_ip[0] == '\0') {
        snprintf(ap_ip, sizeof(ap_ip), "%s", AP_DEFAULT_IP);
    }

    snprintf(buffer, len, "http://%s/", ap_ip);
    return ESP_OK;
}
