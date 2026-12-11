#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define NET_TODO_MAX      5
/* The all-categories request. Only the first five rows are displayed, but the
 * larger snapshot lets a just-added category fall back to local matching while
 * its own first request is still in flight. */
#define NET_TODO_ALL_MAX  25
/* Must cover every configurable category (APP_CONFIG_CATEGORY_MAX). */
#define NET_TODO_CATEGORY_SLOTS 8
#define NET_TODO_ID_MAX   40
#define NET_TODO_NAME_MAX 96
#define NET_TODO_DUE_MAX  24
#define NET_TODO_CATEGORY_MAX 32
#define NET_STATUS_MAX    64
#define NET_ERROR_MAX     96

typedef struct {
    bool valid;
    bool empty;
    char id[NET_TODO_ID_MAX];
    char name[NET_TODO_NAME_MAX];
    char due[NET_TODO_DUE_MAX];
    char category[NET_TODO_CATEGORY_MAX];
    bool done;
} net_todo_t;

typedef struct {
    bool configured;
    bool busy;
    bool connected;
    bool todo_ready;
    bool todo_have_data;
    bool hook_ready;
    net_todo_t todo;      /* first open todo, for the settings page */
    uint8_t todo_count;   /* number of items in the current list */
    uint32_t queued;
    char message[NET_STATUS_MAX];
    char error[NET_ERROR_MAX];
} net_status_t;

typedef enum {
    /* Boot, PWR click or other explicit refresh: drain, poll, fetch todo. */
    NET_KICK_ACTION = 0,
    /* Wi-Fi came up: same as an action. */
    NET_KICK_WIFI,
    /* A recording was queued: send it right away. */
    NET_KICK_RECORDING,
} net_kick_reason_t;

typedef void (*net_event_cb_t)(void);

esp_err_t net_client_init(void);
void net_client_set_event_callback(net_event_cb_t cb);

/* Non-blocking. Safe from any task. */
void net_client_kick(net_kick_reason_t reason);

/*
 * Copy up to `max` open todos in server order and return how many were
 * copied. Pass NULL to query the current count. The list is restored from NVS
 * at boot, so it is available before the first network fetch.
 */
size_t net_client_get_todos(net_todo_t *out, size_t max);

/*
 * Copy up to `max` open todos for the selected category. Pass NULL or "" for
 * the all-categories view. Configured categories are fetched from the API with
 * the `category` parameter and cached separately, so switching works offline.
 * The list is restored from NVS at boot, before the first network fetch.
 */
size_t net_client_get_todos_by_category(const char *category, net_todo_t *out,
                                        size_t max);

bool net_client_is_busy(void);
void net_client_get_status(net_status_t *out);
