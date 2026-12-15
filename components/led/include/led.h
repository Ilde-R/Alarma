#ifndef LED_H
#define LED_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#define LED_ONBOARD_PIN 8

/**
 * @brief Inicializa el LED onboard
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t led_init(void);

/**
 * @brief Enciende o apaga el LED de alerta
 * @param alert true = encender, false = apagar
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t led_set_alert(bool alert);

/**
 * @brief Obtiene el estado actual del LED
 * @param[out] state Puntero para recibir estado (true = encendido)
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t led_get_state(bool* state);

/**
 * @brief Parpadea el LED un número de veces (bloqueante)
 * @param times Número de parpadeos
 * @param on_ms Milisegundos encendido
 * @param off_ms Milisegundos apagado
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t led_blink(uint8_t times, uint32_t on_ms, uint32_t off_ms);

/**
 * @brief Libera recursos del LED
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t led_deinit(void);

#endif