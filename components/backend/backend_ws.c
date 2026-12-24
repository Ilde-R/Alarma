#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "backend_ws.h"
#include "esp_system.h"
#include "network.h"

#ifndef BACKEND_USE_TLS
#define BACKEND_USE_TLS 0
#endif

#ifndef APP_FW_VERSION
#define APP_FW_VERSION "1.1.0"
#endif

#if BACKEND_USE_TLS
#include "esp_transport_ssl.h"
#endif

#define BACKEND_TAG "BACKEND_WS"

// Constantes centralizadas
#define BACKEND_CONNECT_TIMEOUT_MS 10000
#define BACKEND_POLL_TIMEOUT_MS 50
#define BACKEND_READ_TIMEOUT_MS 5000
#define BACKEND_SEND_TIMEOUT_MS 3000
#define BACKEND_MAX_PAYLOAD_LEN 65535
#define BACKEND_MAX_PATH_LEN 256
#define BACKEND_MAX_HEADERS_LEN 256
#define BACKEND_CHUNK_SIZE 128
#define BACKEND_WS_CLOSE_CODE_AUTH 4001

static bool is_valid_device_key(const char* key) {
    if (key == NULL || key[0] == '\0') {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)key; *p != '\0'; p++) {
        if (*p <= 0x20 || *p >= 0x7F) {
            return false;
        }
    }
    return true;
}

static bool url_encode_query_value(const char* src, char* dst, size_t dst_size) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (const unsigned char* p = (const unsigned char*)src; *p != '\0'; p++) {
        bool unreserved = isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~';
        if (unreserved) {
            if (j + 1 >= dst_size) {
                return false;
            }
            dst[j++] = (char)*p;
        } else {
            if (j + 3 >= dst_size) {
                return false;
            }
            dst[j++] = '%';
            dst[j++] = hex[(*p >> 4) & 0x0F];
            dst[j++] = hex[*p & 0x0F];
        }
    }
    dst[j] = '\0';
    return true;
}

static bool write_all(esp_transport_handle_t transport, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int written = esp_transport_write(transport, (const char*)(data + sent),
                                          (int)(len - sent), BACKEND_SEND_TIMEOUT_MS);
        if (written <= 0) {
            return false;
        }
        sent += (size_t)written;
    }
    return true;
}

/**
 * @brief Envía un frame WebSocket con máscara y longitud explícita
 *
 * @param client Cliente WebSocket inicializado y conectado
 * @param opcode Código de operación (TEXT, PONG, etc.)
 * @param payload Bytes del payload (puede ser NULL si length == 0)
 * @param length Longitud del payload en bytes
 * @return true si éxito, false si error
 */
static bool send_frame(backend_ws_t* client, uint8_t opcode, const uint8_t* payload, size_t length) {
    if (client == NULL || client->ws == NULL || client->transport == NULL || !client->connected) {
        return false;
    }

    if (length > 0 && payload == NULL) {
        return false;
    }

    if (length > BACKEND_MAX_PAYLOAD_LEN) {
        ESP_LOGE(BACKEND_TAG, "Payload WS demasiado largo (%u bytes, max %d)",
                 (unsigned)length, BACKEND_MAX_PAYLOAD_LEN);
        return false;
    }

    uint8_t frame[8];
    size_t header_length = 0;
    frame[header_length++] = 0x80 | opcode;  // FIN bit + opcode

    if (length <= 125) {
        frame[header_length++] = 0x80 | (uint8_t)length;  // MASK bit + length
    } else {
        frame[header_length++] = 0x80 | 126;  // MASK bit + extended length marker
        frame[header_length++] = (uint8_t)(length >> 8);
        frame[header_length++] = (uint8_t)length;
    }

    // Generar máscara aleatoria (requerido para cliente WebSocket)
    uint32_t mask = esp_random();
    uint8_t mask_bytes[4] = {
        (uint8_t)(mask >> 24),
        (uint8_t)(mask >> 16),
        (uint8_t)(mask >> 8),
        (uint8_t)mask,
    };

    frame[header_length++] = mask_bytes[0];
    frame[header_length++] = mask_bytes[1];
    frame[header_length++] = mask_bytes[2];
    frame[header_length++] = mask_bytes[3];

    if (!write_all(client->transport, frame, header_length)) {
        ESP_LOGW(BACKEND_TAG, "Error enviando header WS");
        client->connected = false;
        return false;
    }

    if (length == 0) {
        return true;
    }

    size_t offset = 0;
    uint8_t chunk[BACKEND_CHUNK_SIZE];

    while (offset < length) {
        size_t count = length - offset;
        if (count > sizeof(chunk)) {
            count = sizeof(chunk);
        }
        for (size_t i = 0; i < count; i++) {
            chunk[i] = payload[offset + i] ^ mask_bytes[(offset + i) % 4];
        }
        if (!write_all(client->transport, chunk, count)) {
            ESP_LOGW(BACKEND_TAG, "Error enviando chunk WS (offset=%u)", (unsigned)offset);
            client->connected = false;
            return false;
        }
        offset += count;
    }
    return true;
}

/**
 * @brief Inicializa la estructura del cliente WebSocket
 * 
 * Pone a cero toda la estructura para estado limpio.
 * 
 * @param client Puntero a estructura backend_ws_t
 */
void backend_ws_init(backend_ws_t* client) {
    if (client != NULL) {
        memset(client, 0, sizeof(*client));
    }
}

/**
 * @brief Cierra y libera recursos del cliente WebSocket
 * 
 * Idempotente: seguro llamar múltiples veces.
 * 
 * @param client Puntero a estructura backend_ws_t
 */
void backend_ws_close(backend_ws_t* client) {
    if (client == NULL) {
        return;
    }
    
    // Marcar como desconectado primero
    client->connected = false;
    
    if (client->ws != NULL) {
        esp_transport_close(client->ws);
        esp_transport_destroy(client->ws);
        client->ws = NULL;
    }
    if (client->transport != NULL) {
        esp_transport_destroy(client->transport);
        client->transport = NULL;
    }
}

/**
 * @brief Conecta al servidor WebSocket con autenticación por device_key
 * 
 * Realiza handshake WebSocket con headers de autenticación.
 * En caso de error 401/403, limpia credenciales y reinicia el dispositivo.
 * 
 * @param client Cliente WebSocket inicializado
 * @param host Hostname del servidor
 * @param port Puerto del servidor
 * @param device_key Clave de dispositivo para autenticación
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si args inválidos, ESP_FAIL si falla conexión
 */
esp_err_t backend_ws_connect(backend_ws_t* client, const char* host, int port, const char* device_key) {
    if (client == NULL || host == NULL || device_key == NULL || device_key[0] == '\0') {
        ESP_LOGE(BACKEND_TAG, "Argumentos inválidos en connect");
        return ESP_ERR_INVALID_ARG;
    }

    // Validar longitud y caracteres seguros de device_key (previene inyección HTTP/CRLF)
    if (strlen(device_key) >= NETWORK_DEVICE_KEY_MAX_LEN || !is_valid_device_key(device_key)) {
        ESP_LOGE(BACKEND_TAG, "device_key inválido o demasiado largo");
        return ESP_ERR_INVALID_ARG;
    }

    // Limpiar estado previo
    backend_ws_close(client);

#if BACKEND_USE_TLS
    client->transport = esp_transport_ssl_init();
    if (client->transport == NULL) {
        ESP_LOGE(BACKEND_TAG, "Error inicializando transporte SSL");
        return ESP_FAIL;
    }
    esp_transport_ssl_crt_bundle_attach(client->transport, esp_crt_bundle_attach);
#else
    client->transport = esp_transport_tcp_init();
    if (client->transport == NULL) {
        ESP_LOGE(BACKEND_TAG, "Error inicializando transporte TCP");
        return ESP_FAIL;
    }
#endif

    client->ws = esp_transport_ws_init(client->transport);
    if (client->ws == NULL) {
        ESP_LOGE(BACKEND_TAG, "Error inicializando WebSocket");
        backend_ws_close(client);
        return ESP_FAIL;
    }

    // Configurar path con device_key codificado para URL
    char encoded_key[NETWORK_DEVICE_KEY_MAX_LEN * 3];
    if (!url_encode_query_value(device_key, encoded_key, sizeof(encoded_key))) {
        ESP_LOGE(BACKEND_TAG, "Error codificando device_key en query");
        backend_ws_close(client);
        return ESP_FAIL;
    }
    char path[BACKEND_MAX_PATH_LEN];
    int path_len = snprintf(path, sizeof(path), "/?key=%s", encoded_key);
    if (path_len < 0 || path_len >= (int)sizeof(path)) {
        ESP_LOGE(BACKEND_TAG, "Path demasiado largo");
        backend_ws_close(client);
        return ESP_FAIL;
    }
    esp_transport_ws_set_path(client->ws, path);
    
    // Configurar WebSocket
    esp_transport_ws_config_t ws_config = {
        .propagate_control_frames = true,
    };
    esp_transport_ws_set_config(client->ws, &ws_config);

#if BACKEND_USE_TLS
    const char* origin_scheme = "https";
#else
    const char* origin_scheme = "http";
#endif

    // Configurar headers de autenticación
    char headers[BACKEND_MAX_HEADERS_LEN];
    int headers_len = snprintf(headers, sizeof(headers), "key: %s\r\nOrigin: %s://%s\r\n",
                               device_key, origin_scheme, host);
    if (headers_len < 0 || headers_len >= (int)sizeof(headers)) {
        ESP_LOGE(BACKEND_TAG, "Headers demasiado largos");
        backend_ws_close(client);
        return ESP_FAIL;
    }
    esp_transport_ws_set_headers(client->ws, headers);
    esp_transport_ws_set_user_agent(client->ws, "Alarma/" APP_FW_VERSION);

    // Conectar y verificar status HTTP del handshake ANTES de cerrar el transporte
    // (esp_transport_connect retorna -1 cuando el servidor rechaza con HTTP 401/403)
    int connect_res = esp_transport_connect(client->ws, host, port, BACKEND_CONNECT_TIMEOUT_MS);
    int http_status = esp_transport_ws_get_upgrade_request_status(client->ws);

    if (connect_res != 0 || http_status != 101) {
        if (http_status == 401 || http_status == 403) {
            ESP_LOGE(BACKEND_TAG, "Credenciales inválidas (HTTP %d). Notificando a caller...", http_status);
            backend_ws_close(client);
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGW(BACKEND_TAG, "Error conectando WS a %s:%d (res=%d, HTTP=%d)",
                 host, port, connect_res, http_status);
        backend_ws_close(client);
        return ESP_FAIL;
    }

    client->connected = true;
    ESP_LOGI(BACKEND_TAG, "WebSocket conectado a %s:%d", host, port);
    return ESP_OK;
}

/**
 * @brief Verifica si el cliente WebSocket está conectado
 * 
 * @param client Cliente WebSocket
 * @return true si conectado, false en caso contrario
 */
bool backend_ws_is_connected(const backend_ws_t* client) {
    return client != NULL && client->connected;
}

/**
 * @brief Envía un mensaje de texto por WebSocket
 * 
 * @param client Cliente WebSocket conectado
 * @param payload Mensaje a enviar (debe ser null-terminated)
 * @return true si éxito, false si error
 */
bool backend_ws_send_text(backend_ws_t* client, const char* payload) {
    if (payload == NULL) {
        return false;
    }
    return send_frame(client, WS_TRANSPORT_OPCODES_TEXT, (const uint8_t*)payload, strlen(payload));
}

/**
 * @brief Lee un mensaje del WebSocket
 * 
 * Maneja PING/PONG automáticamente, detecta EOF limpio y códigos de cierre.
 * 
 * @param client Cliente WebSocket conectado
 * @param buffer Buffer de recepción
 * @param buffer_size Tamaño del buffer (debe ser >= 2)
 * @return >0: longitud del mensaje TEXT, 0: sin datos/PING manejado, 
 *         BACKEND_WS_READ_AUTH_CLOSE: cierre por auth (código 4001),
 *         BACKEND_WS_READ_ERR_SERVER_CLOSE: cierre servidor normal / EOF,
 *         <0: otros errores (ver constantes BACKEND_WS_READ_ERR_*)
 */
int backend_ws_read_message(backend_ws_t* client, char* buffer, int buffer_size) {
    if (client == NULL || buffer == NULL || buffer_size < 2 || !client->connected) {
        return BACKEND_WS_READ_ERR_INVALID_ARG;
    }
    
    // Poll para datos disponibles
    int poll = esp_transport_poll_read(client->ws, BACKEND_POLL_TIMEOUT_MS);
    if (poll == 0) {
        return 0;  // Timeout, sin datos
    }
    if (poll < 0) {
        ESP_LOGW(BACKEND_TAG, "Error en poll_read: %d", poll);
        return BACKEND_WS_READ_ERR_POLL_ERROR;
    }
    
    // Leer datos
    int length = esp_transport_read(client->ws, buffer, buffer_size - 1, BACKEND_READ_TIMEOUT_MS);
    
    if (length < 0) {
        ESP_LOGW(BACKEND_TAG, "Error en read: %d", length);
        return BACKEND_WS_READ_ERR_READ_FAILED;
    }

    // Verificar opcode
    ws_transport_opcodes_t opcode = esp_transport_ws_get_read_opcode(client->ws);
    int total_payload_len = esp_transport_ws_get_read_payload_len(client->ws);

    // Drenar bytes excedentes si el frame es mayor que buffer_size - 1 para no desincronizar el stream
    if (total_payload_len > length) {
        int remaining = total_payload_len - length;
        char discard[64];
        ESP_LOGW(BACKEND_TAG, "Frame WS excede buffer (%d > %d), descartando",
                 total_payload_len, buffer_size - 1);
        while (remaining > 0) {
            int to_read = remaining > (int)sizeof(discard) ? (int)sizeof(discard) : remaining;
            int drained = esp_transport_read(client->ws, discard, to_read, BACKEND_READ_TIMEOUT_MS);
            if (drained <= 0) {
                return BACKEND_WS_READ_ERR_READ_FAILED;
            }
            remaining -= drained;
        }
        return 0;
    }

    // Null-terminate
    buffer[length] = '\0';

    if (opcode == WS_TRANSPORT_OPCODES_PING) {
        // Responder PONG con el payload exacto (soporta bytes binarios)
        if (!send_frame(client, WS_TRANSPORT_OPCODES_PONG,
                        length > 0 ? (const uint8_t*)buffer : NULL, (size_t)length)) {
            return BACKEND_WS_READ_ERR_READ_FAILED;
        }
        return 0;
    }

    if (opcode == WS_TRANSPORT_OPCODES_PONG) {
        return 0;
    }

    if (opcode == WS_TRANSPORT_OPCODES_CLOSE) {
        if (length >= 2) {
            uint16_t close_code = ((uint16_t)(uint8_t)buffer[0] << 8) |
                                  (uint8_t)buffer[1];
            if (close_code == BACKEND_WS_CLOSE_CODE_AUTH) {
                ESP_LOGW(BACKEND_TAG, "Cierre por auth inválida (código 4001)");
                return BACKEND_WS_READ_AUTH_CLOSE;
            }
            ESP_LOGW(BACKEND_TAG, "Servidor cerró conexión (código: %u)", (unsigned)close_code);
        } else {
            ESP_LOGW(BACKEND_TAG, "Servidor cerró conexión sin código");
        }
        return BACKEND_WS_READ_ERR_SERVER_CLOSE;
    }

    // Si poll indicó datos pero read devolvió 0 sin frame de control válido, es EOF TCP
    if (length == 0) {
        ESP_LOGW(BACKEND_TAG, "Conexión WS cerrada por el peer (EOF)");
        return BACKEND_WS_READ_ERR_SERVER_CLOSE;
    }

    // Solo retornar longitud para frames TEXT
    return (opcode == WS_TRANSPORT_OPCODES_TEXT) ? length : 0;
}