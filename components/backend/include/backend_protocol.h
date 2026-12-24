#ifndef BACKEND_PROTOCOL_H
#define BACKEND_PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>
#include "backend_config.h"
#include "backend_ws.h"

/**
 * @brief Envía lectura de presión por WebSocket
 * @param ws Cliente WebSocket conectado
 * @param timestamp_ms Timestamp en milisegundos
 * @return true si enviado correctamente, false si error
 */
bool backend_protocol_send_pressure(backend_ws_t* ws, int64_t timestamp_ms);

/**
 * @brief Envía telemetría del dispositivo (firmwareVersion, wifiRssi, uptimeMs, freeHeap)
 * @param ws Cliente WebSocket conectado
 * @param uptime_ms Tiempo encendido en milisegundos
 * @return true si enviado correctamente, false si error
 */
bool backend_protocol_send_device_info(backend_ws_t* ws, int64_t uptime_ms);

/**
 * @brief Procesa mensaje recibido del servidor WebSocket
 * 
 * Eventos soportados:
 * - "update_threshold" / "current_threshold": actualiza threshold
 * - "device_config_update": actualiza interval_ms y/o scaleFactor
 * - "reading_ack": confirmación de lectura
 * - "auth_error": marca credenciales como inválidas
 * 
 * @param ws Cliente WebSocket (referencia)
 * @param message Mensaje JSON recibido
 * @param config Configuración a actualizar (caller debe proteger con mutex)
 * @param[out] credentials_invalid Flag para marcar auth fallida
 * @param[out] config_changed Flag para indicar si config fue modificada
 * @return true si mensaje procesado (evento reconocido), false si ignorado/error
 */
bool backend_protocol_handle_message(backend_ws_t* ws, const char* message,
                                     backend_config_t* config,
                                     bool* credentials_invalid,
                                     bool* config_changed);

#endif
