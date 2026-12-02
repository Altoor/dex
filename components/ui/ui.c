#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "battery.h"
#include "board.h"
#include "epaper.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "gfx.h"
#include "net_client.h"
#include "qrcodegen.h"
#include "recorder.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "ui";

#define UI_QUEUE_DEPTH   16
#define UI_TASK_STACK    8192
#define QR_MAX_VERSION   10

#define TOP_BAR_H        31
#define TODO_TOP         33
#define TODO_ROW_H       33
#define TODO_BULLET_X    8
#define TODO_BULLET_SIZE 5
#define TODO_TEXT_X      18
#define TODO_TEXT_W      (BOARD_EPD_WIDTH - TODO_TEXT_X - 8)
#define TODO_LINE_H      10

typedef enum {
    UI_EVENT_REFRESH = 0,
    UI_EVENT_BOOT,
    UI_EVENT_BOOT_LONG,
    UI_EVENT_PWR_SINGLE,
    UI_EVENT_PWR_DOUBLE,
    UI_EVENT_PWR_LONG,
    UI_EVENT_FACTORY_RESET,
    UI_EVENT_WIFI_CHANGED,
    UI_EVENT_NET_CHANGED,
    UI_EVENT_RECORDER_CHANGED,
} ui_event_type_t;

typedef struct {
    ui_event_type_t type;
} ui_event_t;

typedef enum {
    SCREEN_HOME = 0,
    SCREEN_MENU,
    SCREEN_SETTINGS,
    SCREEN_POWERING_OFF,
    SCREEN_RESETTING,
} screen_t;

static QueueHandle_t s_queue;
static screen_t s_screen = SCREEN_HOME;

static uint8_t s_framebuffer[EPD_FRAMEBUFFER_SIZE];
static uint8_t s_last_framebuffer[EPD_FRAMEBUFFER_SIZE];
static gfx_canvas_t s_canvas;
static bool s_have_last;

static uint8_t s_qr[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
static uint8_t s_qr_temp[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];

static bool s_force_next_render;

/* ---------------------------------------------------------------- menu ---- */

#define MENU_VISIBLE_ITEMS 3

typedef enum {
    MENU_KIND_ACTION = 0,
    MENU_KIND_BACK,
} menu_kind_t;

typedef struct {
    const char *label;
    const char *hint;
    menu_kind_t kind;
    bool confirm;
    const char *confirm_title;
    const char *confirm_hint;
    esp_err_t (*action)(char *message, size_t message_len);
} menu_item_t;

static esp_err_t menu_clear_recordings(char *message, size_t message_len);

/*
 * Add a menu option here. Navigation, confirmation and rendering are generic;
 * a new option only needs a row in this table and, usually, one action.
 */
static const menu_item_t k_menu_items[] = {
    {
        .label = "Clear recordings",
        .hint = "delete all queued audio",
        .kind = MENU_KIND_ACTION,
        .confirm = true,
        .confirm_title = "Clear all recordings?",
        .confirm_hint = "Deletes every recording on the card and in RAM.",
        .action = menu_clear_recordings,
    },
    {
        .label = "Back to home",
        .hint = "return to the main screen",
        .kind = MENU_KIND_BACK,
    },
};

#define MENU_ITEM_COUNT (sizeof(k_menu_items) / sizeof(k_menu_items[0]))

static size_t s_menu_index;
static size_t s_menu_top;
static bool s_menu_confirm;
static char s_menu_message[64];

static void post_event(ui_event_type_t type)
{
    if (s_queue == NULL) {
        return;
    }
    ui_event_t event = {
        .type = type,
    };
    xQueueSend(s_queue, &event, 0);
}

static void present(bool force)
{
    if (!force && s_have_last &&
        memcmp(s_framebuffer, s_last_framebuffer, sizeof(s_framebuffer)) == 0) {
        return;
    }

    esp_err_t err = epd_display(s_framebuffer, sizeof(s_framebuffer));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display refresh failed: %s", esp_err_to_name(err));
        return;
    }

    memcpy(s_last_framebuffer, s_framebuffer, sizeof(s_framebuffer));
    s_have_last = true;
}

/* ------------------------------------------------------------- home ------ */

static void draw_home(void)
{
    gfx_clear(&s_canvas, GFX_WHITE);

    gfx_draw_text(&s_canvas, 8, 11, "dex", 1, GFX_BLACK);

    net_status_t net;
    net_client_get_status(&net);

    recorder_status_t rec;
    recorder_get_status(&rec);
    if (rec.recording) {
        gfx_fill_circle(&s_canvas, 116, 15, 4, GFX_BLACK);
        gfx_draw_text(&s_canvas, 123, 11, "REC", 1, GFX_BLACK);
    }

    if (net_client_is_busy()) {
        gfx_draw_hourglass(&s_canvas, 140, 9, 11, 14, GFX_BLACK);
    }

    battery_status_t battery;
    battery_read(&battery);
    if (battery.usb_present) {
        gfx_draw_battery(&s_canvas, 176, 12, battery.percent, battery.charging,
                         GFX_BLACK);
    }

    gfx_fill_rect(&s_canvas, 0, TOP_BAR_H, BOARD_EPD_WIDTH, 1, GFX_BLACK);

    net_todo_t todos[NET_TODO_MAX];
    size_t count = net_client_get_todos(todos, NET_TODO_MAX);

    if (count > 0) {
        for (size_t i = 0; i < count; i++) {
            const net_todo_t *todo = &todos[i];
            int row = TODO_TOP + (int)i * TODO_ROW_H;

            gfx_fill_rect(&s_canvas, TODO_BULLET_X, row + 2,
                          TODO_BULLET_SIZE, TODO_BULLET_SIZE, GFX_BLACK);

            int max_lines = todo->due[0] != '\0' ? 2 : 3;
            int lines = gfx_draw_text_wrapped(
                &s_canvas, TODO_TEXT_X, row, TODO_TEXT_W, todo->name, 1,
                max_lines, GFX_BLACK);

            if (todo->due[0] != '\0') {
                char due[24];
                snprintf(due, sizeof(due), "Due %.10s", todo->due);
                gfx_draw_text(&s_canvas, TODO_TEXT_X,
                              row + lines * TODO_LINE_H, due, 1, GFX_BLACK);
            }
        }
        return;
    }

    const char *empty_text = NULL;
    if (net.todo.empty) {
        empty_text = "All clear";
    } else if (!net.configured || !net.todo_ready) {
        empty_text = "Not configured";
    } else if (!net.connected) {
        empty_text = "Offline";
    } else if (net.error[0] != '\0') {
        empty_text = "Error";
    } else {
        empty_text = "Checking...";
    }
    gfx_draw_text_centered(&s_canvas, 92, empty_text, 2, GFX_BLACK);
}

/* --------------------------------------------------------- settings ------ */

static int draw_qr(const char *text, int top, int max_px)
{
    bool ok = qrcodegen_encodeText(text, s_qr_temp, s_qr, qrcodegen_Ecc_MEDIUM, 1,
                                   QR_MAX_VERSION, qrcodegen_Mask_AUTO, true);
    if (!ok) {
        gfx_draw_text_centered(&s_canvas, top + 20, "QR encode failed", 1, GFX_BLACK);
        return top + 34;
    }

    int size = qrcodegen_getSize(s_qr);
    int modules = size + 8; /* 4-module quiet zone on each side */
    int scale = max_px / modules;
    if (scale < 1) {
        scale = 1;
    }

    int pixels = modules * scale;
    int left = (BOARD_EPD_WIDTH - pixels) / 2;

    gfx_fill_rect(&s_canvas, left, top, pixels, pixels, GFX_WHITE);

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (qrcodegen_getModule(s_qr, x, y)) {
                gfx_fill_rect(&s_canvas, left + (x + 4) * scale,
                              top + (y + 4) * scale, scale, scale, GFX_BLACK);
            }
        }
    }

    return top + pixels;
}

static void draw_settings(void)
{
    gfx_clear(&s_canvas, GFX_WHITE);

    gfx_draw_text(&s_canvas, 8, 11, "Settings", 1, GFX_BLACK);

    if (net_client_is_busy()) {
        gfx_draw_hourglass(&s_canvas, 140, 9, 11, 14, GFX_BLACK);
    }

    gfx_fill_rect(&s_canvas, 0, TOP_BAR_H, BOARD_EPD_WIDTH, 1, GFX_BLACK);
    gfx_draw_text_centered(&s_canvas, 35, "scan to configure", 1, GFX_BLACK);

    char url[64];
    wifi_manager_get_settings_url(url, sizeof(url));
    int qr_bottom = draw_qr(url, 44, 112);

    wifi_status_t status;
    wifi_manager_get_status(&status);

    char line[64];
    if (status.sta_connected) {
        snprintf(line, sizeof(line), "http://%s", status.ip);
    } else {
        snprintf(line, sizeof(line), "join %s", status.ap_ssid);
    }
    gfx_draw_text_centered(&s_canvas, qr_bottom + 3, line, 1, GFX_BLACK);

    recorder_status_t rec;
    recorder_get_status(&rec);
    app_result_t result;
    app_config_get_result(&result);

    char footer[64];
    if (result.present && result.status[0] != '\0') {
        snprintf(footer, sizeof(footer), "queued %u - last: %.10s",
                 (unsigned)rec.queued, result.status);
    } else {
        snprintf(footer, sizeof(footer), "queued %u - no calls yet",
                 (unsigned)rec.queued);
    }
    gfx_draw_text_centered(&s_canvas, 181, footer, 1, GFX_BLACK);
}

static void draw_powering_off(void)
{
    gfx_clear(&s_canvas, GFX_WHITE);
    gfx_draw_text_centered(&s_canvas, 74, "Power off", 3, GFX_BLACK);
    gfx_fill_rect(&s_canvas, 44, 108, 112, 1, GFX_BLACK);
    gfx_draw_text_centered(&s_canvas, 118, "press PWR to wake", 1, GFX_BLACK);
}

static void draw_resetting(void)
{
    gfx_clear(&s_canvas, GFX_WHITE);
    gfx_draw_text_centered(&s_canvas, 68, "Factory reset", 2, GFX_BLACK);
    gfx_fill_rect(&s_canvas, 44, 90, 112, 1, GFX_BLACK);
    gfx_draw_text_centered(&s_canvas, 102, "erasing all settings", 1, GFX_BLACK);
    gfx_draw_text_centered(&s_canvas, 118, "restarting...", 1, GFX_BLACK);
}

static void menu_keep_selection_visible(void)
{
    if (s_menu_index < s_menu_top) {
        s_menu_top = s_menu_index;
    } else if (s_menu_index >= s_menu_top + MENU_VISIBLE_ITEMS) {
        s_menu_top = s_menu_index - MENU_VISIBLE_ITEMS + 1;
    }

    if (MENU_ITEM_COUNT <= MENU_VISIBLE_ITEMS) {
        s_menu_top = 0;
    } else if (s_menu_top > MENU_ITEM_COUNT - MENU_VISIBLE_ITEMS) {
        s_menu_top = MENU_ITEM_COUNT - MENU_VISIBLE_ITEMS;
    }
}

static void draw_menu(void)
{
    gfx_clear(&s_canvas, GFX_WHITE);
    gfx_draw_text(&s_canvas, 8, 10, "Menu", 2, GFX_BLACK);
    gfx_fill_rect(&s_canvas, 0, 34, BOARD_EPD_WIDTH, 1, GFX_BLACK);

    const menu_item_t *item = &k_menu_items[s_menu_index];

    if (s_menu_confirm) {
        gfx_draw_text_wrapped(&s_canvas, 8, 48, BOARD_EPD_WIDTH - 16,
                              item->confirm_title, 2, 2, GFX_BLACK);
        gfx_draw_text_wrapped(&s_canvas, 8, 92, BOARD_EPD_WIDTH - 16,
                              item->confirm_hint, 1, 3, GFX_BLACK);
        gfx_fill_rect(&s_canvas, 0, 160, BOARD_EPD_WIDTH, 1, GFX_BLACK);
        gfx_draw_text_centered(&s_canvas, 170, "PWR: yes    BOOT: no", 1,
                               GFX_BLACK);
        return;
    }

    int row_y = 44;
    for (size_t i = s_menu_top;
         i < MENU_ITEM_COUNT && i < s_menu_top + MENU_VISIBLE_ITEMS; i++) {
        bool selected = i == s_menu_index;
        const menu_item_t *row = &k_menu_items[i];

        if (selected) {
            gfx_fill_rect(&s_canvas, 4, row_y - 3, BOARD_EPD_WIDTH - 8, 32,
                          GFX_BLACK);
        }

        gfx_color_t ink = selected ? GFX_WHITE : GFX_BLACK;
        gfx_draw_text(&s_canvas, 10, row_y, row->label, 2, ink);
        gfx_draw_text(&s_canvas, 10, row_y + 17, row->hint, 1, ink);
        row_y += 36;
    }

    /* Show a scroll hint when the table is taller than the window. */
    if (MENU_ITEM_COUNT > MENU_VISIBLE_ITEMS) {
        char pos[16];
        snprintf(pos, sizeof(pos), "%u/%u", (unsigned)(s_menu_index + 1),
                 (unsigned)MENU_ITEM_COUNT);
        gfx_draw_text(&s_canvas, BOARD_EPD_WIDTH - 8 - gfx_text_width(pos, 1),
                      11, pos, 1, GFX_BLACK);
    }

    gfx_fill_rect(&s_canvas, 0, 158, BOARD_EPD_WIDTH, 1, GFX_BLACK);

    if (s_menu_message[0] != '\0') {
        gfx_draw_text_centered(&s_canvas, 166, s_menu_message, 1, GFX_BLACK);
        gfx_draw_text_centered(&s_canvas, 181, "BOOT: next   PWR: select", 1,
                               GFX_BLACK);
    } else {
        gfx_draw_text_centered(&s_canvas, 168, "BOOT: next   PWR: select", 1,
                               GFX_BLACK);
        gfx_draw_text_centered(&s_canvas, 182, "hold BOOT: close menu", 1,
                               GFX_BLACK);
    }
}

static void render_current(bool force)
{
    switch (s_screen) {
    case SCREEN_HOME:
        draw_home();
        break;
    case SCREEN_MENU:
        draw_menu();
        break;
    case SCREEN_SETTINGS:
        draw_settings();
        break;
    case SCREEN_POWERING_OFF:
        draw_powering_off();
        break;
    case SCREEN_RESETTING:
        draw_resetting();
        break;
    default:
        return;
    }

    present(force);
}

/* ------------------------------------------------------------- actions ---- */

static void open_settings(void)
{
    if (s_screen == SCREEN_SETTINGS) {
        return;
    }

    wifi_status_t status;
    wifi_manager_get_status(&status);

    if (!status.sta_connected) {
        esp_err_t err = wifi_manager_enable_ap();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not enable AP: %s", esp_err_to_name(err));
        }
    }

    esp_err_t err = web_server_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not start settings server: %s", esp_err_to_name(err));
    }

    s_screen = SCREEN_SETTINGS;
    render_current(true);
}

static void close_settings(void)
{
    web_server_stop();
    wifi_manager_disable_ap();

    s_screen = SCREEN_HOME;
    render_current(false);
}

static void handle_boot(void)
{
    recorder_status_t rec;
    recorder_get_status(&rec);

    if (rec.recording) {
        recorder_stop();
        return;
    }

    if (!rec.available) {
        return;
    }

    recorder_start();
}

static esp_err_t menu_clear_recordings(char *message, size_t message_len)
{
    recorder_status_t rec;
    recorder_get_status(&rec);
    if (rec.recording) {
        snprintf(message, message_len, "stop recording first");
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t removed = 0;
    esp_err_t err = recorder_clear_all(&removed);
    if (err != ESP_OK) {
        snprintf(message, message_len, "clear failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    snprintf(message, message_len, "cleared %u recording%s", (unsigned)removed,
             removed == 1 ? "" : "s");
    return ESP_OK;
}

static void open_menu(void)
{
    recorder_status_t rec;
    recorder_get_status(&rec);
    if (rec.recording) {
        return;
    }

    s_menu_index = 0;
    s_menu_top = 0;
    s_menu_confirm = false;
    s_menu_message[0] = '\0';
    s_screen = SCREEN_MENU;
    render_current(true);
}

static void close_menu(void)
{
    s_menu_confirm = false;
    s_screen = SCREEN_HOME;
    render_current(false);
}

static void menu_next(void)
{
    if (s_menu_confirm) {
        s_menu_confirm = false;
        s_menu_message[0] = '\0';
        render_current(false);
        return;
    }

    s_menu_message[0] = '\0';
    s_menu_index = (s_menu_index + 1) % MENU_ITEM_COUNT;
    menu_keep_selection_visible();
    render_current(false);
}

static void menu_select(void)
{
    const menu_item_t *item = &k_menu_items[s_menu_index];

    if (s_menu_confirm) {
        s_menu_confirm = false;
        if (item->action != NULL) {
            item->action(s_menu_message, sizeof(s_menu_message));
        }
        render_current(true);
        return;
    }

    if (item->kind == MENU_KIND_BACK) {
        close_menu();
        return;
    }

    if (item->confirm) {
        s_menu_confirm = true;
        s_menu_message[0] = '\0';
        render_current(true);
        return;
    }

    s_menu_message[0] = '\0';
    if (item->action != NULL) {
        item->action(s_menu_message, sizeof(s_menu_message));
    }
    render_current(true);
}

static void handle_factory_reset(void)
{
    web_server_stop();
    s_screen = SCREEN_RESETTING;
    render_current(true);

    /* BOOT held across reset selects the ROM download mode; wait for release. */
    board_wait_buttons_released(10000);
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_err_t err = wifi_manager_factory_reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory reset failed: %s", esp_err_to_name(err));
    }
    esp_restart();
}

static void handle_power_off(void)
{
    web_server_stop();
    s_screen = SCREEN_POWERING_OFF;
    render_current(true);

    vTaskDelay(pdMS_TO_TICKS(800));
    board_power_off();
}

/* --------------------------------------------------------------- task ----- */

static void ui_task(void *arg)
{
    (void)arg;

    for (;;) {
        ui_event_t event;
        if (xQueueReceive(s_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (event.type) {
        case UI_EVENT_REFRESH:
            render_current(s_force_next_render);
            s_force_next_render = false;
            break;

        case UI_EVENT_BOOT:
            if (s_screen == SCREEN_HOME) {
                handle_boot();
            } else if (s_screen == SCREEN_MENU) {
                menu_next();
            }
            break;

        case UI_EVENT_BOOT_LONG:
            if (s_screen == SCREEN_HOME) {
                open_menu();
            } else if (s_screen == SCREEN_MENU) {
                close_menu();
            }
            break;

        case UI_EVENT_PWR_SINGLE:
            if (s_screen == SCREEN_SETTINGS) {
                close_settings();
            } else if (s_screen == SCREEN_MENU) {
                menu_select();
            } else if (s_screen == SCREEN_HOME) {
                recorder_status_t rec;
                recorder_get_status(&rec);
                if (rec.recording) {
                    recorder_cancel();
                } else {
                    /* API first: the net worker notifies when the checks finish. */
                    s_force_next_render = true;
                    net_client_kick(NET_KICK_ACTION);
                }
            }
            break;

        case UI_EVENT_PWR_DOUBLE:
            if (s_screen == SCREEN_HOME) {
                recorder_status_t rec;
                recorder_get_status(&rec);
                if (rec.recording) {
                    recorder_cancel();
                }
                open_settings();
            } else if (s_screen == SCREEN_SETTINGS) {
                close_settings();
            }
            break;

        case UI_EVENT_PWR_LONG:
            handle_power_off();
            break;

        case UI_EVENT_FACTORY_RESET:
            handle_factory_reset();
            break;

        case UI_EVENT_WIFI_CHANGED:
            if (s_screen == SCREEN_HOME || s_screen == SCREEN_SETTINGS) {
                render_current(false);
            }
            break;

        case UI_EVENT_NET_CHANGED:
            if (s_screen == SCREEN_HOME || s_screen == SCREEN_SETTINGS) {
                render_current(s_force_next_render);
                s_force_next_render = false;
            }
            break;

        case UI_EVENT_RECORDER_CHANGED:
            if (s_screen == SCREEN_HOME || s_screen == SCREEN_SETTINGS) {
                render_current(false);
            }
            break;

        default:
            break;
        }
    }
}

/* -------------------------------------------------------------- inputs ---- */

static void on_board_event(board_event_t event)
{
    switch (event) {
    case BOARD_EVENT_BOOT_CLICK:
        post_event(UI_EVENT_BOOT);
        break;
    case BOARD_EVENT_BOOT_LONG:
        post_event(UI_EVENT_BOOT_LONG);
        break;
    case BOARD_EVENT_PWR_SINGLE:
        post_event(UI_EVENT_PWR_SINGLE);
        break;
    case BOARD_EVENT_PWR_DOUBLE:
        post_event(UI_EVENT_PWR_DOUBLE);
        break;
    case BOARD_EVENT_PWR_LONG:
        post_event(UI_EVENT_PWR_LONG);
        break;
    case BOARD_EVENT_FACTORY_RESET:
        post_event(UI_EVENT_FACTORY_RESET);
        break;
    default:
        break;
    }
}

void ui_notify_wifi_changed(void)
{
    post_event(UI_EVENT_WIFI_CHANGED);
}

void ui_notify_net_changed(void)
{
    post_event(UI_EVENT_NET_CHANGED);
}

void ui_notify_recorder_changed(void)
{
    post_event(UI_EVENT_RECORDER_CHANGED);
}

esp_err_t ui_start(void)
{
    s_queue = xQueueCreate(UI_QUEUE_DEPTH, sizeof(ui_event_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    gfx_init(&s_canvas, s_framebuffer, BOARD_EPD_WIDTH, BOARD_EPD_HEIGHT);
    memset(s_last_framebuffer, 0, sizeof(s_last_framebuffer));

    if (xTaskCreatePinnedToCore(ui_task, "ui", UI_TASK_STACK, NULL, 5, NULL, 1) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = board_buttons_start(on_board_event);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "buttons unavailable: %s", esp_err_to_name(err));
    }

    /* First paint happens immediately; the boot-time API check redraws it. */
    post_event(UI_EVENT_REFRESH);
    return ESP_OK;
}
