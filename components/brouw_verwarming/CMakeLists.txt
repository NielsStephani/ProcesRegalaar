idf_component_register(SRCS "brouw_verwarming.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_driver_gpio
                       PRIV_REQUIRES freertos esp_timer)
