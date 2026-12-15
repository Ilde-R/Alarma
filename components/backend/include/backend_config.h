#ifndef BACKEND_CONFIG_H
#define BACKEND_CONFIG_H

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    float threshold;
    float scale;
    uint32_t interval_ms;
} backend_config_t;

/**
 * @brief Establece valores por defecto en la configuración
 * @param config Puntero a estructura de configuración
 */
void backend_config_set_defaults(backend_config_t* config);

/**
 * @brief Carga configuración desde NVS
 * @param config Puntero a estructura para recibir configuración
 * @return ESP_OK si éxito (incluso si usa defaults), error si falla crítica
 */
esp_err_t backend_config_load(backend_config_t* config);

/**
 * @brief Guarda configuración en NVS
 * @param config Configuración a guardar
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_config_save(const backend_config_t* config);

/**
 * @brief Elimina toda la configuración del NVS (reset a defaults)
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_config_clear(void);

#endif
