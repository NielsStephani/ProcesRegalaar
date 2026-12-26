#include <stdio.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <float.h>
#include <stdatomic.h>

#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "max31865.h"
#include "scherm_uart.h"
#include "brouw_netwerk.h"
#include "brouw_mqtt.h"
#include "esp_log.h"
#include "recept.h"
#include "sdkconfig.h"
#include "freertos/portmacro.h"
#include "brouw_verwarming.h"
#include "brouw_zoemer.h"
#include "freertos/queue.h"

//Demo start
#include "driver/ledc.h"

#define PIN_VERWARMING_DEMO GPIO_NUM_6
//Demo einde

#define PIN_VERWARMING 4
#define PIN_POMP 5
#define PIN_ZOEMER 7   // actieve zoemer: hoog = geluid

#define SPI_HOST    SPI2_HOST
#define PIN_NUM_MISO 13
#define PIN_NUM_MOSI 1
#define PIN_NUM_CLK  12
#define PIN_NUM_CS  10

#define UART_POORT UART_NUM_0   //Eerst 1
#define PIN_NUM_TX 43   //Eerst 17
#define PIN_NUM_RX 44   //Eerst 18

TaskHandle_t temp_handle;
max31865_t sensor;

const char* webserverPassword = "admin123";

static int last_message[8] = {0};
static int next_index = 0;

static volatile bool s_wacht_op_recept = false;   // true tussen net/start (verbonden) en het recept / net/stop
static char s_recept_id[64] = "";                 // message_id van het recept dat nu bij het scherm ligt
static char s_vorig_recept_id[64] = "";           // laatst verwerkte message_id (MQTT kan dubbel sturen)

/* ---- Opdrachten van de website ----
 * cmd/start komt binnen -> brouw/start naar het scherm -> het scherm antwoordt
 * met de melding "start" of "start_fout" -> ack naar de website.
 * cmd/next, cmd/pause, cmd/resume, cmd/stop -> brouw/opdracht {"opdracht":"next"}
 * naar het scherm -> het scherm doet wat zijn knop nu doet en antwoordt met de
 * melding {"naam":"opdracht","opdracht":"next","ok":true} (of "ok":false + "reden")
 * -> ack naar de website. Er wacht hoogstens een opdracht tegelijk op het scherm. */
#define START_ANTWOORD_MS 5000
static char s_start_id[64] = "";                  // message_id van de opdracht die op het scherm wacht
static char s_start_naam[16] = "";                // welke opdracht dat is: "start", "next", ...
static TickType_t s_start_tijd = 0;
static portMUX_TYPE s_start_slot = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_net_modus_wachtrij;

/* ---- Brouwverslag ----
 * Op het einde van de sessie stuurt het scherm brouw/verslag (met nr, net als een
 * melding). Wij zetten het zonder nr op MQTT brouw/verslag. Lukt dat niet (geen
 * MQTT), dan bewaren we het en probeert receive_task het elke 2 s opnieuw.
 * Alleen receive_task gebruikt deze variabelen. */
#define VERSLAG_HERPROBEER_MS 2000
static char s_verslag[SCHERM_UART_REGEL_MAX] = "";   // leeg = niets te versturen
static TickType_t s_verslag_poging = 0;

// Laatste wensen van het scherm (uit brouw/stuur)
static float s_kp = 0.0f;
static float s_ki = 0.0f;
static float s_kd = 0.0f;   

/* ketel/herstart ("Opnieuw proberen" na een sensorfout): temp_task start de
 * MAX31865 opnieuw op en wist daarna de vergrendeling van de verwarming. */
static atomic_bool s_herstart_gevraagd = false;
#define SENSOR_HERPROBEER_MS 5000   // mislukte initialisatie: zo vaak opnieuw proberen

/* net/vraag: het scherm wil meteen net/toestand (bv. net opgestart) */
static volatile bool s_toestand_gevraagd = false;

static void verslag_publiceren(void) 
{
    if (s_verslag[0] == '\0' || !brouw_mqtt_is_verbonden())
    {
        return;
    }
    if (brouw_mqtt_publiceer("brouw/verslag", s_verslag) == ESP_OK)
    {
        ESP_LOGI("verslag", "Brouwverslag in MQTT-wachtrij gezet.");
        s_verslag[0] = '\0';
    }
}

/* Neemt het id van de wachtende opdracht weg als het die opdracht is
 * (anders, of als er geen wacht: id blijft leeg). */
static void start_id_nemen(const char *naam, char *id, size_t grootte)
{
    id[0] = '\0';
    taskENTER_CRITICAL(&s_start_slot);
    if (s_start_id[0] != '\0' && strcmp(s_start_naam, naam) == 0) {
        strlcpy(id, s_start_id, grootte);
        s_start_id[0] = '\0';
        s_start_naam[0] = '\0';
    }
    taskEXIT_CRITICAL(&s_start_slot);
}

static bool net_toestand_versturen(bool wifi, bool mqtt, bool online, bool configuratie)
{
    char ssid[33] = "";
    brouw_netwerk_lees_ssid(ssid);

    brouw_netwerk_mqtt_t broker = {0};
    brouw_netwerk_lees_mqtt(&broker);

    // Zonder wifi geen MQTT, zonder MQTT geen server.
    mqtt = wifi && mqtt;
    online = mqtt && online;

    cJSON *json = cJSON_CreateObject();

    if (json == NULL ||
        cJSON_AddBoolToObject(json, "wifi", wifi) == NULL ||
        cJSON_AddBoolToObject(json, "mqtt", mqtt) == NULL ||
        cJSON_AddBoolToObject(json, "online", online) == NULL ||
        cJSON_AddStringToObject(json, "modus",
                                configuratie ? "configuratie" : "werking") == NULL ||
        cJSON_AddStringToObject(json, "ssid", ssid) == NULL ||
        cJSON_AddStringToObject(json, "server", broker.host) == NULL ||
        cJSON_AddNumberToObject(json, "poort", broker.poort) == NULL) {
        cJSON_Delete(json);
        return false;
    }

    char *inhoud = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    if (inhoud == NULL) {
        return false;
    }

    scherm_uart_verstuur("net/toestand", inhoud);

    cJSON_free(inhoud);
    return true;
}

static void net_toestand_taak(void *arg)
{
    (void)arg;

    uint32_t afgehandeld = 0;
    bool bewaken = true;
    bool forceer = true;

    bool vorige_geldig = false;
    bool vorige_wifi = false;
    bool vorige_mqtt = false;
    bool vorige_online = false;
    bool vorige_configuratie = false;

    for (;;) {
        const uint32_t nummer =
            brouw_netwerk_configuratienummer();

        if (s_toestand_gevraagd) {
            s_toestand_gevraagd = false;
            forceer = true;
        }

        // Nieuwe configuratie: wacht eerst op het resultaat.
        if (nummer != afgehandeld) {
            brouw_mqtt_stop();
            const esp_err_t mqtt_start = brouw_mqtt_start();

            TickType_t begin = xTaskGetTickCount();

            while (brouw_netwerk_configuratienummer() == nummer &&
                   !brouw_netwerk_verbindingspoging_klaar() &&
                   xTaskGetTickCount() - begin <
                       pdMS_TO_TICKS(30000)) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }

            // Een nieuwe opslag vervangt de lopende poging.
            if (brouw_netwerk_configuratienummer() != nummer) {
                continue;
            }

            if (brouw_netwerk_status() ==
                    BROUW_NETWERK_IP_GEREED &&
                mqtt_start == ESP_OK) {

                begin = xTaskGetTickCount();

                while (brouw_netwerk_configuratienummer() == nummer &&
                       brouw_netwerk_status() ==
                           BROUW_NETWERK_IP_GEREED &&
                       !brouw_mqtt_is_verbonden() &&
                       !brouw_mqtt_verbindingspoging_mislukt() &&
                       xTaskGetTickCount() - begin <
                           pdMS_TO_TICKS(15000)) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
            }

            if (brouw_netwerk_configuratienummer() != nummer) {
                continue;
            }

            afgehandeld = nummer;
            bewaken = true;

            // Na iedere opslag één resultaatbericht,
            // ook als de uitkomst hetzelfde is als daarvoor.
            forceer = true;
        }

        // Na het eerste resultaat: alleen wijzigingen melden.
        if (bewaken &&
            brouw_netwerk_configuratienummer() == afgehandeld) {

            const brouw_netwerk_status_t toestand =
                brouw_netwerk_status();

            const bool wifi =
                toestand == BROUW_NETWERK_IP_GEREED;

            const bool mqtt =
                wifi && brouw_mqtt_is_verbonden();

            // Server online: retained "online" op brouwer/server/status
            const bool online =
                mqtt && brouw_mqtt_server_online();

            const bool configuratie =
                toestand == BROUW_NETWERK_SETUP;

            if (forceer || !vorige_geldig ||
                wifi != vorige_wifi ||
                mqtt != vorige_mqtt ||
                online != vorige_online ||
                configuratie != vorige_configuratie) {

                if (net_toestand_versturen(
                        wifi, mqtt, online, configuratie)) {

                    vorige_wifi = wifi;
                    vorige_mqtt = mqtt;
                    vorige_online = online;
                    vorige_configuratie = configuratie;
                    vorige_geldig = true;
                    forceer = false;
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static bool message_is_new(int nr)
{
    for(int i = 0; i < 8; i++)
    {
        if(last_message[i] == nr)
        {
            return false;
        }
    }
    last_message[next_index] = nr;
    next_index = (next_index + 1) % 8;
    return true;
}

esp_err_t spi_init(void)
{
    max31865_config_t config = {
        .spi_host = SPI_HOST,
        .pin_sck = PIN_NUM_CLK,
        .pin_mosi = PIN_NUM_MOSI,
        .pin_miso = PIN_NUM_MISO,
        .pin_cs = PIN_NUM_CS,
        .rtd_nominal_ohms = 100.0f,
        .reference_resistor_ohms = 430.0f,
        .temperature_offset_c = 0.0f,
        .filter_50hz = false,
    };

    esp_err_t err = max31865_init(&sensor, &config);
    if (err != ESP_OK) 
    {
        //Wanneer dit voorkomt moet error gegeven worden aan ESP32 scherm
        printf("Failed to initialize MAX31865: %s\n", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

void temp_task(void *parameters)
{
    (void)parameters;
    esp_err_t init = spi_init();
    if (init != ESP_OK) {
        ESP_LOGE("temperatuur", "Initialisatie MAX31865: %s", esp_err_to_name(init));
    }
    bool reset_na_meting = false;           // na een herstart: vergrendeling wissen na de eerste goede meting
    TickType_t laatste_poging = xTaskGetTickCount();

    TickType_t vorige = xTaskGetTickCount();
    for (;;) {
        if (atomic_exchange(&s_herstart_gevraagd, false)) 
        {
            // De temperatuur van vóór de herinitialisatie is niet meer geldig.
            brouw_verwarming_temperatuur(NAN, false);
                   
            if (init == ESP_OK) {
                (void)max31865_deinit(&sensor);
            }
            init = spi_init();
            laatste_poging = xTaskGetTickCount();
            reset_na_meting = true;
            ESP_LOGI("temperatuur", "Herstart MAX31865: %s", esp_err_to_name(init));
        } else if (init != ESP_OK &&
                   xTaskGetTickCount() - laatste_poging >= pdMS_TO_TICKS(SENSOR_HERPROBEER_MS)) {
            // Initialisatie mislukt: af en toe opnieuw proberen
            init = spi_init();
            laatste_poging = xTaskGetTickCount();
        }

        float temperatuur_c = NAN;
        esp_err_t meting = ESP_ERR_INVALID_STATE;
        if (init == ESP_OK) {
            meting = max31865_read_temperature(&sensor, &temperatuur_c);
        }
        brouw_verwarming_temperatuur(temperatuur_c, meting == ESP_OK);

        if (reset_na_meting && meting == ESP_OK) {
            reset_na_meting = false;
            // Lukt alleen als het doel 0 is en de ketel onder max_temp_c - 5 °C zit
            const esp_err_t reset = brouw_verwarming_reset_fout();
            ESP_LOGI("temperatuur", "Herstart: %.1f °C, vergrendeling wissen: %s",
                     (double)temperatuur_c, esp_err_to_name(reset));
        }
        // Geen UART/MQTT in de meettaak: de PID krijgt elke 200 ms een nieuwe meting.
        xTaskDelayUntil(&vorige, pdMS_TO_TICKS(200));
    }
}

//Demo start
static void verwarming_demo_led_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    const ledc_channel_config_t kanaal = {
        .gpio_num = PIN_VERWARMING_DEMO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&kanaal));
}
//Demo einde

static void ketel_temp_taak(void *parameters)
{
    (void)parameters;
    for (;;) {
        brouw_verwarming_status_t status;
        if (brouw_verwarming_lees(&status) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        //Demo start
        const uint32_t duty = (uint32_t)status.vermogen * 1023U / 100U;
        ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty));
        ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
        //Demo einde

        // Eén momentopname voor scherm en MQTT. vermogen is altijd 0..100.
        char json[100];
        if (status.sensor_ok && status.overtemperatuur) {
            // Vergrendeld: het scherm toont dan zijn foutscherm ("Opnieuw proberen" = ketel/herstart)
            snprintf(json, sizeof(json), "{\"temp\":%.1f,\"ok\":false,\"vermogen\":0,\"reden\":\"overtemperatuur\"}",
                     (double)status.temperatuur_c);
        } else if (status.sensor_ok) {
            snprintf(json, sizeof(json), "{\"temp\":%.1f,\"ok\":true,\"vermogen\":%u}",
                     (double)status.temperatuur_c, (unsigned)status.vermogen);
        } else {
            snprintf(json, sizeof(json), "{\"temp\":null,\"ok\":false,\"vermogen\":0}");
        }

        const esp_err_t uart = scherm_uart_verstuur("ketel/temp", json);
        if (uart != ESP_OK) {
            ESP_LOGW("temperatuur", "UART versturen: %s", esp_err_to_name(uart));
        }

        // Bestaand MQTT-contract: losse tekstwaarden, MAC-voorvoegsel automatisch.
        if (brouw_mqtt_is_verbonden()) {
            char tekst[16];
            if (status.sensor_ok) {
                snprintf(tekst, sizeof(tekst), "%.1f", (double)status.temperatuur_c);
                brouw_mqtt_publiceer("sensor/temperatuur", tekst); //Publiceren van de temperatuur
            }
            snprintf(tekst, sizeof(tekst), "%u", (unsigned)status.vermogen);
            brouw_mqtt_publiceer("actuator/verwarming/state", tekst); //Publiceren van de verwarmingsstatus
            brouw_mqtt_publiceer("actuator/pomp/state", status.pomp_aan ? "on" : "off"); //Publiceren van de pompstatus
        }

        // Bij overtemperatuur is de sensor nog geldig, maar blijft vermogen nul.
        if (status.overtemperatuur) {
            ESP_LOGE("verwarming", "Overtemperatuur vergrendeld; eerst afkoelen en bewust resetten.");
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* Haalt recepten uit de wachtrij van brouw_mqtt. Wacht het scherm erop, dan
 * omzetten en doorsturen; anders meteen weigeren. */
static void recept_taak(void *arg)
{
    (void)arg;

    for (;;) {
        brouw_mqtt_recept_t recept = {0};
        const esp_err_t fout = brouw_mqtt_ontvang_recept(&recept, pdMS_TO_TICKS(500));
        if (fout != ESP_OK) {
            // ESP_ERR_TIMEOUT: niets binnen. Een ongeldig recept is al geweigerd.
            if (fout == ESP_ERR_INVALID_STATE) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            continue;
        }

        // Hetzelfde recept nog eens (MQTT QoS kan dubbel leveren): negeren
        if (strcmp(recept.message_id, s_vorig_recept_id) == 0) {
            ESP_LOGI("recept", "Recept %s al verwerkt, genegeerd.", recept.message_id);
            brouw_mqtt_recept_vrijgeven(&recept);
            continue;
        }
        
        if (!s_wacht_op_recept) {
            ESP_LOGW("recept", "Recept %s geweigerd: het scherm wacht niet.", recept.message_id);
            brouw_mqtt_ack(recept.message_id, false,
                           "ketel wacht niet op een recept: druk eerst op Automatisch");
            brouw_mqtt_recept_vrijgeven(&recept);
            continue;
        }

        char *voor_scherm = NULL;
        const char *reden = recept_omzetten(recept.data, &voor_scherm);
        if (reden != NULL) {
            ESP_LOGW("recept", "Recept %s ongeldig: %s", recept.message_id, reden);
            brouw_mqtt_ack(recept.message_id, false, reden);
            // Het scherm laten weten dat het mislukt is (vinkje 2 rood)
            char json[160];
            snprintf(json, sizeof(json), "{\"status\":\"fout\",\"reden\":\"%s\"}", reden);
            scherm_uart_verstuur("net/status", json);
        } else {
            ESP_LOGI("recept", "Recept %s naar het scherm.", recept.message_id);
            strlcpy(s_recept_id, recept.message_id, sizeof(s_recept_id));
            strlcpy(s_vorig_recept_id, recept.message_id, sizeof(s_vorig_recept_id));
            scherm_uart_verstuur("recept", voor_scherm);   // ack volgt na recept_ok / recept_fout
            free(voor_scherm);
        }
        s_wacht_op_recept = false;
        brouw_mqtt_recept_vrijgeven(&recept);
    }
}

/* Haalt opdrachten (cmd/start, cmd/next, ...) uit de wachtrij van brouw_mqtt en
 * geeft ze door aan het scherm. Antwoordt het scherm niet op tijd, dan een
 * negatieve ack. */
static void opdracht_taak(void *arg)
{
    (void)arg;
    char vorig_id[64] = "";

    for (;;) {
        brouw_mqtt_opdracht_t opdracht;
        if (brouw_mqtt_ontvang_opdracht(&opdracht, pdMS_TO_TICKS(200)) == ESP_OK) {

            if (strcmp(opdracht.message_id, vorig_id) == 0) {
                // MQTT QoS 1 kan hetzelfde bericht twee keer leveren
                ESP_LOGI("start", "Opdracht %s al verwerkt, genegeerd.", opdracht.message_id);
            } else {
                strlcpy(vorig_id, opdracht.message_id, sizeof(vorig_id));

                bool bezig;
                taskENTER_CRITICAL(&s_start_slot);
                bezig = s_start_id[0] != '\0';
                if (!bezig) {
                    strlcpy(s_start_id, opdracht.message_id, sizeof(s_start_id));
                    strlcpy(s_start_naam, opdracht.naam, sizeof(s_start_naam));
                    s_start_tijd = xTaskGetTickCount();
                }
                taskEXIT_CRITICAL(&s_start_slot);

                if (bezig) {
                    brouw_mqtt_ack(opdracht.message_id, false, "er wacht al een opdracht op het scherm");
                } else {
                    ESP_LOGI("start", "Opdracht %s (%s) naar het scherm.", opdracht.naam, opdracht.message_id);
                    esp_err_t fout;
                    if (strcmp(opdracht.naam, "start") == 0) {
                        fout = scherm_uart_verstuur("brouw/start", "{}");
                    } else {
                        char json[48];
                        snprintf(json, sizeof(json), "{\"opdracht\":\"%s\"}", opdracht.naam);
                        fout = scherm_uart_verstuur("brouw/opdracht", json);
                    }
                    if (fout != ESP_OK) {
                        // Niet verstuurd: meteen een negatieve ack, niet 5 s wachten
                        ESP_LOGW("start", "Opdracht %s versturen mislukt: %s", opdracht.naam, esp_err_to_name(fout));
                        char id[64];
                        start_id_nemen(opdracht.naam, id, sizeof(id));
                        if (id[0] != '\0') {
                            brouw_mqtt_ack(id, false, "kan het scherm niet bereiken");
                        }
                    }
                }
            }
        }

        // Geen antwoord van het scherm binnen 5 s?
        char id[64] = "";
        taskENTER_CRITICAL(&s_start_slot);
        if (s_start_id[0] != '\0' &&
            xTaskGetTickCount() - s_start_tijd > pdMS_TO_TICKS(START_ANTWOORD_MS)) {
            strlcpy(id, s_start_id, sizeof(id));
            s_start_id[0] = '\0';
            s_start_naam[0] = '\0';
        }
        taskEXIT_CRITICAL(&s_start_slot);
        if (id[0] != '\0') {
            ESP_LOGW("start", "Scherm antwoordt niet op opdracht %s.", id);
            brouw_mqtt_ack(id, false, "scherm antwoordt niet");
        }
    }
}

static bool pid_getal_lezen(const cJSON *data, const char *naam, float *waarde)
{
    const cJSON *veld = cJSON_GetObjectItemCaseSensitive(data, naam);
    if (veld == NULL) {
        return true;
    }
    if (!cJSON_IsNumber(veld) || !isfinite(veld->valuedouble) ||
        veld->valuedouble < 0.0 || veld->valuedouble > FLT_MAX) {
        return false;
    }
    *waarde = (float)veld->valuedouble;
    return true;
}

static void verwarming_stuur_verwerken(const cJSON *data)
{
    float doel = 0.0f;  // Ontbrekende doelwaarde = uit, volgens UART-afspraak.
    float kp = s_kp;
    float ki = s_ki;
    float kd = s_kd;
    const bool geldig = cJSON_IsObject(data) &&
        pid_getal_lezen(data, "doel", &doel) &&
        pid_getal_lezen(data, "kp", &kp) &&
        pid_getal_lezen(data, "ki", &ki) &&
        pid_getal_lezen(data, "kd", &kd);

    const esp_err_t fout = geldig
        ? brouw_verwarming_stuur(doel, kp, ki, kd)
        : ESP_ERR_INVALID_ARG;
    if (fout == ESP_OK) {
        s_kp = kp;
        s_ki = ki;
        s_kd = kd;
    } else {
        brouw_verwarming_stop();
        ESP_LOGW("verwarming", "Stuurbericht geweigerd: %s", esp_err_to_name(fout));
    }
}

static void bericht_verwerken(const scherm_uart_bericht_t *bericht)
{
    const char* einde = NULL;
    cJSON *data = cJSON_ParseWithOpts(bericht->json, &einde, true);
    if (data == NULL)
    {
        return;
    }

    //"brouw/stuur"
    if (strcmp(bericht->onderwerp, "brouw/stuur") == 0)
    {
        verwarming_stuur_verwerken(data);

        // Ontbrekend of niet-boolean veld: pomp uit.
        const bool pomp_aan = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "pomp"));
        const esp_err_t fout = brouw_pomp_stuur(pomp_aan);

        if (fout != ESP_OK) {
            ESP_LOGW("pomp", "Pompaansturing mislukt: %s",
                 esp_err_to_name(fout));
        }

        // "zoemer":"uit", "melding" of "alarm" (ontbreekt of onbekend = uit)
        brouw_zoemer_zet_tekst(cJSON_GetStringValue(
            cJSON_GetObjectItemCaseSensitive(data, "zoemer")));
    }
    //"ketel/herstart": knop "Opnieuw proberen" na een sensorfout
    else if (strcmp(bericht->onderwerp, "ketel/herstart") == 0)
    {
        ESP_LOGI("temperatuur", "Herstel aangevraagd.");

        // Verwarming uit en PID-historiek wissen.
        brouw_verwarming_stop();

        // Pomp uit.
        (void)brouw_pomp_stuur(false);

        // Meteen aangeven dat een nieuwe meting nodig is.
        brouw_verwarming_temperatuur(NAN, false);

        // De meettaak voert de sensorherinitialisatie uit.
        atomic_store(&s_herstart_gevraagd, true);
    }
    //"net/vraag": meteen net/toestand sturen
    else if (strcmp(bericht->onderwerp, "net/vraag") == 0)
    {
        s_toestand_gevraagd = true;
    }
    //"brouw/status"
    else if (strcmp(bericht->onderwerp, "brouw/status") == 0)
    {
        // Alleen voor de website: doorsturen naar MQTT. Niets terugsturen naar het scherm.
        if (brouw_mqtt_is_verbonden())
        {
            brouw_mqtt_publiceer("brouw/status", bericht->json);
        }
    }
    //"net/start"
    else if (strcmp(bericht->onderwerp, "net/start") == 0)
    {
        // Echt controleren: MQTT verbonden en de server online (brouwer/server/status).
        if (!brouw_mqtt_is_verbonden())
        {
            scherm_uart_verstuur("net/status", "{\"status\":\"fout\",\"reden\":\"geen MQTT\"}");
        }
        else if (!brouw_mqtt_server_online())
        {
            scherm_uart_verstuur("net/status", "{\"status\":\"fout\",\"reden\":\"server offline\"}");
        }
        else
        {
            scherm_uart_verstuur("net/status", "{\"status\":\"verbonden\"}");
            // Vanaf nu wachten op een recept van de website (recept_taak)
            s_recept_id[0] = '\0';
            s_wacht_op_recept = true;
        }
    }
    //"net/stop"
    else if (strcmp(bericht->onderwerp, "net/stop") == 0)
    {
        printf("Stop commando ontvangen: niet meer wachten op een recept.\n");
        s_wacht_op_recept = false;
    }
    //"net/modus"
    else if (strcmp(bericht->onderwerp, "net/modus") == 0)
    {
        const char *modus = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(data, "modus"));

        if (modus == NULL || (strcmp(modus, "configuratie") != 0 && strcmp(modus, "werking") != 0))
        {
            ESP_LOGW("net_modus", "Ongeldige netwerkmodus");
        }
        else
        {
            const bool configuratie = strcmp(modus, "configuratie") == 0;

            // Alleen de aanvraag doorgeven, zonder op MQTT te wachten.
            xQueueOverwrite(s_net_modus_wachtrij, &configuratie);
        }
    }
    else if (strcmp(bericht->onderwerp, "brouw/meld") == 0)
    {
        cJSON* nummer = cJSON_GetObjectItemCaseSensitive(data, "nr");
        if (cJSON_IsNumber(nummer) && nummer->valuedouble >= 1 &&
            nummer->valuedouble <= INT_MAX &&
            nummer->valuedouble == (int)nummer->valuedouble)
        {
            int nr = (int)nummer->valuedouble;
            char ack[32];
            snprintf(ack, sizeof(ack), "{\"nr\":%d}", nr);

            //ALTIJD bevestigen, ook wanneer dezelfde melding opnieuw komt.
            esp_err_t err = scherm_uart_verstuur("ack", ack);
            if (err != ESP_OK)
            {
                printf("Ack versturen mislukt: %s\n", esp_err_to_name(err));
            }

            if (message_is_new(nr))
            {
                printf("Nieuwe melding: %s\n", bericht->json);
                const char *naam = cJSON_GetStringValue(
                    cJSON_GetObjectItemCaseSensitive(data, "naam"));

                // Doorgeven aan de website (het antwoord op een opdracht wordt een ack, zie onder)
                if (brouw_mqtt_is_verbonden() &&
                    (naam == NULL || strcmp(naam, "opdracht") != 0))
                {
                    brouw_mqtt_publiceer("brouw/melding", bericht->json);
                }

                // Antwoord van het scherm op het recept: doorgeven aan de website
                if (naam != NULL && s_recept_id[0] != '\0' &&
                    (strcmp(naam, "recept_ok") == 0 || strcmp(naam, "recept_fout") == 0))
                {
                    const bool ok = strcmp(naam, "recept_ok") == 0;
                    const char *reden = cJSON_GetStringValue(
                        cJSON_GetObjectItemCaseSensitive(data, "reden"));
                    brouw_mqtt_ack(s_recept_id, ok,
                                   ok ? NULL : (reden != NULL && reden[0] != '\0'
                                                ? reden : "scherm weigert het recept"));
                    s_recept_id[0] = '\0';
                }

                // Antwoord van het scherm op cmd/start van de website
                if (naam != NULL &&
                    (strcmp(naam, "start") == 0 || strcmp(naam, "start_fout") == 0))
                {
                    char id[64];
                    start_id_nemen("start", id, sizeof(id));
                    if (id[0] != '\0')
                    {
                        const bool ok = strcmp(naam, "start") == 0;
                        const char *reden = cJSON_GetStringValue(
                            cJSON_GetObjectItemCaseSensitive(data, "reden"));
                        brouw_mqtt_ack(id, ok,
                                       ok ? NULL : (reden != NULL && reden[0] != '\0'
                                                    ? reden : "scherm kan niet starten"));
                    }
                }

                // Antwoord van het scherm op cmd/next, cmd/pause, cmd/resume of cmd/stop
                if (naam != NULL && strcmp(naam, "opdracht") == 0)
                {
                    const char *welke = cJSON_GetStringValue(
                        cJSON_GetObjectItemCaseSensitive(data, "opdracht"));
                    char id[64];
                    start_id_nemen(welke != NULL ? welke : "", id, sizeof(id));
                    if (id[0] != '\0')
                    {
                        const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "ok"));
                        const char *reden = cJSON_GetStringValue(
                            cJSON_GetObjectItemCaseSensitive(data, "reden"));
                        brouw_mqtt_ack(id, ok,
                                       ok ? NULL : (reden != NULL && reden[0] != '\0'
                                                    ? reden : "scherm kan het niet uitvoeren"));
                    }
                }
            }
        }
    }
    else if (strcmp(bericht->onderwerp, "brouw/verslag") == 0)
    {
        cJSON* nummer = cJSON_GetObjectItemCaseSensitive(data, "nr");
        if (cJSON_IsNumber(nummer) && nummer->valuedouble >= 1 &&
            nummer->valuedouble <= INT_MAX &&
            nummer->valuedouble == (int)nummer->valuedouble)
        {
            int nr = (int)nummer->valuedouble;
            char ack[32];
            snprintf(ack, sizeof(ack), "{\"nr\":%d}", nr);
            scherm_uart_verstuur("ack", ack);      // altijd bevestigen, ook bij herhaling

            if (message_is_new(nr))
            {
                // nr is alleen voor de kabel: zonder nr naar de website
                cJSON_DeleteItemFromObjectCaseSensitive(data, "nr");
                char *zonder_nr = cJSON_PrintUnformatted(data);
                if (zonder_nr != NULL)
                {
                    ESP_LOGI("verslag", "Brouwverslag ontvangen (%u tekens).", (unsigned)strlen(zonder_nr));
                    strlcpy(s_verslag, zonder_nr, sizeof(s_verslag));
                    cJSON_free(zonder_nr);
                    s_verslag_poging = xTaskGetTickCount();
                    verslag_publiceren();
                }
            }
        }
    }
    else
    {
        printf("Onbekend onderwerp: %s\n", bericht->onderwerp);
    }

    cJSON_Delete(data);
}

void receive_task(void *parameters)
{
    TickType_t last_send = xTaskGetTickCount();
    bool timeout_reported = false;

    while (1)
    {
        scherm_uart_bericht_t bericht;
        esp_err_t err = scherm_uart_ontvang(&bericht, pdMS_TO_TICKS(50));
        //Tijd tot timeout:
        if(xTaskGetTickCount() - last_send >= pdMS_TO_TICKS(2000) && !timeout_reported)
        {
            printf("Geen berichten ontvangen gedurende 2 seconden.\n");
            memset(last_message, 0, sizeof(last_message));
            next_index = 0;
            timeout_reported = true;
            brouw_verwarming_stop();
            (void)brouw_pomp_stuur(false);
            brouw_zoemer_zet(BROUW_ZOEMER_UIT);
        }

        // Brouwverslag dat nog niet op MQTT kon: opnieuw proberen
        if (s_verslag[0] != '\0' &&
            xTaskGetTickCount() - s_verslag_poging >= pdMS_TO_TICKS(VERSLAG_HERPROBEER_MS))
        {
            s_verslag_poging = xTaskGetTickCount();
            verslag_publiceren();
        }

        if(err == ESP_OK)
        {
            if(strcmp(bericht.onderwerp, "brouw/stuur") == 0)
            {
                last_send = xTaskGetTickCount();
                timeout_reported = false;
            }
            bericht_verwerken(&bericht);
        }
        else if (err != ESP_ERR_TIMEOUT)
        {
            printf("UART-ontvangst fout: %s\n", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

static void net_modus_taak(void *parameters)
{
    (void)parameters;

    bool configuratie;

    while (1)
    {
        if (xQueueReceive(s_net_modus_wachtrij,
                          &configuratie, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }

        esp_err_t fout;

        if (configuratie)
        {
            if (brouw_mqtt_is_verbonden())
            {
                esp_err_t offline = brouw_mqtt_meld_offline(
                    pdMS_TO_TICKS(1000));

                if (offline != ESP_OK)
                {
                    ESP_LOGW("net_modus", "Offline melden: %s",
                             esp_err_to_name(offline));
                }
            }

            fout = brouw_netwerk_vraag_setup();
        }
        else
        {
            fout = brouw_netwerk_vraag_werking();
        }

        if (fout != ESP_OK)
        {
            ESP_LOGW("net_modus", "Modusaanvraag mislukt: %s",
                     esp_err_to_name(fout));
        }
    }
}

void app_main(void)
{
    const brouw_verwarming_config_t verwarming_config = {
        .gpio = PIN_VERWARMING,
        .pomp_gpio = PIN_POMP,
        .pomp_actief_hoog = true,
        .actief_hoog = true,
        .venster_ms = 2000,
        .stuur_timeout_ms = 2000,
        .sensor_timeout_ms = 1000,
        .max_temp_c = 110.0f,
    };
    ESP_ERROR_CHECK(brouw_verwarming_init(&verwarming_config));
    ESP_ERROR_CHECK(brouw_zoemer_init(PIN_ZOEMER, true));

    const scherm_uart_config_t scherm_config = {
    .uart_poort = UART_POORT,
    .pin_tx = PIN_NUM_TX,
    .pin_rx = PIN_NUM_RX,
    };

    ESP_ERROR_CHECK(scherm_uart_init(&scherm_config));

    s_net_modus_wachtrij = xQueueCreate(1, sizeof(bool));

    if (s_net_modus_wachtrij == NULL)
    {
        brouw_verwarming_stop();
        ESP_LOGE("main", "Kan wachtrij voor netwerkmodus niet maken");
        return;
    }

    //demo start
    verwarming_demo_led_init();
    //demo einde

    if (xTaskCreate(temp_task, "Temperature task", 1024*8, NULL, 5, &temp_handle) != pdPASS ||
        xTaskCreate(ketel_temp_taak, "ketel_temp", 1024*8, NULL, 5, NULL) != pdPASS ||
        xTaskCreate(receive_task, "Receive task", 1024*8, NULL, 5, NULL) != pdPASS) {
        brouw_verwarming_stop();
        ESP_LOGE("main", "Kan meet-, telemetrie- of ontvangsttaak niet starten");
        return;
    }

    const esp_err_t fout = brouw_netwerk_start(webserverPassword, false);
    if (fout != ESP_OK) 
    {
        ESP_LOGE("main", "Netwerkstart: %s", esp_err_to_name(fout));
    }

    ESP_ERROR_CHECK(brouw_mqtt_init("Brouwketel 1", true));

    if (xTaskCreate(net_modus_taak, "net_modus", 1024 * 6, NULL, 3, NULL) != pdPASS)
    {
        brouw_verwarming_stop(); 
        ESP_LOGE("main", "Kan netwerkmodustaak niet starten");
        return;
    }

    if (xTaskCreate(recept_taak, "recept", 1024 * 8, NULL, 5, NULL) != pdPASS)
    {
        ESP_LOGE("main", "Kan recepttaak niet starten");
    }

    if (xTaskCreate(opdracht_taak, "opdracht", 1024 * 6, NULL, 5, NULL) != pdPASS)
    {
        ESP_LOGE("main", "Kan opdrachttaak niet starten");
    }

    if (xTaskCreate(net_toestand_taak, "net_toestand", 1024 * 8, NULL, 5, NULL) != pdPASS) 
    {
        ESP_LOGE("main", "Kan netwerktoestand-taak niet starten");
    }
}
