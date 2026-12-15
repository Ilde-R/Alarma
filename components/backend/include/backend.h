#ifndef BACKEND_H
#define BACKEND_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include "backend_config.h"

/**
 * @brief Inicializa el módulo backend
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_init(void);

/**
 * @brief Inicia la tarea del backend
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_start(void);

/**
 * @brief Detiene la tarea del backend
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_stop(void);

/**
 * @brief Libera recursos del backend
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_deinit(void);

/**
 * @brief Actualiza la configuración del backend en runtime
 * @param config Nueva configuración
 * @return true si éxito, false si error
 */
bool backend_set_config(const backend_config_t* config);

/**
 * @brief Obtiene la configuración actual del backend
 * @param[out] config Puntero para recibir configuración
 * @return true si éxito, false si error
 */
bool backend_get_config(backend_config_t* config);

/**
 * @brief Solicita reprovisioning (limpia credenciales y reinicia provisión)
 * @return true si éxito, false si error
 */
bool backend_request_reprovisioning(void);

/**
 * @brief Verifica si el backend está conectado al WebSocket
 * @return true si conectado, false en caso contrario
 */
bool backend_is_connected(void);

/**
 * @brief Verifica si las credenciales son inválidas
 * @return true si credenciales inválidas
 */
bool backend_credentials_invalid(void);

#endif