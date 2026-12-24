#include <math.h>
#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "network.h"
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
#define BACKEND_STOP_TIMEOUT_MS 6000
#define BACKEND_MIN_INTERVAL_MS 100U
#define BACKEND_MAX_INTERVAL_MS 86400000U
#define BACKEND_LIVE_SEND_INTERVAL_MS 1000LL      // Envío en tiempo real por WS (1 s)
#define BACKEND_DEVICE_INFO_INTERVAL_MS 300000LL  // 5 minutos

#ifndef BACKEND_HOST
#define BACKEND_HOST "api-biogestion.nhowt.com"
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
static volatile bool s_backend_running = false;
static volatile bool s_stop_requested = false;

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
    int64_t last_device_info_ms = now;
    bool send_initial_reading = false;
    bool send_initial_device_info = false;

    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
        s_last_reading_ms = now;
        xSemaphoreGive(s_backend_mutex);
    }

    while (!s_stop_requested) {
        // Verificar credenciales inválidas o solicitud de reprovisionamiento
        bool cred_invalid = false;
        bool reprovisioning = false;
        if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
            cred_invalid = s_credentials_invalid;
            reprovisioning = s_reprovisioning;
            xSemaphoreGive(s_backend_mutex);
        }

        if (cred_invalid || reprovisioning) {
            ESP_LOGW(BACKEND_TAG, "%s - Limpiando credenciales y reiniciando en modo provisión...",
                     cred_invalid ? "KEY INVALIDA" : "REPROVISIONING SOLICITADO");
            backend_ws_close(&s_ws);
            network_clear_credentials();
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }

        // Verificar conectividad de red (cerrar WS si WiFi se cayó)
        if (!network_is_connected()) {
            if (backend_ws_is_connected(&s_ws)) {
                ESP_LOGW(BACKEND_TAG, "WiFi desconectado. Cerrando sesión WebSocket...");
                backend_ws_close(&s_ws);
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    s_ws_reconnect_ms = WS_RECONNECT_INITIAL_MS;
                    xSemaphoreGive(s_backend_mutex);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(500));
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

            esp_err_t conn_err = backend_ws_connect(&s_ws, BACKEND_HOST, BACKEND_PORT, device_key_copy);
            if (conn_err == ESP_ERR_INVALID_STATE) {
                ESP_LOGW(BACKEND_TAG, "Autenticación rechazada por servidor (HTTP 401/403).");
                if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                    s_credentials_invalid = true;
                    xSemaphoreGive(s_backend_mutex);
                }
                continue;
            }
            if (conn_err != ESP_OK) {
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
                // Dormir en pasos cortos para responder rápido a backend_stop()
                unsigned long slept = 0;
                while (!s_stop_requested && slept < reconnect_ms) {
                    unsigned long step = (reconnect_ms - slept > 200) ? 200 : (reconnect_ms - slept);
                    vTaskDelay(pdMS_TO_TICKS(step));
                    slept += step;
                }
                continue;
            }

            ESP_LOGI(BACKEND_TAG, "WebSocket conectado exitosamente a NestJS");
            send_initial_device_info = true;
            send_initial_reading = true;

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

            if (length == BACKEND_WS_READ_ERR_SERVER_CLOSE) {
                ESP_LOGW(BACKEND_TAG, "Servidor NestJS cerro WS (Mantenimiento/Reinicio/EOF). Reconectando...");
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

                bool cred_invalid_local = false;
                bool config_changed = false;
                backend_protocol_handle_message(&s_ws, buffer, &config_copy, &cred_invalid_local, &config_changed);

                if (config_changed) {
                    bool thresh_ok = sensor_set_threshold(config_copy.threshold);
                    bool scale_ok = sensor_set_scale(config_copy.scale);
                    if (thresh_ok && scale_ok) {
                        if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                            s_config = config_copy;
                            xSemaphoreGive(s_backend_mutex);
                        }
                        esp_err_t save_err = backend_config_save(&config_copy);
                        if (save_err != ESP_OK) {
                            ESP_LOGW(BACKEND_TAG, "Error persistiendo config WS en NVS: %s",
                                     esp_err_to_name(save_err));
                        }
                    } else {
                        ESP_LOGW(BACKEND_TAG, "Config WS rechazada por sensor (thresh_ok=%d scale_ok=%d)",
                                 thresh_ok, scale_ok);
                    }
                }

                if (cred_invalid_local) {
                    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                        s_credentials_invalid = true;
                        xSemaphoreGive(s_backend_mutex);
                    }
                    backend_ws_close(&s_ws);
                    continue;
                }

                if (!backend_ws_is_connected(&s_ws)) {
                    continue;
                }
            }

            now = esp_timer_get_time() / 1000;

            // Enviar telemetría device_info al conectar y cada 5 minutos
            if (send_initial_device_info || (now - last_device_info_ms >= BACKEND_DEVICE_INFO_INTERVAL_MS)) {
                if (backend_protocol_send_device_info(&s_ws, now)) {
                    send_initial_device_info = false;
                    last_device_info_ms = now;
                } else {
                    ESP_LOGW(BACKEND_TAG, "Error enviando device_info por WS. Cerrando para reconectar...");
                    backend_ws_close(&s_ws);
                    continue;
                }
            }

            bool alert = sensor_get_alert();

            bool should_send = send_initial_reading;
            if (!should_send && xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                bool alert_changed = (alert != s_previous_alert);
                should_send = (now - s_last_reading_ms >= BACKEND_LIVE_SEND_INTERVAL_MS) || alert_changed;
                xSemaphoreGive(s_backend_mutex);
            }

            if (should_send) {
                if (backend_protocol_send_pressure(&s_ws, now)) {
                    send_initial_reading = false;
                    if (xSemaphoreTake(s_backend_mutex, pdMS_TO_TICKS(BACKEND_MUTEX_TIMEOUT_MS)) == pdTRUE) {
                        s_previous_alert = alert;
                        s_last_reading_ms = now;
                        xSemaphoreGive(s_backend_mutex);
                    }
                } else {
                    ESP_LOGW(BACKEND_TAG, "Error enviando lectura por WS. Cerrando para reconectar...");
                    backend_ws_close(&s_ws);
                    continue;
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(BACKEND_LOOP_DELAY_MS));
    }

    backend_ws_close(&s_ws);
    s_backend_running = false;
    s_backend_task_handle = NULL;
    vTaskDelete(NULL);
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
    network_copy_device_key(s_device_key, sizeof(s_device_key));

    esp_err_t config_err = backend_config_load(&s_config);
    if (config_err != ESP_OK) {
        ESP_LOGW(BACKEND_TAG, "No se pudo cargar configuracion previa: %s", esp_err_to_name(config_err));
        backend_config_set_defaults(&s_config);
    }

    // Aplicar configuración al sensor (validan y retornan bool)
    sensor_set_threshold(s_config.threshold);
    sensor_set_scale(s_config.scale);

    s_previous_alert = sensor_get_alert();
    s_backend_initialized = true;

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

    s_stop_requested = false;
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
 * @brief Detiene la tarea del backend de forma cooperativa y segura
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no corriendo, ESP_ERR_TIMEOUT si no finalizó a tiempo
 */
esp_err_t backend_stop(void) {
    if (!s_backend_running || s_backend_task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    s_stop_requested = true;
    int waited_ms = 0;
    while (s_backend_task_handle != NULL && waited_ms < BACKEND_STOP_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited_ms += 20;
    }

    if (s_backend_task_handle != NULL) {
        ESP_LOGW(BACKEND_TAG, "Timeout esperando cierre cooperativo de BackendTask");
        return ESP_ERR_TIMEOUT;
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

    // Validar configuración con los mismos rangos que sensor y backend_config
    if (config->interval_ms < BACKEND_MIN_INTERVAL_MS || config->interval_ms > BACKEND_MAX_INTERVAL_MS) {
        ESP_LOGE(BACKEND_TAG, "interval_ms fuera de rango (%u-%u)",
                 BACKEND_MIN_INTERVAL_MS, BACKEND_MAX_INTERVAL_MS);
        return false;
    }
    if (isnan(config->threshold) || isinf(config->threshold) ||
        config->threshold < SENSOR_MIN_THRESHOLD_PSI || config->threshold > SENSOR_MAX_THRESHOLD_PSI) {
        ESP_LOGE(BACKEND_TAG, "threshold fuera de rango (%.2f-%.2f)",
                 (double)SENSOR_MIN_THRESHOLD_PSI, (double)SENSOR_MAX_THRESHOLD_PSI);
        return false;
    }
    if (isnan(config->scale) || isinf(config->scale) ||
        config->scale < SENSOR_MIN_SCALE || config->scale > SENSOR_MAX_SCALE) {
        ESP_LOGE(BACKEND_TAG, "scale fuera de rango (%.2f-%.2f)",
                 (double)SENSOR_MIN_SCALE, (double)SENSOR_MAX_SCALE);
        return false;
    }

    if (!sensor_set_threshold(config->threshold) || !sensor_set_scale(config->scale)) {
        ESP_LOGE(BACKEND_TAG, "El sensor rechazó la configuración");
        return false;
    }

    if (!backend_update_config_locked(config)) {
        return false;
    }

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