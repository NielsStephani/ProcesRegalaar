#pragma once

/* brouw_zoemer - de zoemer van de brouwketel
 *
 * Het scherm zegt in brouw/stuur alleen wat voor geluid: "zoemer":"uit",
 * "melding" of "alarm". Het piepritme maken we hier:
 *   melding: om de 3 s drie korte piepjes (150 ms aan, 150 ms uit)
 *   alarm:   snel aan-uit (200 ms aan, 200 ms uit)
 * Bij een nieuwe stand begint het ritme opnieuw met een piep.
 * Werkt met een actieve zoemer (GPIO hoog = geluid). */

#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BROUW_ZOEMER_UIT,
    BROUW_ZOEMER_MELDING,
    BROUW_ZOEMER_ALARM,
} brouw_zoemer_stand_t;

esp_err_t brouw_zoemer_init(gpio_num_t gpio, bool actief_hoog);
void brouw_zoemer_zet(brouw_zoemer_stand_t stand);
/* "uit", "melding" of "alarm" uit brouw/stuur; NULL of iets anders = uit */
void brouw_zoemer_zet_tekst(const char *tekst);
brouw_zoemer_stand_t brouw_zoemer_lees(void);

#ifdef __cplusplus
}
#endif
