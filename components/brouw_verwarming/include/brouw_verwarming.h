#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gpio_num_t pomp_gpio;
    bool pomp_actief_hoog;
    gpio_num_t gpio;
    bool actief_hoog;
    uint32_t venster_ms;          // Bijvoorbeeld 2000 ms; geen snelle LEDC-PWM.
    uint32_t stuur_timeout_ms;    // Volgens UART-afspraak: 2000 ms.
    uint32_t sensor_timeout_ms;   // Bijvoorbeeld 1000 ms bij meten elke 200 ms.
    float max_temp_c;            // Softwaregrens, bv. 110 °C; geen hardwarebeveiliging.
} brouw_verwarming_config_t;

typedef struct {
    bool pomp_aan;
    float temperatuur_c;
    float doel_c;
    bool sensor_ok;              // Geldige, voldoende recente meting.
    bool stuur_ok;               // Geldige brouw/stuur binnen de timeout.
    bool overtemperatuur;        // Vergrendelde fout; zie reset_fout().
    bool uitgang_aan;            // GPIO vraagt momenteel om geleiding.
    uint8_t vermogen;            // Aangestuurd gemiddeld vermogen: 0..100 %.
} brouw_verwarming_status_t;

esp_err_t brouw_verwarming_init(const brouw_verwarming_config_t *config);
esp_err_t brouw_verwarming_stuur(float doel_c, float kp, float ki, float kd);
void brouw_verwarming_temperatuur(float temperatuur_c, bool ok);
void brouw_verwarming_stop(void);
esp_err_t brouw_verwarming_lees(brouw_verwarming_status_t *status);
esp_err_t brouw_verwarming_reset_fout(void);
esp_err_t brouw_pomp_stuur(bool aan);

#ifdef __cplusplus
}
#endif
