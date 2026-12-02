#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gpio_num_t gpio;
    bool actief_hoog;
    uint32_t venster_ms;          // Bijvoorbeeld 2000 ms; geen snelle LEDC-PWM.
    uint32_t stuur_timeout_ms;    // Volgens UART-afspraak: 2000 ms.
    uint32_t sensor_timeout_ms;   // Bijvoorbeeld 1000 ms bij meten elke 200 ms.
    float max_temp_c;            // Softwaregrens, bv. 110 °C; geen hardwarebeveiliging.
} brouw_verwarming_config_t;

typedef struct {
    float temperatuur_c;
    float doel_c;
    bool sensor_ok;              // Geldige, voldoende recente meting.
    bool stuur_ok;               // Geldige brouw/stuur binnen de timeout.
    bool overtemperatuur;        // Vergrendelde fout; zie reset_fout().
    bool uitgang_aan;            // GPIO vraagt momenteel om geleiding.
    uint8_t vermogen;            // Aangestuurd gemiddeld vermogen: 0..100 %.
} brouw_verwarming_status_t;

// Eenmalig in app_main(), voordat de meet- en ontvangsttaken starten.
// De uitgang begint uit. Alle onderstaande functies zijn voor taakcontext.
esp_err_t brouw_verwarming_init(const brouw_verwarming_config_t *config);

// Elke geldige brouw/stuur: doel 0 = uit; anders 0 < doel <= 100 °C.
// Parallelle PID: Kp [%/°C], Ki [%/(°C*s)], Kd [%*s/°C].
// Identieke herhaalde instellingen wissen de integrator niet.
// Ongeldige getallen schakelen uit en geven ESP_ERR_INVALID_ARG.
esp_err_t brouw_verwarming_stuur(float doel_c, float kp, float ki, float kd);

// Elke NIEUWE sensormeting, ook wanneer ze mislukt: ok=false schakelt uit.
// Een oude opgeslagen waarde opnieuw invoeren maakt de bewaking onbetrouwbaar.
void brouw_verwarming_temperatuur(float temperatuur_c, bool ok);

// Meteen GPIO uit en PID wissen. Een volgende stuur() met doel > 0 kan herstarten.
// Dit is geen vergrendelde noodstop of vervanging van een hardwareonderbreking.
void brouw_verwarming_stop(void);

// Samenhangende momentopname voor ketel/temp en MQTT.
esp_err_t brouw_verwarming_lees(brouw_verwarming_status_t *status);

// Alleen bewust aanroepen nadat doel=0 en een verse, geldige meting lager is
// dan max_temp_c - 5 °C. Verwarmen blijft uit tot een nieuwe positieve doelwaarde.
esp_err_t brouw_verwarming_reset_fout(void);

#ifdef __cplusplus
}
#endif
