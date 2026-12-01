idf_component_register(
    SRCS "scherm_uart.c"
    INCLUDE_DIRS "."
    REQUIRES freertos esp_driver_gpio esp_driver_uart
    PRIV_REQUIRES esp_driver_uart json
)
