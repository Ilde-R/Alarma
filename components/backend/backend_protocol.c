#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "esp_log.h"
#include "sensor.h"
#include "backend_protocol.h"
#include "backend_ws.h"
#include "backend_config.h"

#define BACKEND_TAG "BACKEND_PROTOCOL"

// Constantes centralizadas
#define BACKEND_MSG_MAX 512
#define BACKEND_EVENT_MAX_LEN 64
#define BACKEND_VALUE_MAX_LEN 64

/**
 * @brief Extrae un valor string de JSON simple (clave: "valor")
 * 
 * Parser básico para JSON plano sin anidamiento. No maneja escapes complejos.
 * Para JSON complejo, usar cJSON.
 * 
 * @param json JSON string (null-terminated)
 * @param key Clave a buscar (sin comillas)
 * @param out Buffer de salida
 * @param out_len Tamaño del buffer de salida
 * @return true si encontrado y copiado, false en caso contrario
 */
static bool json_get_string(const char* json, const char* key, char* out, size_t out_len) {
    if (json == NULL || key == NULL || out == NULL || out_len == 0) {
        return false;
    }

    size_t key_len = strlen(key);
    const char* p = json;

    while ((p = strstr(p, "\"")) != NULL) {
        const char* key_start = p + 1;
        
        // Verificar que coincida la clave
        if (strncmp(key_start, key, key_len) != 0 || key_start[key_len] != '"') {
            p = key_start;
            continue;
        }

        const char* value = key_start + key_len + 1;  // Después de "key"
        
        // Saltar whitespace
        while (*value && isspace((unsigned char)*value)) value++;
        
        // Verificar dos puntos
        if (*value++ != ':') {
            p = key_start;
            continue;
        }
        
        // Saltar whitespace
        while (*value && isspace((unsigned char)*value)) value++;
        
        // Verificar comilla de apertura del valor string
        if (*value++ != '"') {
            p = key_start;
            continue;
        }

        // Copiar valor hasta comilla de cierre (manejar escapes básicos)
        size_t index = 0;
        while (*value && *value != '"') {
            if (*value == '\\' && value[1] != '\0') {
                value++;  // Saltar escape, copiar carácter siguiente
            }
            if (index + 1 < out_len) {
                out[index++] = *value;
            }
            value++;
        }

        if (*value == '"') {
            out[index] = '\0';
            return true;
        }
        return false;  // JSON truncado
    }
    return false;
}

/**
 * @brief Extrae un valor numérico de JSON como string (clave: 123.45)
 * 
 * Retorna puntero al inicio del número dentro del JSON original.
 * El caller debe copiar si necesita persistir el valor.
 * 
 * @param json JSON string
 * @param key Clave a buscar
 * @return Puntero al número en json, o NULL si no encontrado
 */
static const char* json_get_number_str(const char* json, const char* key) {
    if (json == NULL || key == NULL) {
        return NULL;
    }

    size_t key_len = strlen(key);
    const char* p = json;

    while ((p = strstr(p, "\"")) != NULL) {
        const char* key_start = p + 1;
        
        if (strncmp(key_start, key, key_len) != 0 || key_start[key_len] != '"') {
            p = key_start;
            continue;
        }

        const char* value = key_start + key_len + 1;
        
        while (*value && isspace((unsigned char)*value)) value++;
        
        if (*value++ != ':') {
            p = key_start;
            continue;
        }
        
        while (*value && isspace((unsigned char)*value)) value++;
        
        // Verificar que empiece con dígito, signo o punto
        if (*value && (isdigit((unsigned char)*value) || *value == '-' || *value == '+')) {
            return value;
        }
        
        p = key_start;
    }
    return NULL;
}

/**
 * @brief Convierte string a float con validación
 * 
 * @param str String a convertir
 * @param[out] out Puntero para resultado
 * @return true si conversión exitosa, false si error
 */
static bool parse_float(const char* str, float* out) {
    if (str == NULL || out == NULL) {
        return false;
    }
    
    char* end = NULL;
    float val = strtof(str, &end);
    
    // Verificar que se consumió algo y no hay caracteres inválidos
    if (end == str) {
        return false;
    }
    
    // Saltar whitespace final
    while (*end && isspace((unsigned char)*end)) end++;
    
    // Debe terminar en , } o fin de string
    if (*end && *end != ',' && *end != '}') {
        return false;
    }
    
    *out = val;
    return true;
}

/**
 * @brief Convierte string a unsigned long con validación
 * 
 * @param str String a convertir
 * @param[out] out Puntero para resultado
 * @param max_val Valor máximo permitido
 * @return true si conversión exitosa y en rango, false si error
 */
static bool parse_ulong(const char* str, unsigned long* out, unsigned long max_val) {
    if (str == NULL || out == NULL) {
        return false;
    }
    
    char* end = NULL;
    unsigned long val = strtoul(str, &end, 10);
    
    if (end == str) {
        return false;
    }
    
    while (*end && isspace((unsigned char)*end)) end++;
    
    if (*end && *end != ',' && *end != '}') {
        return false;
    }
    
    if (val == 0 || val > max_val) {
        return false;
    }
    
    *out = val;
    return true;
}

/**
 * @brief Envía lectura de presión por WebSocket
 * 
 * Formato: {"event":"pressure_reading","data":{"psi":X.XX,"ts":TIMESTAMP}}
 * 
 * @param ws Cliente WebSocket conectado
 * @param timestamp_ms Timestamp en milisegundos
 * @return true si enviado correctamente, false si error
 */
bool backend_protocol_send_pressure(backend_ws_t* ws, int64_t timestamp_ms) {
    if (ws == NULL || !backend_ws_is_connected(ws)) {
        return false;
    }

    float psi = sensor_get_pressure();
    char payload[BACKEND_MSG_MAX];
    
    int written = snprintf(payload, sizeof(payload),
                           "{\"event\":\"pressure_reading\",\"data\":{\"psi\":%.2f,\"ts\":%lld}}",
                           (double) psi, (long long) timestamp_ms);
    
    if (written < 0 || written >= (int)sizeof(payload)) {
        ESP_LOGE(BACKEND_TAG, "Error formateando payload (truncado)");
        return false;
    }
    
    ESP_LOGD(BACKEND_TAG, "Enviando pressure_reading: %.2f psi", (double) psi);
    
    return backend_ws_send_text(ws, payload);
}

/**
 * @brief Procesa mensaje recibido del servidor WebSocket
 * 
 * Eventos soportados:
 * - "update_threshold" / "current_threshold": actualiza threshold
 * - "device_config_update": actualiza interval_ms y/o scaleFactor
 * - "reading_ack": confirmación de lectura (log debug)
 * - "auth_error": marca credenciales como inválidas
 * 
 * NO llama a backend_ws_close ni backend_config_save directamente.
 * El caller (backend task) decide acciones basándose en flags de retorno.
 * 
 * @param ws Cliente WebSocket (para referencia, no se modifica)
 * @param message Mensaje JSON recibido
 * @param config Configuración a actualizar (thread-safe caller debe proteger)
 * @param[out] credentials_invalid Flag para marcar auth fallida
 * @param[out] config_changed Flag para indicar si config fue modificada
 * @return true si mensaje procesado (evento reconocido), false si ignorado/error
 */
bool backend_protocol_handle_message(backend_ws_t* ws, const char* message,
                                     backend_config_t* config,
                                     bool* credentials_invalid,
                                     bool* config_changed) {
    (void)ws;  // No usado directamente, caller maneja conexión
    
    if (message == NULL || config == NULL || credentials_invalid == NULL || config_changed == NULL) {
        return false;
    }

    char event[BACKEND_EVENT_MAX_LEN];
    if (!json_get_string(message, "event", event, sizeof(event))) {
        ESP_LOGW(BACKEND_TAG, "Mensaje sin evento válido");
        return false;
    }

    *config_changed = false;

    if (strcmp(event, "update_threshold") == 0 || strcmp(event, "current_threshold") == 0) {
        const char* value = json_get_number_str(message, "threshold");
        if (value != NULL) {
            float new_threshold;
            if (parse_float(value, &new_threshold)) {
                if (new_threshold >= 0.0f) {
                    config->threshold = new_threshold;
                    sensor_set_threshold(new_threshold);
                    *config_changed = true;
                    ESP_LOGI(BACKEND_TAG, "Nuevo umbral recibido: %.2f", (double) new_threshold);
                } else {
                    ESP_LOGW(BACKEND_TAG, "Threshold inválido (negativo): %.2f", (double) new_threshold);
                }
            } else {
                ESP_LOGW(BACKEND_TAG, "Error parseando threshold");
            }
        }
        return true;
        
    } else if (strcmp(event, "device_config_update") == 0) {
        bool any_change = false;
        
        const char* value = json_get_number_str(message, "saveIntervalSeconds");
        if (value != NULL) {
            unsigned long seconds;
            if (parse_ulong(value, &seconds, UINT32_MAX / 1000U)) {
                config->interval_ms = (uint32_t) seconds * 1000U;
                any_change = true;
                ESP_LOGI(BACKEND_TAG, "Nuevo intervalo recibido: %lu segundos", seconds);
            } else {
                ESP_LOGW(BACKEND_TAG, "Intervalo saveIntervalSeconds inválido");
            }
        }

        value = json_get_number_str(message, "scaleFactor");
        if (value != NULL) {
            float new_scale;
            if (parse_float(value, &new_scale)) {
                if (new_scale > 0.0f) {
                    config->scale = new_scale;
                    sensor_set_scale(new_scale);
                    any_change = true;
                    ESP_LOGI(BACKEND_TAG, "Nueva escala recibida: %.4f", (double) new_scale);
                } else {
                    ESP_LOGW(BACKEND_TAG, "Scale inválido (debe ser > 0): %.4f", (double) new_scale);
                }
            } else {
                ESP_LOGW(BACKEND_TAG, "Error parseando scaleFactor");
            }
        }
        
        *config_changed = any_change;
        return true;
        
    } else if (strcmp(event, "reading_ack") == 0) {
        ESP_LOGD(BACKEND_TAG, "Lectura confirmada por servidor");
        return true;
        
    } else if (strcmp(event, "auth_error") == 0) {
        *credentials_invalid = true;
        ESP_LOGW(BACKEND_TAG, "AUTH_ERROR: key revocada o inválida");
        return true;
    }

    ESP_LOGD(BACKEND_TAG, "Evento no manejado: %s", event);
    return false;
}