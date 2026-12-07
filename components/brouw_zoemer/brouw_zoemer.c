#include "brouw_zoemer.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#define MELDING_PERIODE_MS 3000   // melding: om de 3 s ...
#define MELDING_PIEP_MS    150    // ... drie korte piepjes van 150 ms aan, 150 ms uit
#define MELDING_PIEPJES    3
#define ALARM_PIEP_MS      200    // alarm: 200 ms aan, 200 ms uit
#define TAAK_MS            10

static const char *TAG = "zoemer";
static gpio_num_t s_gpio = GPIO_NUM_NC;
static bool s_actief_hoog = true;
static volatile brouw_zoemer_stand_t s_stand = BROUW_ZOEMER_UIT;
static volatile int64_t s_sinds_us = 0;   // begin van het piepritme
static portMUX_TYPE s_slot = portMUX_INITIALIZER_UNLOCKED;

static bool piept(brouw_zoemer_stand_t stand, uint32_t t)
{
    switch (stand) {
    case BROUW_ZOEMER_MELDING:
        t %= MELDING_PERIODE_MS;
        return t < MELDING_PIEPJES * 2 * MELDING_PIEP_MS && t % (2 * MELDING_PIEP_MS) < MELDING_PIEP_MS;
    case BROUW_ZOEMER_ALARM:
        return t % (2 * ALARM_PIEP_MS) < ALARM_PIEP_MS;
    default:
        return false;
    }
}

static void zoemer_taak(void *arg)
{
    (void)arg;
    bool vorige = false;
    gpio_set_level(s_gpio, s_actief_hoog ? 0 : 1);
    for (;;) {
        taskENTER_CRITICAL(&s_slot);
        const brouw_zoemer_stand_t stand = s_stand;
        const int64_t sinds = s_sinds_us;
        taskEXIT_CRITICAL(&s_slot);

        const uint32_t t = (uint32_t)((esp_timer_get_time() - sinds) / 1000);
        const bool aan = piept(stand, t);
        if (aan != vorige) {
            gpio_set_level(s_gpio, aan == s_actief_hoog ? 1 : 0);
            vorige = aan;
        }
        vTaskDelay(pdMS_TO_TICKS(TAAK_MS));
    }
}

esp_err_t brouw_zoemer_init(gpio_num_t gpio, bool actief_hoog)
{
    s_gpio = gpio;
    s_actief_hoog = actief_hoog;
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << gpio,
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t fout = gpio_config(&config);
    if (fout != ESP_OK) {
        return fout;
    }
    gpio_set_level(gpio, actief_hoog ? 0 : 1);
    if (xTaskCreate(zoemer_taak, "zoemer", 2048, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void brouw_zoemer_zet(brouw_zoemer_stand_t stand)
{
    bool veranderd = false;
    taskENTER_CRITICAL(&s_slot);
    if (stand != s_stand) {
        s_stand = stand;
        s_sinds_us = esp_timer_get_time();   // ritme begint opnieuw met een piep
        veranderd = true;
    }
    taskEXIT_CRITICAL(&s_slot);
    if (veranderd) {
        ESP_LOGI(TAG, "%s", stand == BROUW_ZOEMER_ALARM ? "alarm" :
                            stand == BROUW_ZOEMER_MELDING ? "melding" : "uit");
    }
}

void brouw_zoemer_zet_tekst(const char *tekst)
{
    brouw_zoemer_stand_t stand = BROUW_ZOEMER_UIT;
    if (tekst != NULL && strcmp(tekst, "melding") == 0) {
        stand = BROUW_ZOEMER_MELDING;
    } else if (tekst != NULL && strcmp(tekst, "alarm") == 0) {
        stand = BROUW_ZOEMER_ALARM;
    }
    brouw_zoemer_zet(stand);
}

brouw_zoemer_stand_t brouw_zoemer_lees(void)
{
    return s_stand;
}
