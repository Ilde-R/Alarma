idf_component_register(
    SRCS "main.c"
    REQUIRES backend network provision sensor led esp_driver_gpio freertos log
)
