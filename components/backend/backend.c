#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "network.h"
#include "provision.h"
#include "sensor.h"
#include "backend.h"
#include "backend_config.h"
#include "backend_protocol.h"
#include "backend_ws.h"

#define BACKEND_TAG "BACKEND"

// Constantes centralizadas
#define BACKEND_WS_READ_BUF 512
#define WS_RECONNECT_INITIAL_MS 1000
#define WS_RECONNECT_MAX_MS 30000
#define BACKEND_TASK_STACK 8192
#define BACKEND_TASK_PRIORITY 2
#define BACKEND_LOOP_DELAY_MS 50
#define BACKEND_MUTEX_TIMEOUT_MS 100

#ifndef BACKEND_HOST
#define BACKEND_HOST "api.biogestion.nhowt.com"
#endif

#ifndef BACKEND_PORT
#define BACKEND_PORT 443
#endif

// Estado interno del backend
static backend_ws_t s_ws;
static backend_config_t s_config;
static volatile bool s_credentials_invalid = false;
static volatile bool s_reprovisioning = false;
static unsigned long s_ws_reconnect_ms = WS_RECONNECT_INITIAL_MS;
static int64_t s_last_reading_ms = 0;
static bool s_previous_alert = false;
static char s_device_key[NETWORK_DEVICE_KEY_MAX_LEN] = "";
static SemaphoreHandle_t s_backend_mutex = NULL;
static TaskHandle_t s_backend_task_handle = NULL;
static bool s_backend_initialized = false;
static bool s_backend_running = false;

/**
 * @brief Copia configuración de forma thread-safe
 */
static void backend_copy_config_locked(backend_config_t* dest) {
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        *dest = s_config;
        xSemaphoreGive(s_backend_mutex);
    } else {
        // Fallback: copiar sin lock (mejor que bloquear indefinidamente)
        *dest = s_config;
    }
}

/**
 * @brief Actualiza configuración de forma thread-safe
 */
static bool backend_update_config_locked(const backend_config_t* src) {
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }
    s_config = *src;
    xSemaphoreGive(s_backend_mutex);
    return true;
}

/**
 * @brief Tarea principal del backend - maneja WebSocket y envío de datos
 */
static void backend_task(void* arg) {
    (void) arg;
    int64_t now = esp_timer_get_time() / 1000;
    
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        s_last_reading_ms = now;
        xSemaphoreGive(s_backend_mutex);
    }

    for (;;) {
        // Verificar credenciales inválidas
        bool cred_invalid = false;
        if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
            cred_invalid = s_credentials_invalid;
            xSemaphoreGive(s_backend_mutex);
        }
        
        if (cred_invalid) {
            ESP_LOGW(BACKEND_TAG, "KEY INVALIDA - Limpiando credenciales y reiniciando...");
            network_clear_credentials();
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }

        // Verificar reprovisioning
        bool reprovisioning = false;
        if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
            reprovisioning = s_reprovisioning;
            xSemaphoreGive(s_backend_mutex);
        }
        
        if (reprovisioning) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // Verificar conectividad de red
        if (!network_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // Verificar/conectar WebSocket
        bool ws_connected = backend_ws_is_connected(&s_ws);
        if (!ws_connected) {
            char device_key_copy[NETWORK_DEVICE_KEY_MAX_LEN];
            if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                strlcpy(device_key_copy, s_device_key, sizeof(device_key_copy));
                xSemaphoreGive(s_backend_mutex);
            } else {
                strlcpy(device_key_copy, s_device_key, sizeof(device_key_copy));
            }

            if (backend_ws_connect(&s_ws, BACKEND_HOST, BACKEND_PORT, device_key_copy) != ESP_OK) {
                unsigned long reconnect_ms;
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    reconnect_ms = s_ws_reconnect_ms;
                    s_ws_reconnect_ms *= 2;
                    if (s_ws_reconnect_ms > WS_RECONNECT_MAX_MS) {
                        s_ws_reconnect_ms = WS_RECONNECT_MAX_MS;
                    }
                    xSemaphoreGive(s_backend_mutex);
                } else {
                    reconnect_ms = s_ws_reconnect_ms;
                }
                
                ESP_LOGW(BACKEND_TAG, "Fallo de conexion WS. Reintento en %lu ms", reconnect_ms);
                vTaskDelay(pdMS_TO_TICKS(reconnect_ms));
                continue;
            }

            ESP_LOGI(BACKEND_TAG, "WebSocket conectado exitosamente a NestJS");
            
            if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                s_ws_reconnect_ms = WS_RECONNECT_INITIAL_MS;
                now = esp_timer_get_time() / 1000;
                s_last_reading_ms = now;
                xSemaphoreGive(s_backend_mutex);
            }
        }

        // Procesar mensajes WebSocket y enviar lecturas
        if (backend_ws_is_connected(&s_ws)) {
            char buffer[BACKEND_WS_READ_BUF];
            int length = backend_ws_read_message(&s_ws, buffer, sizeof(buffer));
            
            if (length == BACKEND_WS_READ_AUTH_CLOSE) {
                ESP_LOGW(BACKEND_TAG, "Servidor cerro WS con codigo 4001: key invalida o revocada.");
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    s_credentials_invalid = true;
                    xSemaphoreGive(s_backend_mutex);
                }
                backend_ws_close(&s_ws);
                continue;
            }

            if (length == -2) {
                ESP_LOGW(BACKEND_TAG, "Servidor NestJS cerro WS (Mantenimiento/Reinicio). Esperando para reconectar...");
                backend_ws_close(&s_ws);
                continue;
            }
            
            if (length < 0) {
                ESP_LOGW(BACKEND_TAG, "Conexion WS perdida repentinamente.");
                backend_ws_close(&s_ws);
                continue; 
            }
            
            if (length > 0) {
                backend_config_t config_copy;
                backend_copy_config_locked(&config_copy);
                
                // Usar variable local para evitar warning de volatile
                bool cred_invalid_local = false;
                backend_protocol_handle_message(&s_ws, buffer, &config_copy, &cred_invalid_local);
                
                // Si la config cambió, actualizar sensor
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    bool config_changed = (config_copy.threshold != s_config.threshold) || 
                                          (config_copy.scale != s_config.scale) ||
                                          (config_copy.interval_ms != s_config.interval_ms);
                    if (config_changed) {
                        s_config = config_copy;
                    }
                    // Actualizar flag de credenciales inválidas si el protocolo lo marcó
                    if (cred_invalid_local) {
                        s_credentials_invalid = true;
                    }
                    xSemaphoreGive(s_backend_mutex);
                    
                    if (config_changed) {
                        sensor_set_threshold(config_copy.threshold);
                        sensor_set_scale(config_copy.scale);
                    }
                }
                
                if (cred_invalid_local) {
                    continue;
                }
                
                // Verificar conexión WS
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    ws_connected = backend_ws_is_connected(&s_ws);
                    xSemaphoreGive(s_backend_mutex);
                }
                
                if (!ws_connected) {
                    continue;
                }
            }

            now = esp_timer_get_time() / 1000;
            bool alert = sensor_get_alert();
            
            bool alert_changed = false;
            bool should_send = false;
            if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                alert_changed = (alert != s_previous_alert);
                s_previous_alert = alert;
                should_send = (now - s_last_reading_ms >= (int64_t) s_config.interval_ms) || alert_changed;
                if (should_send) {
                    s_last_reading_ms = now;
                }
                xSemaphoreGive(s_backend_mutex);
            }

            if (should_send) {
                backend_protocol_send_pressure(&s_ws, now);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(BACKEND_LOOP_DELAY_MS));
    }
}

/**
 * @brief Inicializa el módulo backend
 * 
 * Carga configuración desde NVS, inicializa WebSocket client,
 * configura sensor con threshold/scale guardados.
 * 
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t backend_init(void) {
    if (s_backend_initialized) {
        ESP_LOGW(BACKEND_TAG, "Backend ya inicializado");
        return ESP_ERR_INVALID_STATE;
    }

    s_backend_mutex = xSemaphoreCreateMutex();
    if (s_backend_mutex == NULL) {
        ESP_LOGE(BACKEND_TAG, "Error creando mutex");
        return ESP_ERR_NO_MEM;
    }

    backend_ws_init(&s_ws);

    const char* device_key = network_get_device_key();
    if (device_key != NULL) {
        if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
            strlcpy(s_device_key, device_key, sizeof(s_device_key));
            xSemaphoreGive(s_backend_mutex);
        } else {
            strlcpy(s_device_key, device_key, sizeof(s_device_key));
        }
    }

    esp_err_t config_err = backend_config_load(&s_config);
    if (config_err != ESP_OK) {
        ESP_LOGW(BACKEND_TAG, "No se pudo cargar configuracion previa: %s", esp_err_to_name(config_err));
        backend_config_set_defaults(&s_config);
    }
    
    // Aplicar configuración al sensor (validan y retornan bool)
    sensor_set_threshold(s_config.threshold);
    sensor_set_scale(s_config.scale);
    
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        s_previous_alert = sensor_get_alert();
        s_backend_initialized = true;
        xSemaphoreGive(s_backend_mutex);
    }

    ESP_LOGI(BACKEND_TAG, "Backend listo. intervalo=%lu ms escala=%.4f umbral=%.2f",
             (unsigned long) s_config.interval_ms,
             (double) s_config.scale,
             (double) s_config.threshold);
    return ESP_OK;
}

/**
 * @brief Inicia la tarea del backend
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado, ESP_FAIL si error creando tarea
 */
esp_err_t backend_start(void) {
    if (!s_backend_initialized) {
        ESP_LOGE(BACKEND_TAG, "Backend no inicializado");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_backend_running) {
        ESP_LOGW(BACKEND_TAG, "Backend ya en ejecución");
        return ESP_ERR_INVALID_STATE;
    }

    BaseType_t result = xTaskCreate(backend_task, "BackendTask", BACKEND_TASK_STACK, NULL,
                                    BACKEND_TASK_PRIORITY, &s_backend_task_handle);
    if (result == pdPASS) {
        s_backend_running = true;
        ESP_LOGI(BACKEND_TAG, "Tarea backend iniciada");
        return ESP_OK;
    }
    
    ESP_LOGE(BACKEND_TAG, "Error creando tarea backend");
    return ESP_FAIL;
}

/**
 * @brief Detiene la tarea del backend
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no corriendo
 */
esp_err_t backend_stop(void) {
    if (!s_backend_running || s_backend_task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    vTaskDelete(s_backend_task_handle);
    s_backend_task_handle = NULL;
    s_backend_running = false;
    
    // Cerrar WebSocket si está conectado
    if (backend_ws_is_connected(&s_ws)) {
        backend_ws_close(&s_ws);
    }
    
    ESP_LOGI(BACKEND_TAG, "Tarea backend detenida");
    return ESP_OK;
}

/**
 * @brief Libera recursos del backend
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t backend_deinit(void) {
    if (!s_backend_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    // Detener tarea si está corriendo
    if (s_backend_running) {
        backend_stop();
    }

    if (s_backend_mutex != NULL) {
        vSemaphoreDelete(s_backend_mutex);
        s_backend_mutex = NULL;
    }

    backend_ws_close(&s_ws);
    s_backend_initialized = false;
    s_credentials_invalid = false;
    s_reprovisioning = false;
    s_ws_reconnect_ms = WS_RECONNECT_INITIAL_MS;
    s_last_reading_ms = 0;
    s_previous_alert = false;
    memset(s_device_key, 0, sizeof(s_device_key));
    
    ESP_LOGI(BACKEND_TAG, "Backend desinicializado");
    return ESP_OK;
}

/**
 * @brief Actualiza la configuración del backend en runtime
 * 
 * @param config Nueva configuración
 * @return true si éxito, false si error (mutex timeout o no inicializado)
 */
bool backend_set_config(const backend_config_t* config) {
    if (config == NULL || !s_backend_initialized) {
        return false;
    }

    // Validar configuración
    if (config->interval_ms < 100) {  // Mínimo 100ms
        ESP_LOGE(BACKEND_TAG, "interval_ms muy bajo (min 100)");
        return false;
    }
    if (config->threshold < 0.0f) {
        ESP_LOGE(BACKEND_TAG, "threshold inválido");
        return false;
    }
    if (config->scale <= 0.0f) {
        ESP_LOGE(BACKEND_TAG, "scale inválido");
        return false;
    }

    if (!backend_update_config_locked(config)) {
        return false;
    }

    // Aplicar al sensor
    sensor_set_threshold(config->threshold);
    sensor_set_scale(config->scale);

    // Guardar en NVS
    esp_err_t err = backend_config_save(config);
    if (err != ESP_OK) {
        ESP_LOGW(BACKEND_TAG, "Error guardando config en NVS: %s", esp_err_to_name(err));
    }

    ESP_LOGI(BACKEND_TAG, "Config actualizada: intervalo=%lu ms escala=%.4f umbral=%.2f",
             (unsigned long) config->interval_ms,
             (double) config->scale,
             (double) config->threshold);
    return true;
}

/**
 * @brief Obtiene la configuración actual del backend
 * 
 * @param[out] config Puntero para recibir configuración
 * @return true si éxito, false si error
 */
bool backend_get_config(backend_config_t* config) {
    if (config == NULL || !s_backend_initialized) {
        return false;
    }
    backend_copy_config_locked(config);
    return true;
}

/**
 * @brief Solicita reprovisioning (limpia credenciales y reinicia provisión)
 * 
 * @return true si éxito, false si error
 */
bool backend_request_reprovisioning(void) {
    if (!s_backend_initialized) {
        return false;
    }
    
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        s_reprovisioning = true;
        xSemaphoreGive(s_backend_mutex);
        ESP_LOGI(BACKEND_TAG, "Reprovisioning solicitado");
        return true;
    }
    return false;
}

/**
 * @brief Verifica si el backend está conectado al WebSocket
 * 
 * @return true si conectado, false en caso contrario
 */
bool backend_is_connected(void) {
    return backend_ws_is_connected(&s_ws);
}

/**
 * @brief Verifica si las credenciales son inválidas
 * 
 * @return true si credenciales inválidas
 */
bool backend_credentials_invalid(void) {
    bool invalid = false;
    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        invalid = s_credentials_invalid;
        xSemaphoreGive(s_backend_mutex);
    }
    return invalid;
}