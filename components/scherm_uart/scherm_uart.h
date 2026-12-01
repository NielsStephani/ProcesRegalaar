#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "driver/gpio.h"
#include "driver/uart.h"

#define SCHERM_UART_REGEL_MAX 2048

typedef struct
{
    uart_port_t uart_poort;
    gpio_num_t pin_tx;
    gpio_num_t pin_rx;
} scherm_uart_config_t;

typedef struct
{
    char onderwerp[24];
    char json[SCHERM_UART_REGEL_MAX];
} scherm_uart_bericht_t;

esp_err_t scherm_uart_init(const scherm_uart_config_t *config);
esp_err_t scherm_uart_verstuur(const char *onderwerp, const char *json);
esp_err_t scherm_uart_ontvang(scherm_uart_bericht_t *bericht,
                            TickType_t wachttijd);
