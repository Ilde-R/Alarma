#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "sensor.h"
#include "backend_config.h"

#define BACKEND_TAG "BACKEND_CONFIG"

// Constantes centralizadas NVS
#define NVS_NAMESPACE "config"
#define NVS_KEY_THRESHOLD "threshold"
#define NVS_KEY_SCALE "scale"
#define NVS_KEY_INTERVAL_MS "interval_ms"

// Valores por defecto (alineados con sensor.h)
#define DEFAULT_THRESHOLD SENSOR_DEFAULT_UMBRAL
#define DEFAULT_SCALE SENSOR_DEFAULT_SCALE
#define DEFAULT_INTERVAL_MS 1000U

// Límites de validación (unificados con sensor.h)
#define MIN_THRESHOLD SENSOR_MIN_THRESHOLD_PSI
#define MAX_THRESHOLD SENSOR_MAX_THRESHOLD_PSI
#define MIN_SCALE SENSOR_MIN_SCALE
#define MAX_SCALE SENSOR_MAX_SCALE
#define MIN_INTERVAL_MS 100U
#define MAX_INTERVAL_MS 86400000U  // 24 horas

/**
 * @brief Establece valores por defecto en la configuración
 * 
 * @param config Puntero a estructura de configuración
 */
void backend_config_set_defaults(backend_config_t* config) {
    if (config == NULL) {
        return;
    }

    config->threshold = DEFAULT_THRESHOLD;
    config->scale = DEFAULT_SCALE;
    config->interval_ms = DEFAULT_INTERVAL_MS;
}

/**
 * @brief Valida que la configuración esté en rangos válidos
 * 
 * @param config Configuración a validar
 * @return true si válida, false si fuera de rango
 */
static bool backend_config_validate(const backend_config_t* config) {
    if (config == NULL) {
        return false;
    }
    
    if (config->threshold < MIN_THRESHOLD || config->threshold > MAX_THRESHOLD ||
        isnan(config->threshold) || isinf(config->threshold)) {
        ESP_LOGE(BACKEND_TAG, "Threshold inválido: %.4f (rango %.1f-%.1f)", 
                 (double)config->threshold, (double)MIN_THRESHOLD, (double)MAX_THRESHOLD);
        return false;
    }
    
    if (config->scale < MIN_SCALE || config->scale > MAX_SCALE ||
        isnan(config->scale) || isinf(config->scale)) {
        ESP_LOGE(BACKEND_TAG, "Scale inválido: %.4f (rango %.2f-%.1f)",
                 (double)config->scale, (double)MIN_SCALE, (double)MAX_SCALE);
        return false;
    }
    
    if (config->interval_ms < MIN_INTERVAL_MS || config->interval_ms > MAX_INTERVAL_MS) {
        ESP_LOGE(BACKEND_TAG, "Interval inválido: %lu ms (rango %u-%u)", 
                 config->interval_ms, MIN_INTERVAL_MS, MAX_INTERVAL_MS);
        return false;
    }
    
    return true;
}

/**
 * @brief Carga configuración desde NVS
 * 
 * Si no existe o hay error, establece valores por defecto.
 * 
 * @param config Puntero a estructura para recibir configuración
 * @return ESP_OK si éxito (incluso si usa defaults), error si falla crítica
 */
esp_err_t backend_config_load(backend_config_t* config) {
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // Establecer defaults primero
    backend_config_set_defaults(config);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    
    if (err != ESP_OK) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(BACKEND_TAG, "Namespace NVS no existe, usando defaults");
            return ESP_OK;
        }
        ESP_LOGE(BACKEND_TAG, "Error abriendo NVS: %s", esp_err_to_name(err));
        return err;
    }

    // Cargar threshold
    size_t length = sizeof(config->threshold);
    err = nvs_get_blob(handle, NVS_KEY_THRESHOLD, &config->threshold, &length);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(BACKEND_TAG, "Error leyendo threshold: %s", esp_err_to_name(err));
    }

    // Cargar scale
    length = sizeof(config->scale);
    err = nvs_get_blob(handle, NVS_KEY_SCALE, &config->scale, &length);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(BACKEND_TAG, "Error leyendo scale: %s", esp_err_to_name(err));
    }

    // Cargar interval_ms
    err = nvs_get_u32(handle, NVS_KEY_INTERVAL_MS, &config->interval_ms);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(BACKEND_TAG, "Error leyendo interval_ms: %s", esp_err_to_name(err));
    }

    nvs_close(handle);
    
    // Validar valores cargados, resetear a defaults si inválidos
    if (!backend_config_validate(config)) {
        ESP_LOGW(BACKEND_TAG, "Configuración NVS inválida, usando defaults");
        backend_config_set_defaults(config);
    }
    
    ESP_LOGI(BACKEND_TAG, "Config cargada: threshold=%.2f scale=%.4f interval=%lu ms",
             (double)config->threshold, (double)config->scale, config->interval_ms);
    return ESP_OK;
}

/**
 * @brief Guarda configuración en NVS
 * 
 * Solo escribe si hay cambios reales (comparación exacta de floats).
 * Valida configuración antes de guardar.
 * 
 * @param config Configuración a guardar
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_config_save(const backend_config_t* config) {
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // Validar antes de guardar
    if (!backend_config_validate(config)) {
        return ESP_ERR_INVALID_ARG;
    }

    // Leer configuración actual para comparar
    backend_config_t current_config;
    esp_err_t load_err = backend_config_load(&current_config);
    if (load_err != ESP_OK) {
        ESP_LOGW(BACKEND_TAG, "Error leyendo config actual para comparar: %s", esp_err_to_name(load_err));
        // Continuar de todos modos para forzar escritura
    } else {
        // Comparar con tolerancia para floats
        const float EPSILON = 0.0001f;
        if (fabsf(current_config.threshold - config->threshold) < EPSILON &&
            fabsf(current_config.scale - config->scale) < EPSILON &&
            current_config.interval_ms == config->interval_ms) {
            ESP_LOGD(BACKEND_TAG, "Configuración sin cambios significativos. Omitiendo escritura NVS.");
            return ESP_OK;
        }
    }

    ESP_LOGI(BACKEND_TAG, "Guardando config: threshold=%.2f scale=%.4f interval=%lu ms",
             (double)config->threshold, (double)config->scale, config->interval_ms);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(BACKEND_TAG, "Error abriendo NVS para escritura: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(handle, NVS_KEY_THRESHOLD, &config->threshold, sizeof(config->threshold));
    if (err != ESP_OK) {
        ESP_LOGE(BACKEND_TAG, "Error guardando threshold: %s", esp_err_to_name(err));
        nvs_close(handle);
        return err;
    }

    err = nvs_set_blob(handle, NVS_KEY_SCALE, &config->scale, sizeof(config->scale));
    if (err != ESP_OK) {
        ESP_LOGE(BACKEND_TAG, "Error guardando scale: %s", esp_err_to_name(err));
        nvs_close(handle);
        return err;
    }

    err = nvs_set_u32(handle, NVS_KEY_INTERVAL_MS, config->interval_ms);
    if (err != ESP_OK) {
        ESP_LOGE(BACKEND_TAG, "Error guardando interval_ms: %s", esp_err_to_name(err));
        nvs_close(handle);
        return err;
    }
    
    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGE(BACKEND_TAG, "Error commit NVS: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(BACKEND_TAG, "Configuración guardada exitosamente en NVS");
    }

    nvs_close(handle);
    return err;
}

/**
 * @brief Elimina toda la configuración del NVS (reset a defaults)
 * 
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_config_clear(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            return ESP_OK;  // Ya no existe
        }
        return err;
    }

    esp_err_t final_err = ESP_OK;
    const char* keys[] = { NVS_KEY_THRESHOLD, NVS_KEY_SCALE, NVS_KEY_INTERVAL_MS };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        esp_err_t erase_err = nvs_erase_key(handle, keys[i]);
        if (erase_err != ESP_OK && erase_err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGE(BACKEND_TAG, "Error borrando clave %s: %s", keys[i], esp_err_to_name(erase_err));
            final_err = erase_err;
        }
    }

    if (final_err == ESP_OK) {
        final_err = nvs_commit(handle);
    }

    nvs_close(handle);

    if (final_err == ESP_OK) {
        ESP_LOGI(BACKEND_TAG, "Configuración NVS eliminada");
    }
    return final_err;
}