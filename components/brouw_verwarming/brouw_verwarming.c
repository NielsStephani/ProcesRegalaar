#include "brouw_verwarming.h"

#include <math.h>
#include <stddef.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define UITGANG_INTERVAL_MS 10
#define D_FILTER_SECONDE 1.0
#define MIN_SENSOR_TEMP_C (-50.0f)
#define RESET_MARGE_C 5.0f

// Een componentinstantie voor het ene verwarmingselement.
// Geen UART, MQTT of SPI uitvoeren terwijl deze mutex vaststaat.
static SemaphoreHandle_t s_mutex;
static brouw_verwarming_config_t s_config;
static bool s_gestart;
static bool s_heeft_stuur;
static bool s_heeft_meting;
static bool s_overtemperatuur;
static bool s_uitgang_aan;
static bool s_venster_actief;
static float s_doel;
static float s_kp;
static float s_ki;
static float s_kd;
static float s_temperatuur;
static uint8_t s_vermogen;
static int64_t s_stuur_tijd;
static int64_t s_meet_tijd;
static int64_t s_venster_start;
static int64_t s_pid_meet_tijd;
static uint64_t s_meet_nummer;
static uint64_t s_pid_meet_nummer;
static bool s_pid_heeft_vorige;
static double s_integraal;
static double s_vorige_temp;
static double s_afgeleide;
static bool s_pomp_aan;
static int64_t s_pomp_tijd;

static double begrens(double waarde, double minimum, double maximum)
{
    return fmax(minimum, fmin(maximum, waarde));
}

static bool sensor_geldig(int64_t nu)
{
    return s_heeft_meting &&
           nu - s_meet_tijd < (int64_t)s_config.sensor_timeout_ms * 1000;
}

static bool stuur_geldig(int64_t nu)
{
    return s_heeft_stuur &&
           nu - s_stuur_tijd < (int64_t)s_config.stuur_timeout_ms * 1000;
}

static void schakel(bool aan)
{
    if (aan != s_uitgang_aan) {
        gpio_set_level(s_config.gpio, aan == s_config.actief_hoog);
        s_uitgang_aan = aan;
    }
}

static void pomp_schakelen(bool aan)
{
    if (aan != s_pomp_aan) {
        gpio_set_level(s_config.pomp_gpio,
                       aan == s_config.pomp_actief_hoog);

        s_pomp_aan = aan;
    }
}

static void pid_wissen(void)
{
    s_integraal = 0.0;
    s_afgeleide = 0.0;
    s_pid_heeft_vorige = false;
    s_pid_meet_nummer = 0;
    s_vermogen = 0;
}

static void uitgang_uit(void)
{
    pid_wissen();
    s_venster_actief = false;
    schakel(false);
}

static void stop_intern(void)
{
    s_doel = 0.0f;
    s_heeft_stuur = false;
    uitgang_uit();
}

static void pid_berekenen(void)
{
    const double fout = (double)s_doel - s_temperatuur;
    const double p = (double)s_kp * fout;
    double dt = 0.0;

    if (s_pid_heeft_vorige) {
        dt = (double)(s_meet_tijd - s_pid_meet_tijd) / 1000000.0;
        if (dt > 0.0) {
            // D op de meting: een sprong in de wenswaarde geeft geen D-piek.
            const double afgeleide = ((double)s_temperatuur - s_vorige_temp) / dt;
            const double alpha = dt / (D_FILTER_SECONDE + dt);
            s_afgeleide += alpha * (afgeleide - s_afgeleide);
        }
    }

    const double d = -(double)s_kd * s_afgeleide;
    if (s_ki == 0.0f) {
        s_integraal = 0.0;
    } else if (dt > 0.0) {
        const double kandidaat = begrens(s_integraal + (double)s_ki * fout * dt,
                                         0.0, 100.0);
        const double zonder_i = p + d;
        const double met_kandidaat = zonder_i + kandidaat;
        // Anti-windup: niet verder integreren in de richting van verzadiging.
        // Een kleiner wordende I-term mag altijd teruglopen.
        if ((met_kandidaat >= 0.0 && met_kandidaat <= 100.0) ||
            (met_kandidaat > 100.0 && kandidaat < s_integraal) ||
            (met_kandidaat < 0.0 && kandidaat > s_integraal)) {
            s_integraal = kandidaat;
        }
    }

    const double uitgang = begrens(p + s_integraal + d, 0.0, 100.0);
    s_vermogen = (uint8_t)(uitgang + 0.5);
    s_vorige_temp = s_temperatuur;
    s_pid_meet_tijd = s_meet_tijd;
    s_pid_meet_nummer = s_meet_nummer;
    s_pid_heeft_vorige = true;
}

// Aanroepen met de mutex vast. Alleen korte berekeningen en GPIO.
static void regeling_bijwerken(int64_t nu)
{
    if (s_pomp_aan && nu - s_pomp_tijd >= (int64_t)s_config.stuur_timeout_ms * 1000) 
    {
        pomp_schakelen(false);
    }
    if (!stuur_geldig(nu)) 
    {
        // Er is een nieuwe stuur() nodig; een losse meting kan niet herstarten.
        stop_intern();
        return;
    }
    if (s_doel == 0.0f || !sensor_geldig(nu) || s_overtemperatuur) 
    {
        uitgang_uit();
        return;
    }
    if (!s_pid_heeft_vorige || s_meet_nummer != s_pid_meet_nummer) 
    {
        pid_berekenen();
    }
    if (!s_venster_actief) {
        s_venster_start = nu;
        s_venster_actief = true;
    }

    const int64_t venster_us = (int64_t)s_config.venster_ms * 1000;
    const int64_t fase_us = (nu - s_venster_start) % venster_us;
    const int64_t aan_us = venster_us * s_vermogen / 100;
    schakel(s_vermogen > 0 && fase_us < aan_us);
}

static void verwarming_taak(void *arg)
{
    (void)arg;
    TickType_t vorige = xTaskGetTickCount();
    TickType_t interval = pdMS_TO_TICKS(UITGANG_INTERVAL_MS);
    if (interval == 0) {
        interval = 1;
    }

    for (;;) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        regeling_bijwerken(esp_timer_get_time());
        xSemaphoreGive(s_mutex);
        xTaskDelayUntil(&vorige, interval);
    }
}

esp_err_t brouw_verwarming_init(const brouw_verwarming_config_t *config)
{
    if (s_gestart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (config == NULL ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->gpio) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pomp_gpio) ||
        config->pomp_gpio == config->gpio ||
        config->venster_ms < 1000 ||
        config->venster_ms > 10000 ||
        config->stuur_timeout_ms == 0 ||
        config->sensor_timeout_ms == 0 ||
        !isfinite(config->max_temp_c) ||
        config->max_temp_c < 105.0f ||
        config->max_temp_c > 120.0f) {

        return ESP_ERR_INVALID_ARG;
    }

    s_config = *config;
    // Eerst de uitgangslatch op UIT zetten, dan de pin als uitgang inschakelen.
    esp_err_t fout = gpio_set_level(config->gpio, !config->actief_hoog);
    if (fout != ESP_OK) {
        return fout;
    }
    fout = gpio_set_level(config->pomp_gpio, !config->pomp_actief_hoog);
    
    if (fout != ESP_OK) 
    {
        return fout;
    }

    const gpio_config_t gpio = {
        .pin_bit_mask = (1ULL << config->gpio) | (1ULL << config->pomp_gpio),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    fout = gpio_config(&gpio);
    if (fout != ESP_OK) {
        return fout;
    }

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    // Alleen app_main initialiseert; de externe taken starten hierna.
    s_gestart = true;
    if (xTaskCreate(verwarming_taak, "verwarming", 4096, NULL, 6, NULL) != pdPASS) {
        s_gestart = false;
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t brouw_verwarming_stuur(float doel_c, float kp, float ki, float kd)
{
    if (!s_gestart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!isfinite(doel_c) || doel_c < 0.0f || doel_c > 100.0f ||
        !isfinite(kp) || kp < 0.0f || !isfinite(ki) || ki < 0.0f ||
        !isfinite(kd) || kd < 0.0f) {
        brouw_verwarming_stop();
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const int64_t nu = esp_timer_get_time();
    // Ook hier bewaken, zodat een net te late hartslag de timeout niet verbergt.
    regeling_bijwerken(nu);
    if (s_overtemperatuur && doel_c > 0.0f) {
        uitgang_uit();
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    // Nieuwe afstemming: I en D eenmalig wissen. Herhaalde pakketten behouden ze.
    if (kp != s_kp || ki != s_ki || kd != s_kd) {
        pid_wissen();
    }
    s_doel = doel_c;
    s_kp = kp;
    s_ki = ki;
    s_kd = kd;
    s_stuur_tijd = nu;
    s_heeft_stuur = true;
    regeling_bijwerken(nu);
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void brouw_verwarming_temperatuur(float temperatuur_c, bool ok)
{
    if (!s_gestart) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const int64_t nu = esp_timer_get_time();
    // Een te late meting begint een nieuwe PID-historiek.
    regeling_bijwerken(nu);
    s_heeft_meting = ok && isfinite(temperatuur_c) &&
                     temperatuur_c >= MIN_SENSOR_TEMP_C;
    if (s_heeft_meting) {
        s_temperatuur = temperatuur_c;
        s_meet_tijd = nu;
        ++s_meet_nummer;
        if (temperatuur_c >= s_config.max_temp_c) {
            s_overtemperatuur = true;
        }
    }
    regeling_bijwerken(nu);
    xSemaphoreGive(s_mutex);
}

void brouw_verwarming_stop(void)
{
    if (!s_gestart) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    stop_intern();
    xSemaphoreGive(s_mutex);
}

esp_err_t brouw_verwarming_lees(brouw_verwarming_status_t *status)
{
    if (!s_gestart) {
        return ESP_ERR_INVALID_STATE;
    }
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const int64_t nu = esp_timer_get_time();
    regeling_bijwerken(nu);
    *status = (brouw_verwarming_status_t){
        .temperatuur_c = s_temperatuur,
        .doel_c = s_doel,
        .sensor_ok = sensor_geldig(nu),
        .stuur_ok = stuur_geldig(nu),
        .overtemperatuur = s_overtemperatuur,
        .uitgang_aan = s_uitgang_aan,
        .vermogen = s_vermogen,
        .pomp_aan = s_pomp_aan,
    };
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t brouw_verwarming_reset_fout(void)
{
    if (!s_gestart) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const int64_t nu = esp_timer_get_time();
    regeling_bijwerken(nu);
    esp_err_t fout = ESP_ERR_INVALID_STATE;
    if (s_doel == 0.0f && sensor_geldig(nu) &&
        s_temperatuur < s_config.max_temp_c - RESET_MARGE_C) {
        s_overtemperatuur = false;
        stop_intern();
        fout = ESP_OK;
    }
    xSemaphoreGive(s_mutex);
    return fout;
}

esp_err_t brouw_pomp_stuur(bool aan)
{
    if (!s_gestart) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    s_pomp_tijd = esp_timer_get_time();
    pomp_schakelen(aan);

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}
