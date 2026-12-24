#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include "esp_log.h"
#include "esp_system.h"
#include "network.h"
#include "sensor.h"
#include "backend_protocol.h"
#include "backend_ws.h"
#include "backend_config.h"

#ifndef APP_FW_VERSION
#define APP_FW_VERSION "1.1.0"
#endif

#define BACKEND_TAG "BACKEND_PROTOCOL"

// Constantes centralizadas
#define BACKEND_MSG_MAX 512
#define BACKEND_EVENT_MAX_LEN 64
#define BACKEND_MAX_INTERVAL_SEC 86400UL  // 24 horas

/**
 * @brief Avanza sobre un string JSON (desde la comilla de apertura) respetando escapes
 */
static const char* json_skip_string(const char* p) {
    if (p == NULL || *p != '"') {
        return NULL;
    }
    p++;
    while (*p != '\0') {
        if (*p == '\\') {
            p++;
            if (*p == '\0') {
                return NULL;
            }
        } else if (*p == '"') {
            return p + 1;
        }
        p++;
    }
    return NULL;
}

/**
 * @brief Busca el valor asociado a una clave JSON sin confundir valores string con claves
 *
 * Soporta objetos planos y anidados (ej. {"event":"...","data":{"threshold":1.2}}).
 *
 * @return Puntero al inicio del valor tras ':', o NULL si no se encuentra
 */
static const char* json_find_value(const char* json, const char* key) {
    if (json == NULL || key == NULL) {
        return NULL;
    }

    size_t key_len = strlen(key);
    const char* p = json;

    while (*p != '\0') {
        if (*p != '"') {
            p++;
            continue;
        }

        const char* str_start = p + 1;
        const char* after_str = json_skip_string(p);
        if (after_str == NULL) {
            return NULL;  // JSON truncado
        }

        size_t str_len = (size_t)((after_str - 1) - str_start);
        const char* q = after_str;
        while (*q && isspace((unsigned char)*q)) q++;

        if (*q == ':') {
            q++;
            while (*q && isspace((unsigned char)*q)) q++;
            if (str_len == key_len && strncmp(str_start, key, key_len) == 0) {
                return q;
            }
            p = q;
        } else {
            // Era un valor string, saltarlo completo
            p = after_str;
        }
    }

    return NULL;
}

/**
 * @brief Extrae un valor string de JSON sin truncar silenciosamente
 */
static bool json_get_string(const char* json, const char* key, char* out, size_t out_len) {
    if (json == NULL || key == NULL || out == NULL || out_len == 0) {
        return false;
    }

    const char* value = json_find_value(json, key);
    if (value == NULL || *value != '"') {
        return false;
    }
    value++;

    size_t index = 0;
    while (*value != '\0' && *value != '"') {
        char c;
        if (*value == '\\') {
            value++;
            if (*value == '\0') {
                return false;
            }
            switch (*value) {
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                default: c = *value; break;
            }
        } else {
            c = *value;
        }

        if (index + 1 >= out_len) {
            return false;  // No truncar silenciosamente
        }
        out[index++] = c;
        value++;
    }

    if (*value != '"') {
        return false;  // JSON truncado
    }
    out[index] = '\0';
    return true;
}

/**
 * @brief Extrae un valor numérico de JSON como puntero al número dentro del JSON original
 */
static const char* json_get_number_str(const char* json, const char* key) {
    const char* value = json_find_value(json, key);
    if (value != NULL && (isdigit((unsigned char)*value) || *value == '-' || *value == '+')) {
        return value;
    }
    return NULL;
}

static bool is_json_value_delimiter(char c) {
    return c == '\0' || c == ',' || c == '}' || c == ']';
}

/**
 * @brief Convierte string a float con validación de finitud y delimitadores
 */
static bool parse_float(const char* str, float* out) {
    if (str == NULL || out == NULL) {
        return false;
    }

    errno = 0;
    char* end = NULL;
    float val = strtof(str, &end);

    if (end == str || errno == ERANGE || isnan(val) || isinf(val)) {
        return false;
    }

    while (*end && isspace((unsigned char)*end)) end++;
    if (!is_json_value_delimiter(*end)) {
        return false;
    }

    *out = val;
    return true;
}

/**
 * @brief Convierte string a unsigned long rechazando negativos y overflow
 */
static bool parse_ulong(const char* str, unsigned long* out, unsigned long max_val) {
    if (str == NULL || out == NULL) {
        return false;
    }

    while (*str && isspace((unsigned char)*str)) str++;
    if (!isdigit((unsigned char)*str)) {
        return false;  // Rechazar negativos y signos inválidos
    }

    errno = 0;
    char* end = NULL;
    unsigned long val = strtoul(str, &end, 10);

    if (end == str || errno == ERANGE) {
        return false;
    }

    while (*end && isspace((unsigned char)*end)) end++;
    if (!is_json_value_delimiter(*end)) {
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
    if (isnan(psi) || isinf(psi)) {
        ESP_LOGE(BACKEND_TAG, "Presión inválida (NaN/Inf), omitiendo envío");
        return false;
    }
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
 * @brief Envía telemetría del dispositivo por WebSocket
 *
 * Formato:
 * {"event":"device_info","data":{"firmwareVersion":"X.Y.Z","wifiRssi":-62,"uptimeMs":123456,"freeHeap":185000}}
 */
bool backend_protocol_send_device_info(backend_ws_t* ws, int64_t uptime_ms) {
    if (ws == NULL || !backend_ws_is_connected(ws)) {
        return false;
    }

    int rssi = 0;
    if (network_get_rssi(&rssi) != ESP_OK) {
        rssi = 0;
    }
    uint32_t free_heap = esp_get_free_heap_size();

    char payload[BACKEND_MSG_MAX];
    int written = snprintf(payload, sizeof(payload),
                           "{\"event\":\"device_info\",\"data\":"
                           "{\"firmwareVersion\":\"%s\",\"wifiRssi\":%d,"
                           "\"uptimeMs\":%lld,\"freeHeap\":%lu}}",
                           APP_FW_VERSION, rssi, (long long)uptime_ms, (unsigned long)free_heap);

    if (written < 0 || written >= (int)sizeof(payload)) {
        ESP_LOGE(BACKEND_TAG, "Error formateando device_info (truncado)");
        return false;
    }

    ESP_LOGI(BACKEND_TAG, "Enviando device_info: fw=%s rssi=%d dBm uptime=%lld ms heap=%lu B",
             APP_FW_VERSION, rssi, (long long)uptime_ms, (unsigned long)free_heap);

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
                if (new_threshold >= SENSOR_MIN_THRESHOLD_PSI && new_threshold <= SENSOR_MAX_THRESHOLD_PSI) {
                    config->threshold = new_threshold;
                    *config_changed = true;
                    ESP_LOGI(BACKEND_TAG, "Nuevo umbral recibido: %.2f PSI", (double)new_threshold);
                } else {
                    ESP_LOGW(BACKEND_TAG, "Threshold fuera de rango (%.2f-%.2f): %.2f",
                             (double)SENSOR_MIN_THRESHOLD_PSI, (double)SENSOR_MAX_THRESHOLD_PSI,
                             (double)new_threshold);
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
            if (parse_ulong(value, &seconds, BACKEND_MAX_INTERVAL_SEC)) {
                config->interval_ms = (uint32_t)seconds * 1000U;
                any_change = true;
                ESP_LOGI(BACKEND_TAG, "Nuevo intervalo recibido: %lu segundos", seconds);
            } else {
                ESP_LOGW(BACKEND_TAG, "Intervalo saveIntervalSeconds inválido (rango 1-%lu)",
                         BACKEND_MAX_INTERVAL_SEC);
            }
        }

        value = json_get_number_str(message, "scaleFactor");
        if (value != NULL) {
            float new_scale;
            if (parse_float(value, &new_scale)) {
                if (new_scale >= SENSOR_MIN_SCALE && new_scale <= SENSOR_MAX_SCALE) {
                    config->scale = new_scale;
                    any_change = true;
                    ESP_LOGI(BACKEND_TAG, "Nueva escala recibida: %.4f", (double)new_scale);
                } else {
                    ESP_LOGW(BACKEND_TAG, "Scale fuera de rango (%.2f-%.2f): %.4f",
                             (double)SENSOR_MIN_SCALE, (double)SENSOR_MAX_SCALE,
                             (double)new_scale);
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