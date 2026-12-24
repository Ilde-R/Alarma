#ifndef BACKEND_WS_H
#define BACKEND_WS_H

#include <stdbool.h>
#include "esp_transport.h"
#include "esp_transport_ws.h"
#include "esp_err.h"

// Códigos de retorno de backend_ws_read_message
#define BACKEND_WS_READ_AUTH_CLOSE      (-13)  // Servidor cerró con código 4001 (auth inválida)
#define BACKEND_WS_READ_ERR_INVALID_ARG (-10)  // Argumentos inválidos
#define BACKEND_WS_READ_ERR_POLL_TIMEOUT (-11) // Poll timeout (sin datos)
#define BACKEND_WS_READ_ERR_POLL_ERROR  (-12)  // Error en poll
#define BACKEND_WS_READ_ERR_READ_FAILED (-14)  // Error en read
#define BACKEND_WS_READ_ERR_SERVER_CLOSE (-2)  // Servidor cerró conexión normalmente

typedef struct {
    esp_transport_handle_t ws;
    esp_transport_handle_t transport;
    volatile bool connected;
} backend_ws_t;

/**
 * @brief Inicializa la estructura del cliente WebSocket
 * @param client Puntero a estructura backend_ws_t
 */
void backend_ws_init(backend_ws_t* client);

/**
 * @brief Conecta al servidor WebSocket con autenticación
 * @param client Cliente WebSocket inicializado
 * @param host Hostname del servidor
 * @param port Puerto del servidor
 * @param device_key Clave de dispositivo para autenticación
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si args inválidos, 
 *         ESP_ERR_INVALID_STATE si auth fallida (HTTP 401/403), ESP_FAIL si error conexión
 */
esp_err_t backend_ws_connect(backend_ws_t* client, const char* host, int port, const char* device_key);

/**
 * @brief Cierra y libera recursos del cliente WebSocket
 * @param client Cliente WebSocket
 */
void backend_ws_close(backend_ws_t* client);

/**
 * @brief Verifica si el cliente WebSocket está conectado
 * @param client Cliente WebSocket
 * @return true si conectado, false en caso contrario
 */
bool backend_ws_is_connected(const backend_ws_t* client);

/**
 * @brief Envía un mensaje de texto por WebSocket
 * @param client Cliente WebSocket conectado
 * @param payload Mensaje a enviar (null-terminated)
 * @return true si éxito, false si error
 */
bool backend_ws_send_text(backend_ws_t* client, const char* payload);

/**
 * @brief Lee un mensaje del WebSocket
 * @param client Cliente WebSocket conectado
 * @param buffer Buffer de recepción
 * @param buffer_size Tamaño del buffer (>= 2)
 * @return >0: longitud mensaje TEXT, 0: sin datos/PING manejado,
 *         BACKEND_WS_READ_AUTH_CLOSE: cierre por auth (código 4001),
 *         BACKEND_WS_READ_ERR_SERVER_CLOSE: cierre servidor normal,
 *         <0: otros errores (ver constantes BACKEND_WS_READ_ERR_*)
 */
int backend_ws_read_message(backend_ws_t* client, char* buffer, int buffer_size);

#endif
