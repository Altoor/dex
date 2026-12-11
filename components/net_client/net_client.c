#include "net_client.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "recorder.h"
#include "wifi_manager.h"

static const char *TAG = "net";

/* Tailscale Funnel uses Let's Encrypt. Pinning the current Let's Encrypt roots
 * for *.ts.net lets mbedTLS stop at Root YE instead of walking through the
 * server's cross-signed X2/X1 chain, which needs an RSA verify and extra heap
 * during the handshake. Other HTTPS hosts still use the full CA bundle. */
extern const char tailnet_ca_pem_start[] asm("_binary_tailnet_ca_pem_start");
extern const char tailnet_ca_pem_end[] asm("_binary_tailnet_ca_pem_end");

#define HTTP_TIMEOUT_MS   15000
#define BODY_BUF_SIZE     32768
#define MAX_OUTSTANDING   8

/* Background work is intentionally slow to save battery. Actions such as a
 * button press, a finished recording, or a fresh Wi-Fi connection still kick
 * the worker immediately. */
#define POLL_INTERVAL_MS  (5 * 60 * 1000)
#define FORCE_POLL_MIN_MS 3000
#define POLL_TIMER_US     (5LL * 60 * 1000 * 1000)
#define MULTIPART_BOUNDARY "dexboundary7MA4YWxkTrZu0gW"

_Static_assert(NET_TODO_CATEGORY_SLOTS >= APP_CONFIG_CATEGORY_MAX,
               "todo category slots must cover the configurable categories");

/* Durable copy of the last successfully fetched todo list. It lets the home
 * screen keep showing the last known list while offline and while powered off. */
#define TODO_NVS_NAMESPACE "dextodo"
#define TODO_NVS_KEY       "todos"
#define TODO_CACHE_MAGIC   0x31544454u /* "TDT1" */
#define TODO_CACHE_VERSION 5

/* The panel can show about 60 characters in three lines, so a 64-byte slot is
 * plenty. Keeping the cache smaller also leaves room for the old and new blob
 * to coexist while NVS replaces them. Every list is capped at five rows. */
#define TODO_CACHE_NAME_MAX 64
#define TODO_CACHE_DUE_MAX  16

typedef struct {
    char name[TODO_CACHE_NAME_MAX];
    char due[TODO_CACHE_DUE_MAX];
    char category[NET_TODO_CATEGORY_MAX];
    uint8_t done;
} todo_cache_item_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t all_count;
    uint8_t category_count;
    uint8_t have_data;
    uint8_t category_counts[NET_TODO_CATEGORY_SLOTS];
    uint8_t reserved[2];
    char category_names[NET_TODO_CATEGORY_SLOTS][NET_TODO_CATEGORY_MAX];
    todo_cache_item_t all_items[NET_TODO_MAX];
    todo_cache_item_t category_items[NET_TODO_CATEGORY_SLOTS][NET_TODO_MAX];
} todo_cache_t;

typedef enum {
    MSG_REFRESH = 0,
    MSG_SEND_ONLY,
} msg_kind_t;

typedef struct {
    msg_kind_t kind;
    bool force_poll;
    /* Timer-driven refresh: only wake the UI if a displayed value changed. */
    bool periodic;
} net_msg_t;

typedef struct {
    bool active;
    char id[APP_CONFIG_ID_MAX];
    int64_t last_poll_ms;
} outstanding_t;

typedef struct {
    net_todo_t all[NET_TODO_MAX];
    uint8_t all_count;
    net_todo_t category[NET_TODO_CATEGORY_SLOTS][NET_TODO_MAX];
    uint8_t category_counts[NET_TODO_CATEGORY_SLOTS];
    char category_names[NET_TODO_CATEGORY_SLOTS][NET_TODO_CATEGORY_MAX];
    uint8_t category_total;
    bool todo_have_data;
    char message[NET_STATUS_MAX];
    char error[NET_ERROR_MAX];
    uint32_t outstanding;
} net_snapshot_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;

static net_event_cb_t s_event_cb;
static volatile bool s_inflight;
static volatile uint32_t s_outstanding;

static net_todo_t s_todo;
static net_todo_t s_all_todos[NET_TODO_ALL_MAX];
static uint8_t s_all_count;
static net_todo_t s_category_todos[NET_TODO_CATEGORY_SLOTS][NET_TODO_MAX];
static uint8_t s_category_counts[NET_TODO_CATEGORY_SLOTS];
static char s_category_names[NET_TODO_CATEGORY_SLOTS][NET_TODO_CATEGORY_MAX];
static uint8_t s_category_total;
static net_todo_t s_all_fetch[NET_TODO_ALL_MAX];
static net_todo_t s_category_fetch[NET_TODO_MAX];
static net_todo_t s_next_category_todos[NET_TODO_CATEGORY_SLOTS][NET_TODO_MAX];
static uint8_t s_next_category_counts[NET_TODO_CATEGORY_SLOTS];
static bool s_have_data;
static char s_message[NET_STATUS_MAX];
static char s_error[NET_ERROR_MAX];
static int64_t s_last_poll_ms;
static int64_t s_last_fetch_ms;
static outstanding_t s_slots[MAX_OUTSTANDING];
/* Kept out of the heap so the TLS handshake always has a large contiguous
 * block available for its own buffers and certificate verification. */
static char s_body[BODY_BUF_SIZE];
static todo_cache_t s_todo_cache;
static net_snapshot_t s_snapshot_before;
static net_snapshot_t s_snapshot_after;

static void notify(void)
{
    if (s_event_cb) {
        s_event_cb();
    }
}

/* Values the UI can render from this component. Used to suppress redraws for
 * periodic refreshes that returned exactly the same state. */
static void take_snapshot(net_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    uint8_t all_count = s_all_count > NET_TODO_MAX ? NET_TODO_MAX : s_all_count;
    snapshot->all_count = all_count;
    memcpy(snapshot->all, s_all_todos, (size_t)all_count * sizeof(net_todo_t));
    snapshot->category_total = s_category_total;
    memcpy(snapshot->category_counts, s_category_counts,
           sizeof(snapshot->category_counts));
    memcpy(snapshot->category_names, s_category_names,
           sizeof(snapshot->category_names));
    memcpy(snapshot->category, s_category_todos,
           sizeof(snapshot->category));
    snapshot->todo_have_data = s_have_data;
    snprintf(snapshot->message, sizeof(snapshot->message), "%s", s_message);
    snprintf(snapshot->error, sizeof(snapshot->error), "%s", s_error);
    snapshot->outstanding = s_outstanding;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void set_message(const char *text)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    snprintf(s_message, sizeof(s_message), "%s", text ? text : "");
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void set_error(const char *text)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    snprintf(s_error, sizeof(s_error), "%s", text ? text : "");
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void clear_error(void)
{
    set_error("");
}

/* -------------------------------------------------------------- helpers -- */

/* printf into a fixed buffer and report truncation instead of hiding it. */
static bool format_string(char *out, size_t len, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(out, len, fmt, args);
    va_end(args);
    return written >= 0 && (size_t)written < len;
}

static void build_auth(const app_config_t *cfg, bool dynamic, char *out,
                       size_t len)
{
    const char *key = dynamic ? cfg->dynamic_key : cfg->standard_key;
    if (!format_string(out, len, "Bearer %s", key)) {
        out[0] = '\0';
    }
}

static bool url_is_tailnet(const char *url)
{
    const char *host = strstr(url, "://");
    if (host == NULL) {
        return false;
    }
    host += 3;

    size_t host_len = strcspn(host, "/:?#");
    static const char suffix[] = ".ts.net";
    size_t suffix_len = sizeof(suffix) - 1;
    return host_len > suffix_len &&
           strncasecmp(host + host_len - suffix_len, suffix, suffix_len) == 0;
}

static void apply_tls_config(esp_http_client_config_t *cfg, const char *url)
{
    if (url_is_tailnet(url)) {
        cfg->cert_pem = tailnet_ca_pem_start;
        cfg->cert_len = (size_t)(tailnet_ca_pem_end - tailnet_ca_pem_start);
    } else {
        cfg->crt_bundle_attach = esp_crt_bundle_attach;
    }
}

/*
 * Read the whole response into s_body (bounded). Status snapshots include the
 * flow steps, so a single fixed-size read could truncate valid JSON.
 */
static void read_body(esp_http_client_handle_t client)
{
    int total = 0;

    while (total < BODY_BUF_SIZE - 1) {
        int got = esp_http_client_read(client, s_body + total,
                                       BODY_BUF_SIZE - 1 - total);
        if (got <= 0) {
            break;
        }
        total += got;
    }
    s_body[total] = '\0';

    /* Drain any remainder so the connection closes cleanly. */
    char scratch[128];
    while (esp_http_client_read(client, scratch, sizeof(scratch)) > 0) {
    }
}

static esp_err_t http_get(const char *url, const char *auth, int *status)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    apply_tls_config(&cfg, url);

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Accept", "application/json");

    esp_err_t err = esp_http_client_open(client, 0);
    *status = 0;

    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        *status = esp_http_client_get_status_code(client);
        read_body(client);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static void json_to_text(cJSON *item, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    out[0] = '\0';
    if (item == NULL) {
        return;
    }
    if (cJSON_IsString(item)) {
        snprintf(out, len, "%s", item->valuestring ? item->valuestring : "");
        return;
    }
    if (cJSON_IsNull(item)) {
        return;
    }
    char *text = cJSON_PrintUnformatted(item);
    if (text) {
        snprintf(out, len, "%s", text);
        cJSON_free(text);
    }
}

/* ---------------------------------------------------------- outstanding -- */

static void add_outstanding(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        return;
    }

    for (int i = 0; i < MAX_OUTSTANDING; i++) {
        if (s_slots[i].active && strcmp(s_slots[i].id, id) == 0) {
            return;
        }
    }

    int slot = -1;
    for (int i = 0; i < MAX_OUTSTANDING; i++) {
        if (!s_slots[i].active) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        /* Drop the oldest tracked request; the upload itself already succeeded. */
        memmove(&s_slots[0], &s_slots[1], sizeof(s_slots[0]) * (MAX_OUTSTANDING - 1));
        slot = MAX_OUTSTANDING - 1;
        s_outstanding--;
        if (s_outstanding > MAX_OUTSTANDING) {
            s_outstanding = MAX_OUTSTANDING;
        }
    }

    s_slots[slot].active = true;
    snprintf(s_slots[slot].id, sizeof(s_slots[slot].id), "%s", id);
    s_slots[slot].last_poll_ms = 0;
    s_outstanding++;
}

static void finish_slot(int index, const char *status, cJSON *result,
                        const char *error)
{
    app_result_t res = {0};
    snprintf(res.request_id, sizeof(res.request_id), "%s", s_slots[index].id);
    snprintf(res.status, sizeof(res.status), "%s", status ? status : "");
    json_to_text(result, res.result, sizeof(res.result));
    if (error) {
        snprintf(res.error, sizeof(res.error), "%s", error);
    }
    app_config_set_result(&res);

    s_slots[index].active = false;
    if (s_outstanding > 0) {
        s_outstanding--;
    }

    ESP_LOGI(TAG, "request %s -> %s", res.request_id, res.status);
}

static bool is_terminal(const char *status)
{
    return status != NULL &&
           (strcmp(status, "completed") == 0 || strcmp(status, "failed") == 0 ||
            strcmp(status, "cancelled") == 0);
}

static void poll_one(int index, const app_config_t *cfg)
{
    char url[512];
    if (!format_string(url, sizeof(url), "%s/hooks/%s/requests/%s",
                       cfg->server_url, cfg->dynamic_slug, s_slots[index].id)) {
        ESP_LOGW(TAG, "status URL too long");
        return;
    }

    char auth[APP_CONFIG_KEY_MAX + 8];
    build_auth(cfg, true, auth, sizeof(auth));

    int status = 0;
    esp_err_t err = http_get(url, auth, &status);
    int64_t now = esp_timer_get_time() / 1000;
    s_slots[index].last_poll_ms = now;

    if (err != ESP_OK || status == 0) {
        ESP_LOGW(TAG, "status poll failed: %s", esp_err_to_name(err));
        return;
    }

    if (status == 401 || status == 403) {
        finish_slot(index, "error", NULL, "unauthorized");
        return;
    }
    if (status == 404) {
        finish_slot(index, "error", NULL, "request not found");
        return;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "status poll HTTP %d", status);
        return;
    }

    cJSON *root = cJSON_Parse(s_body);
    if (root == NULL) {
        return;
    }

    cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "status");
    cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char *status_text = cJSON_IsString(st) ? st->valuestring : NULL;

    if (is_terminal(status_text)) {
        const char *err_text = cJSON_IsString(error) ? error->valuestring : NULL;
        if ((err_text == NULL || err_text[0] == '\0') &&
            strcmp(status_text, "failed") == 0) {
            err_text = "flow failed";
        }
        if (strcmp(status_text, "cancelled") == 0 &&
            (err_text == NULL || err_text[0] == '\0')) {
            err_text = "cancelled";
        }
        finish_slot(index, status_text, result, err_text);
    }

    cJSON_Delete(root);
}

static void poll_outstanding(const app_config_t *cfg, bool force)
{
    if (!app_config_hook_ready(cfg) || s_outstanding == 0) {
        return;
    }

    int64_t now = esp_timer_get_time() / 1000;

    if (force) {
        /* Rate-limit action-triggered polls, but always poll a fresh request. */
        if (s_last_poll_ms != 0 && now - s_last_poll_ms < FORCE_POLL_MIN_MS) {
            force = false;
        }
    }
    if (!force && s_last_poll_ms != 0 &&
        now - s_last_poll_ms < POLL_INTERVAL_MS) {
        return;
    }

    s_last_poll_ms = now;

    for (int i = 0; i < MAX_OUTSTANDING; i++) {
        if (!s_slots[i].active) {
            continue;
        }
        if (!force && s_slots[i].last_poll_ms != 0 &&
            now - s_slots[i].last_poll_ms < POLL_INTERVAL_MS) {
            continue;
        }
        poll_one(i, cfg);
    }
}

/* ------------------------------------------------------------- multipart -- */

static esp_err_t write_all(esp_http_client_handle_t client, const uint8_t *data,
                           size_t len)
{
    size_t written = 0;
    while (written < len) {
        int chunk = (int)((len - written) > 4096 ? 4096 : (len - written));
        int ret = esp_http_client_write(client, (const char *)(data + written), chunk);
        /* The transport may accept a partial chunk; advance by what it took. */
        if (ret <= 0) {
            return ESP_FAIL;
        }
        written += (size_t)ret;
    }
    return ESP_OK;
}

static esp_err_t post_recording(recorder_item_t *item, const app_config_t *cfg,
                                int *status_out, char *request_id,
                                size_t request_id_len)
{
    *status_out = 0;
    request_id[0] = '\0';

    char url[512];
    if (!format_string(url, sizeof(url), "%s/hooks/%s", cfg->server_url,
                       cfg->dynamic_slug)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char preamble[512];
    int pre_len = snprintf(preamble, sizeof(preamble),
                           "--%s\r\n"
                           "Content-Disposition: form-data; name=\"state\"\r\n"
                           "\r\n"
                           "%s\r\n"
                           "--%s\r\n"
                           "Content-Disposition: form-data; name=\"files\"; "
                           "filename=\"recording.wav\"\r\n"
                           "Content-Type: audio/wav\r\n"
                           "\r\n",
                           MULTIPART_BOUNDARY, cfg->state, MULTIPART_BOUNDARY);
    if (pre_len < 0 || pre_len >= (int)sizeof(preamble)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char epilogue[64];
    int epi_len = snprintf(epilogue, sizeof(epilogue), "\r\n--%s--\r\n",
                           MULTIPART_BOUNDARY);

    size_t file_size = recorder_item_size(item);
    int64_t total = (int64_t)pre_len + (int64_t)file_size + epi_len;
    if (total <= 0 || total > 25 * 1024 * 1024) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_http_client_config_t http_cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 4096,
    };
    apply_tls_config(&http_cfg, url);

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char ctype[96];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s",
             MULTIPART_BOUNDARY);
    char auth[APP_CONFIG_KEY_MAX + 8];
    build_auth(cfg, true, auth, sizeof(auth));

    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", ctype);
    esp_http_client_set_header(client, "Accept", "application/json");

    esp_err_t err = esp_http_client_open(client, (int)total);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "POST connect failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    err = write_all(client, (const uint8_t *)preamble, (size_t)pre_len);

    if (err == ESP_OK) {
        const char *path = recorder_item_path(item);
        if (path != NULL) {
            FILE *file = fopen(path, "rb");
            if (file == NULL) {
                err = ESP_FAIL;
            } else {
                uint8_t buffer[4096];
                size_t got;
                while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
                    if (write_all(client, buffer, got) != ESP_OK) {
                        err = ESP_FAIL;
                        break;
                    }
                }
                fclose(file);
            }
        } else {
            size_t len = 0;
            const uint8_t *data = recorder_item_data(item, &len);
            if (data == NULL) {
                err = ESP_FAIL;
            } else {
                err = write_all(client, data, len);
            }
        }
    }

    if (err == ESP_OK) {
        err = write_all(client, (const uint8_t *)epilogue, (size_t)epi_len);
    }

    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        *status_out = esp_http_client_get_status_code(client);
        read_body(client);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        return err;
    }

    if (*status_out == 200 || *status_out == 201 || *status_out == 202 ||
        *status_out == 204) {
        cJSON *root = cJSON_Parse(s_body);
        if (root) {
            cJSON *rid = cJSON_GetObjectItemCaseSensitive(root, "requestId");
            if (cJSON_IsString(rid)) {
                snprintf(request_id, request_id_len, "%s", rid->valuestring);
            }
            cJSON_Delete(root);
        }
    }

    return ESP_OK;
}

static void drain_queue(const app_config_t *cfg)
{
    if (!app_config_hook_ready(cfg)) {
        return;
    }

    int attempts = 0;
    while (attempts++ < 32) {
        recorder_item_t *item = recorder_peek();
        if (item == NULL) {
            break;
        }

        set_message("sending");

        int status = 0;
        char request_id[APP_CONFIG_ID_MAX] = {0};
        esp_err_t err = post_recording(item, cfg, &status, request_id,
                                       sizeof(request_id));

        if (err == ESP_OK && status >= 200 && status < 300) {
            add_outstanding(request_id);

            /* Make the settings page show the call immediately; the poller
             * replaces this with the terminal status/result later. */
            if (request_id[0] != '\0') {
                app_result_t accepted = {0};
                snprintf(accepted.request_id, sizeof(accepted.request_id), "%s",
                         request_id);
                snprintf(accepted.status, sizeof(accepted.status), "accepted");
                app_config_set_result(&accepted);
            }

            recorder_item_sent(item);
            clear_error();
            continue;
        }

        if (err == ESP_ERR_INVALID_SIZE) {
            /* Corrupt or oversized file on the card: retrying can never
             * succeed, so drop it and make the failure visible. */
            set_error("recording too large");

            app_result_t res = {0};
            snprintf(res.request_id, sizeof(res.request_id), "(local)");
            snprintf(res.status, sizeof(res.status), "failed");
            snprintf(res.error, sizeof(res.error), "recording too large");
            app_config_set_result(&res);

            recorder_item_drop(item);
            continue;
        }

        if (err == ESP_OK && status >= 400 && status < 500) {
            char msg[NET_ERROR_MAX];
            snprintf(msg, sizeof(msg), "upload rejected (HTTP %d)", status);
            set_error(msg);

            app_result_t res = {0};
            snprintf(res.request_id, sizeof(res.request_id), "(local)");
            snprintf(res.status, sizeof(res.status), "failed");
            snprintf(res.error, sizeof(res.error), "%s", msg);
            app_config_set_result(&res);

            recorder_item_drop(item);
            continue;
        }

        char msg[NET_ERROR_MAX];
        if (err != ESP_OK) {
            snprintf(msg, sizeof(msg), "network error");
        } else {
            snprintf(msg, sizeof(msg), "server error (HTTP %d)", status);
        }
        set_error(msg);

        /* Keep the recording queued for the next kick, but drop our uploader
         * reference. If the menu cleared the queue while this attempt was in
         * flight, this is what finally frees it. */
        recorder_item_release(item);
        break;
    }
}

/* ----------------------------------------------------------------- todo -- */

static void parse_todo_item(cJSON *item, net_todo_t *todo)
{
    memset(todo, 0, sizeof(*todo));
    if (item == NULL) {
        return;
    }

    cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
    cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
    cJSON *desc = cJSON_GetObjectItemCaseSensitive(item, "description");
    cJSON *due = cJSON_GetObjectItemCaseSensitive(item, "doByDate");
    cJSON *done = cJSON_GetObjectItemCaseSensitive(item, "done");
    cJSON *category = cJSON_GetObjectItemCaseSensitive(item, "category");

    todo->valid = true;
    if (cJSON_IsNumber(id)) {
        snprintf(todo->id, sizeof(todo->id), "%d", id->valueint);
    } else if (cJSON_IsString(id)) {
        snprintf(todo->id, sizeof(todo->id), "%s", id->valuestring);
    }

    if (cJSON_IsString(name) && name->valuestring[0] != '\0') {
        snprintf(todo->name, sizeof(todo->name), "%s", name->valuestring);
    } else if (cJSON_IsString(desc) && desc->valuestring[0] != '\0') {
        snprintf(todo->name, sizeof(todo->name), "%s", desc->valuestring);
    } else {
        snprintf(todo->name, sizeof(todo->name), "(untitled todo)");
    }

    if (cJSON_IsString(due)) {
        snprintf(todo->due, sizeof(todo->due), "%s", due->valuestring);
    }
    if (cJSON_IsString(category)) {
        snprintf(todo->category, sizeof(todo->category), "%s",
                 category->valuestring);
    } else if (cJSON_IsObject(category)) {
        cJSON *cat_name = cJSON_GetObjectItemCaseSensitive(category, "name");
        if (cJSON_IsString(cat_name)) {
            snprintf(todo->category, sizeof(todo->category), "%s",
                     cat_name->valuestring);
        }
    }
    todo->done = cJSON_IsTrue(done);
}

static void copy_cache_field(char *dst, size_t dst_len, const char *src)
{
    size_t len = strnlen(src, dst_len);
    if (len >= dst_len) {
        len = dst_len - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void cache_item_to_todo(net_todo_t *todo,
                               const todo_cache_item_t *item)
{
    memset(todo, 0, sizeof(*todo));
    todo->valid = true;
    copy_cache_field(todo->name, sizeof(todo->name), item->name);
    copy_cache_field(todo->due, sizeof(todo->due), item->due);
    copy_cache_field(todo->category, sizeof(todo->category), item->category);
    todo->done = item->done != 0;
}

static void todo_to_cache_item(todo_cache_item_t *item,
                               const net_todo_t *todo)
{
    memset(item, 0, sizeof(*item));
    memcpy(item->name, todo->name, sizeof(item->name));
    memcpy(item->due, todo->due, sizeof(item->due));
    memcpy(item->category, todo->category, sizeof(item->category));
    item->name[sizeof(item->name) - 1] = '\0';
    item->due[sizeof(item->due) - 1] = '\0';
    item->category[sizeof(item->category) - 1] = '\0';
    item->done = todo->done ? 1 : 0;
}

static void load_cached_todos(void)
{
    nvs_handle_t handle;
    if (nvs_open(TODO_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        ESP_LOGI(TAG, "no cached todo list yet");
        return;
    }

    memset(&s_todo_cache, 0, sizeof(s_todo_cache));
    size_t len = sizeof(s_todo_cache);
    esp_err_t err = nvs_get_blob(handle, TODO_NVS_KEY, &s_todo_cache, &len);
    nvs_close(handle);

    if (err != ESP_OK || len != sizeof(s_todo_cache) ||
        s_todo_cache.magic != TODO_CACHE_MAGIC ||
        s_todo_cache.version != TODO_CACHE_VERSION || !s_todo_cache.have_data) {
        ESP_LOGI(TAG, "cached todo list unavailable (%s)",
                 err == ESP_OK ? "old version" : esp_err_to_name(err));
        return;
    }

    uint8_t all_count = s_todo_cache.all_count;
    if (all_count > NET_TODO_MAX) {
        all_count = NET_TODO_MAX;
    }

    memset(s_all_todos, 0, sizeof(s_all_todos));
    for (uint8_t i = 0; i < all_count; i++) {
        cache_item_to_todo(&s_all_todos[i], &s_todo_cache.all_items[i]);
    }
    s_all_count = all_count;

    memset(s_category_todos, 0, sizeof(s_category_todos));
    memset(s_category_counts, 0, sizeof(s_category_counts));
    memset(s_category_names, 0, sizeof(s_category_names));

    uint8_t total = s_todo_cache.category_count;
    if (total > NET_TODO_CATEGORY_SLOTS) {
        total = NET_TODO_CATEGORY_SLOTS;
    }

    uint8_t stored = 0;
    for (uint8_t i = 0; i < total; i++) {
        char name[NET_TODO_CATEGORY_MAX];
        copy_cache_field(name, sizeof(name), s_todo_cache.category_names[i]);
        if (name[0] == '\0') {
            continue;
        }

        uint8_t count = s_todo_cache.category_counts[i];
        if (count > NET_TODO_MAX) {
            count = NET_TODO_MAX;
        }

        snprintf(s_category_names[stored], sizeof(s_category_names[stored]),
                 "%s", name);
        s_category_counts[stored] = count;
        for (uint8_t j = 0; j < count; j++) {
            cache_item_to_todo(&s_category_todos[stored][j],
                               &s_todo_cache.category_items[i][j]);
        }
        stored++;
    }
    s_category_total = stored;

    s_have_data = true;
    if (all_count > 0) {
        s_todo = s_all_todos[0];
        s_todo.empty = false;
    } else {
        memset(&s_todo, 0, sizeof(s_todo));
        s_todo.empty = true;
        snprintf(s_todo.name, sizeof(s_todo.name), "All clear");
    }

    ESP_LOGI(TAG, "restored %u cached todo(s), %u category list(s)",
             (unsigned)all_count, (unsigned)stored);
}

static void save_cached_todos(void)
{
    memset(&s_todo_cache, 0, sizeof(s_todo_cache));
    s_todo_cache.magic = TODO_CACHE_MAGIC;
    s_todo_cache.version = TODO_CACHE_VERSION;
    s_todo_cache.have_data = 1;

    uint8_t all_count = s_all_count > NET_TODO_MAX ? NET_TODO_MAX : s_all_count;
    s_todo_cache.all_count = all_count;
    for (uint8_t i = 0; i < all_count; i++) {
        todo_to_cache_item(&s_todo_cache.all_items[i], &s_all_todos[i]);
    }

    uint8_t total = s_category_total;
    if (total > NET_TODO_CATEGORY_SLOTS) {
        total = NET_TODO_CATEGORY_SLOTS;
    }
    s_todo_cache.category_count = total;
    for (uint8_t i = 0; i < total; i++) {
        snprintf(s_todo_cache.category_names[i],
                 sizeof(s_todo_cache.category_names[i]), "%s",
                 s_category_names[i]);
        uint8_t count = s_category_counts[i];
        if (count > NET_TODO_MAX) {
            count = NET_TODO_MAX;
        }
        s_todo_cache.category_counts[i] = count;
        for (uint8_t j = 0; j < count; j++) {
            todo_to_cache_item(&s_todo_cache.category_items[i][j],
                               &s_category_todos[i][j]);
        }
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(TODO_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, TODO_NVS_KEY, &s_todo_cache,
                           sizeof(s_todo_cache));

        /* Replacing a blob needs space for both the old and the new copy. On a
         * small NVS partition that can fail even when the new blob alone would
         * fit. The cache is only a convenience, so drop the old copy and write
         * the new one instead of leaving the cache stuck at an old version. */
        if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE) {
            ESP_LOGW(TAG, "todo cache full; replacing the old copy");
            esp_err_t erase_err = nvs_erase_key(handle, TODO_NVS_KEY);
            if (erase_err == ESP_ERR_NVS_NOT_FOUND) {
                erase_err = ESP_OK;
            }
            if (erase_err == ESP_OK) {
                erase_err = nvs_commit(handle);
            }
            if (erase_err == ESP_OK) {
                err = nvs_set_blob(handle, TODO_NVS_KEY, &s_todo_cache,
                                   sizeof(s_todo_cache));
            } else {
                err = erase_err;
            }
        }

        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not persist todo cache: %s", esp_err_to_name(err));
    }
}

static bool url_encode(char *dst, size_t len, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;

    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; p++) {
        unsigned char c = *p;
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.' || c == '~';
        if (safe) {
            if (pos + 1 >= len) {
                return false;
            }
            dst[pos++] = (char)c;
        } else {
            if (pos + 3 >= len) {
                return false;
            }
            dst[pos++] = '%';
            dst[pos++] = hex[c >> 4];
            dst[pos++] = hex[c & 0x0F];
        }
    }

    if (pos >= len) {
        return false;
    }
    dst[pos] = '\0';
    return true;
}

static bool build_todo_url(char *url, size_t len, const app_config_t *cfg,
                           const char *category)
{
    if (category == NULL || category[0] == '\0') {
        return format_string(
            url, len,
            "%s/v1/todos?done=false&limit=%d&includeArchived=false",
            cfg->server_url, NET_TODO_ALL_MAX);
    }

    char encoded[(NET_TODO_CATEGORY_MAX - 1) * 3 + 1];
    if (!url_encode(encoded, sizeof(encoded), category)) {
        return false;
    }
    return format_string(
        url, len,
        "%s/v1/todos?done=false&limit=%d&includeArchived=false&category=%s",
        cfg->server_url, NET_TODO_MAX, encoded);
}

/* Returns the number of parsed items, or -1 on a failed request/parse. */
static int fetch_todo_list(const app_config_t *cfg, const char *category,
                           net_todo_t *out, uint8_t max)
{
    char url[512];
    if (!build_todo_url(url, sizeof(url), cfg, category)) {
        ESP_LOGW(TAG, "todo URL too long for %s",
                 category ? category : "all categories");
        return -1;
    }

    char auth[APP_CONFIG_KEY_MAX + 8];
    build_auth(cfg, false, auth, sizeof(auth));

    int status = 0;
    esp_err_t err = http_get(url, auth, &status);
    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "todo fetch for %s failed (%s, HTTP %d)",
                 category ? category : "all categories",
                 esp_err_to_name(err), status);
        return -1;
    }

    cJSON *root = cJSON_Parse(s_body);
    if (root == NULL) {
        return -1;
    }

    cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    memset(out, 0, (size_t)max * sizeof(*out));
    uint8_t count = 0;

    if (cJSON_IsArray(items)) {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, items) {
            if (count >= max) {
                break;
            }
            parse_todo_item(item, &out[count]);
            count++;
        }
    }

    cJSON_Delete(root);
    return count;
}

static int find_cached_category(const char *name)
{
    for (uint8_t i = 0; i < s_category_total; i++) {
        if (strcasecmp(s_category_names[i], name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool todo_lists_equal(const net_todo_t *a, uint8_t a_count,
                             const net_todo_t *b, uint8_t b_count)
{
    if (a_count != b_count) {
        return false;
    }
    if (b_count == 0) {
        return true;
    }
    return memcmp(a, b, (size_t)b_count * sizeof(net_todo_t)) == 0;
}

static bool fetch_todo(const app_config_t *cfg)
{
    if (!app_config_todo_ready(cfg)) {
        return false;
    }

    int all_count = fetch_todo_list(cfg, NULL, s_all_fetch, NET_TODO_ALL_MAX);
    if (all_count < 0) {
        return false;
    }

    uint8_t next_total = cfg->category_count;
    if (next_total > NET_TODO_CATEGORY_SLOTS) {
        next_total = NET_TODO_CATEGORY_SLOTS;
    }

    memset(s_next_category_todos, 0, sizeof(s_next_category_todos));
    memset(s_next_category_counts, 0, sizeof(s_next_category_counts));

    /* Fetch every configured category explicitly. A failed category request
     * keeps that category's previous rows instead of clearing them. */
    for (uint8_t i = 0; i < next_total; i++) {
        int cat_count = fetch_todo_list(cfg, cfg->categories[i],
                                        s_category_fetch, NET_TODO_MAX);
        if (cat_count >= 0) {
            memcpy(s_next_category_todos[i], s_category_fetch,
                   (size_t)cat_count * sizeof(net_todo_t));
            s_next_category_counts[i] = (uint8_t)cat_count;
        } else {
            int old = find_cached_category(cfg->categories[i]);
            if (old >= 0) {
                memcpy(s_next_category_todos[i], s_category_todos[old],
                       sizeof(s_next_category_todos[i]));
                s_next_category_counts[i] = s_category_counts[old];
            }
        }
    }

    net_todo_t first = {0};
    if (all_count > 0) {
        first = s_all_fetch[0];
    } else {
        first.empty = true;
        snprintf(first.name, sizeof(first.name), "All clear");
    }

    bool changed = false;
    bool first_fetch = !s_have_data;

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    uint8_t old_visible = s_all_count > NET_TODO_MAX ? NET_TODO_MAX : s_all_count;
    uint8_t new_visible = all_count > NET_TODO_MAX ? NET_TODO_MAX
                                                   : (uint8_t)all_count;
    changed = !s_have_data || old_visible != new_visible ||
              memcmp(s_all_todos, s_all_fetch,
                     (size_t)new_visible * sizeof(net_todo_t)) != 0 ||
              s_category_total != next_total;
    for (uint8_t i = 0; !changed && i < next_total; i++) {
        if (strcasecmp(s_category_names[i], cfg->categories[i]) != 0 ||
            !todo_lists_equal(s_category_todos[i], s_category_counts[i],
                              s_next_category_todos[i],
                              s_next_category_counts[i])) {
            changed = true;
        }
    }

    memset(s_all_todos, 0, sizeof(s_all_todos));
    memcpy(s_all_todos, s_all_fetch, (size_t)all_count * sizeof(net_todo_t));
    s_all_count = (uint8_t)all_count;
    memcpy(s_category_todos, s_next_category_todos,
           sizeof(s_category_todos));
    memcpy(s_category_counts, s_next_category_counts,
           sizeof(s_category_counts));
    memset(s_category_names, 0, sizeof(s_category_names));
    for (uint8_t i = 0; i < next_total; i++) {
        snprintf(s_category_names[i], sizeof(s_category_names[i]), "%s",
                 cfg->categories[i]);
    }
    s_category_total = next_total;
    s_todo = first;
    s_have_data = true;

    if (s_lock) {
        xSemaphoreGive(s_lock);
    }

    if (changed) {
        save_cached_todos();
    }
    if (first_fetch) {
        ESP_LOGI(TAG, "first todo fetch at %lld ms",
                 esp_timer_get_time() / 1000);
    }
    return true;
}

/* --------------------------------------------------------------- worker -- */

static void run_refresh(bool force_poll, bool fetch)
{
    app_config_t cfg;
    app_config_get(&cfg);

    bool connected = wifi_manager_sta_connected();
    bool any = app_config_any_ready(&cfg);

    if (!any) {
        set_message("not configured");
        return;
    }
    if (!connected) {
        set_message("offline");
        return;
    }

    int64_t now = esp_timer_get_time() / 1000;
    bool fetch_due = force_poll || s_last_fetch_ms == 0 ||
                     now - s_last_fetch_ms >= POLL_INTERVAL_MS;

    drain_queue(&cfg);
    poll_outstanding(&cfg, force_poll);
    if (fetch && fetch_due) {
        if (fetch_todo(&cfg)) {
            s_last_fetch_ms = now;
        }
    }

    if (s_error[0] != '\0') {
        set_message("error");
    } else if (s_outstanding > 0) {
        set_message("pending");
    } else {
        set_message("idle");
    }
}

static void worker_task(void *arg)
{
    (void)arg;

    for (;;) {
        net_msg_t msg;
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        net_snapshot_t *before = &s_snapshot_before;
        if (msg.periodic) {
            take_snapshot(before);
        }

        s_inflight = true;

        if (msg.kind == MSG_SEND_ONLY) {
            run_refresh(true, false);
        } else {
            run_refresh(msg.force_poll, true);
        }

        s_inflight = false;

        if (!msg.periodic) {
            notify();
        } else {
            net_snapshot_t *after = &s_snapshot_after;
            take_snapshot(after);
            if (memcmp(before, after, sizeof(*before)) != 0) {
                /* The periodic check actually changed something visible. */
                notify();
            }
        }
    }
}

static void poll_timer_cb(void *arg)
{
    (void)arg;
    if (s_queue == NULL) {
        return;
    }
    net_msg_t msg = {
        .kind = MSG_REFRESH,
        .force_poll = false,
        .periodic = true,
    };
    xQueueSend(s_queue, &msg, 0);
}

/* --------------------------------------------------------------- public -- */

esp_err_t net_client_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(8, sizeof(net_msg_t));
    if (s_lock == NULL || s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* Make the last known list available before the UI paints its first frame. */
    ESP_LOGI(TAG, "loading cached todos");
    load_cached_todos();

    if (xTaskCreate(worker_task, "net", 16384, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = poll_timer_cb,
        .name = "net_poll",
    };
    esp_timer_handle_t timer;
    if (esp_timer_create(&timer_args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, POLL_TIMER_US);
    }

    ESP_LOGI(TAG, "ready");
    return ESP_OK;
}

void net_client_set_event_callback(net_event_cb_t cb)
{
    s_event_cb = cb;
}

void net_client_kick(net_kick_reason_t reason)
{
    if (s_queue == NULL) {
        return;
    }
    net_msg_t msg = {
        .kind = reason == NET_KICK_RECORDING ? MSG_SEND_ONLY : MSG_REFRESH,
        .force_poll = true,
    };
    xQueueSend(s_queue, &msg, 0);
}

size_t net_client_get_todos_by_category(const char *category, net_todo_t *out,
                                        size_t max)
{
    bool all = category == NULL || category[0] == '\0';
    size_t count = 0;

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    if (all) {
        count = s_all_count;
        if (count > max) {
            count = max;
        }
        if (out != NULL && count > 0) {
            memcpy(out, s_all_todos, count * sizeof(*out));
        }
    } else {
        int index = -1;
        for (uint8_t i = 0; i < s_category_total; i++) {
            if (strcasecmp(s_category_names[i], category) == 0) {
                index = (int)i;
                break;
            }
        }

        if (index >= 0) {
            count = s_category_counts[index];
            if (count > max) {
                count = max;
            }
            if (out != NULL && count > 0) {
                memcpy(out, s_category_todos[index], count * sizeof(*out));
            }
        } else {
            /* The category was added after the last fetch: fall back to the
             * all-category snapshot until its own request completes. */
            for (size_t i = 0; i < s_all_count && count < max; i++) {
                if (strcasecmp(s_all_todos[i].category, category) != 0) {
                    continue;
                }
                if (out != NULL) {
                    out[count] = s_all_todos[i];
                }
                count++;
            }
        }
    }

    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return count;
}

size_t net_client_get_todos(net_todo_t *out, size_t max)
{
    return net_client_get_todos_by_category(NULL, out, max);
}

bool net_client_is_busy(void)
{
    return s_inflight || s_outstanding > 0;
}

void net_client_get_status(net_status_t *out)
{
    if (out == NULL) {
        return;
    }

    app_config_t cfg;
    app_config_get(&cfg);

    memset(out, 0, sizeof(*out));
    out->configured = app_config_any_ready(&cfg);
    out->todo_ready = app_config_todo_ready(&cfg);
    out->hook_ready = app_config_hook_ready(&cfg);
    out->connected = wifi_manager_sta_connected();
    out->busy = net_client_is_busy();

    recorder_status_t rec;
    recorder_get_status(&rec);
    out->queued = rec.queued;

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    out->todo = s_todo;
    out->todo_count = s_all_count;
    out->todo_have_data = s_have_data;
    snprintf(out->message, sizeof(out->message), "%s", s_message);
    snprintf(out->error, sizeof(out->error), "%s", s_error);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}
