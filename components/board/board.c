#include "board.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";

static const gpio_num_t k_button_gpio[] = {
    [0] = BOARD_BUTTON_BOOT_PIN,
    [1] = BOARD_BUTTON_PWR_PIN,
};
static const char *k_button_name[] = {
    [0] = "BOOT",
    [1] = "PWR",
};

static board_event_cb_t s_event_cb;
static volatile uint32_t s_last_activity_s;

void board_note_activity(void)
{
    s_last_activity_s = (uint32_t)(esp_timer_get_time() / 1000000);
}

uint32_t board_idle_seconds(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000000);
    return now - s_last_activity_s;
}

static void emit(board_event_t event)
{
    if (s_event_cb) {
        s_event_cb(event);
    }
}

void board_epd_power(bool on)
{
    gpio_set_level(BOARD_EPD_PIN_PWR, on ? 0 : 1);
}

void board_audio_power(bool on)
{
    gpio_set_level(BOARD_AUDIO_PIN_PWR, on ? 0 : 1);
}

void board_pa_enable(bool on)
{
    gpio_set_level(BOARD_PA_PIN, on ? 1 : 0);
}

esp_err_t board_init(void)
{
    const gpio_config_t output_cfg = {
        .pin_bit_mask = (1ULL << BOARD_EPD_PIN_PWR) |
                        (1ULL << BOARD_AUDIO_PIN_PWR) |
                        (1ULL << BOARD_VBAT_PIN_PWR) |
                        (1ULL << BOARD_PA_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&output_cfg), TAG, "power GPIO config failed");

    /* Latch battery power first: the boost converter stays on until we let go. */
    gpio_set_level(BOARD_VBAT_PIN_PWR, 1);

    /* E-paper on; audio/PA off until recording. */
    board_epd_power(true);
    board_audio_power(false);
    board_pa_enable(false);

    ESP_LOGI(TAG, "power rails ready (EPD on, battery latched)");
    board_note_activity();
    return ESP_OK;
}

void board_power_off(void)
{
    ESP_LOGW(TAG, "powering off");

    board_pa_enable(false);
    board_audio_power(false);
    board_epd_power(false);

    /* On USB the rail stays up, so park in deep sleep and wake on PWR. The
     * pull-up must also be active in deep sleep for the low-level wake. */
    gpio_sleep_set_pull_mode(BOARD_BUTTON_PWR_PIN, GPIO_PULLUP_ONLY);
    esp_sleep_enable_ext1_wakeup_io(1ULL << BOARD_BUTTON_PWR_PIN,
                                    ESP_EXT1_WAKEUP_ANY_LOW);

    vTaskDelay(pdMS_TO_TICKS(120));

    gpio_set_level(BOARD_VBAT_PIN_PWR, 0);
    esp_deep_sleep_start();
}

static void button_task(void *arg)
{
    (void)arg;

    bool stable[2] = {false, false};
    TickType_t press_start[2] = {0, 0};

    bool boot_long_fired = false;
    uint8_t pwr_click_count = 0;
    bool pwr_click_pending = false;
    TickType_t pwr_click_since = 0;
    bool pwr_long_fired = false;

    TickType_t both_start = 0;
    bool reset_fired = false;

    /* The press that powered the board on (or woke it from deep sleep) must not
     * become a normal PWR action. Wait for it to be released before sampling. */
    TickType_t wake_wait = xTaskGetTickCount();
    while (gpio_get_level(BOARD_BUTTON_PWR_PIN) == 0 &&
           (xTaskGetTickCount() - wake_wait) < pdMS_TO_TICKS(10000)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    for (;;) {
        for (int i = 0; i < 2; i++) {
            bool raw = gpio_get_level(k_button_gpio[i]) == 0;

            if (raw != stable[i]) {
                vTaskDelay(pdMS_TO_TICKS(20));
                bool confirmed = gpio_get_level(k_button_gpio[i]) == 0;

                if (confirmed != raw) {
                    continue;
                }

                stable[i] = raw;
                TickType_t now = xTaskGetTickCount();

                if (raw) {
                    press_start[i] = now;
                    board_note_activity();
                    ESP_LOGI(TAG, "%s down", k_button_name[i]);

                    if (i == 1) {
                        pwr_long_fired = false;
                    } else {
                        boot_long_fired = false;
                    }
                } else {
                    TickType_t held = now - press_start[i];

                    if (i == 0) {
                        if (!reset_fired && !boot_long_fired &&
                            held < pdMS_TO_TICKS(BOARD_CLICK_MAX_MS)) {
                            ESP_LOGI(TAG, "BOOT click");
                            emit(BOARD_EVENT_BOOT_CLICK);
                        }
                    } else if (!reset_fired && !pwr_long_fired &&
                               held < pdMS_TO_TICKS(BOARD_CLICK_MAX_MS)) {
                        /* Count clicks and resolve single/double/triple when
                         * the click window expires. The third press is emitted
                         * immediately because there is nothing longer to wait
                         * for. */
                        if (pwr_click_count < UINT8_MAX) {
                            pwr_click_count++;
                        }
                        pwr_click_since = now;
                        pwr_click_pending = true;

                        if (pwr_click_count >= 3) {
                            pwr_click_pending = false;
                            pwr_click_count = 0;
                            ESP_LOGI(TAG, "PWR triple click");
                            emit(BOARD_EVENT_PWR_TRIPLE);
                        }
                    }
                }
            }
        }

        TickType_t now = xTaskGetTickCount();

        /* Resolve a pending PWR click after the multi-click window. */
        if (!stable[1] && pwr_click_pending &&
            (now - pwr_click_since) >= pdMS_TO_TICKS(BOARD_DOUBLE_CLICK_MS)) {
            uint8_t clicks = pwr_click_count;
            pwr_click_pending = false;
            pwr_click_count = 0;

            if (clicks == 1) {
                ESP_LOGI(TAG, "PWR single click");
                emit(BOARD_EVENT_PWR_SINGLE);
            } else if (clicks == 2) {
                ESP_LOGI(TAG, "PWR double click");
                emit(BOARD_EVENT_PWR_DOUBLE);
            }
        }

        /* Long BOOT press opens the device menu. Suppress it while PWR is held
         * too, so the factory-reset combo still wins. */
        if (stable[0] && !stable[1] && !reset_fired && !boot_long_fired &&
            (now - press_start[0]) >= pdMS_TO_TICKS(BOARD_BOOT_LONG_MS)) {
            boot_long_fired = true;
            ESP_LOGI(TAG, "BOOT long press");
            emit(BOARD_EVENT_BOOT_LONG);
        }

        /* Long PWR press fires while the button is still down. Suppress it
         * while BOOT is held too, so the 15 s factory-reset combo still wins. */
        if (stable[1] && !stable[0] && !reset_fired && !pwr_long_fired &&
            (now - press_start[1]) >= pdMS_TO_TICKS(BOARD_PWR_LONG_MS)) {
            pwr_long_fired = true;
            pwr_click_pending = false;
            pwr_click_count = 0;
            ESP_LOGI(TAG, "PWR long press");
            emit(BOARD_EVENT_PWR_LONG);
        }

        if (stable[0] && stable[1]) {
            if (both_start == 0) {
                both_start = now;
                ESP_LOGI(TAG, "both buttons held; factory reset in %d s",
                         BOARD_FACTORY_RESET_HOLD_MS / 1000);
            } else if (!reset_fired &&
                       (now - both_start) >=
                           pdMS_TO_TICKS(BOARD_FACTORY_RESET_HOLD_MS)) {
                reset_fired = true;
                pwr_click_pending = false;
                pwr_click_count = 0;
                ESP_LOGW(TAG, "factory reset combo triggered");
                emit(BOARD_EVENT_FACTORY_RESET);
            }
        } else {
            both_start = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

esp_err_t board_buttons_start(board_event_cb_t callback)
{
    const gpio_config_t input_cfg = {
        .pin_bit_mask = (1ULL << BOARD_BUTTON_BOOT_PIN) |
                        (1ULL << BOARD_BUTTON_PWR_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&input_cfg), TAG, "button GPIO config failed");

    s_event_cb = callback;
    BaseType_t ok = xTaskCreate(button_task, "buttons", 3072, NULL, 4, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void board_wait_buttons_released(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(timeout_ms);

    while ((gpio_get_level(BOARD_BUTTON_BOOT_PIN) == 0 ||
            gpio_get_level(BOARD_BUTTON_PWR_PIN) == 0) &&
           (xTaskGetTickCount() - start) < timeout) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
