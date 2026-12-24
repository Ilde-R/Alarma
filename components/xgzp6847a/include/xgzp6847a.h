#ifndef XGZP6847A_H
#define XGZP6847A_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

typedef struct {
    float pressure_kpa;
    float voltage_mv;
    uint32_t raw_adc;
} xgzp6847a_reading_t;

typedef struct {
    adc_unit_t adc_unit;
    adc_channel_t adc_channel;
    float offset_mv;
    float full_scale_mv;
    float max_pressure_kpa;
} xgzp6847a_config_t;

typedef struct {
    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t cali_handle;
    bool cali_enabled;
    xgzp6847a_config_t config;
} xgzp6847a_t;

/**
 * @brief Inicializa el driver del sensor XGZP6847A
 * @param sensor Estructura del sensor a inicializar
 * @param config Configuración del ADC y parámetros del sensor
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t xgzp6847a_init(xgzp6847a_t* sensor, const xgzp6847a_config_t* config);

/**
 * @brief Realiza una lectura promediada del sensor
 * @param sensor Estructura del sensor inicializada
 * @param reading Estructura de salida con presión, voltaje y raw ADC
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t xgzp6847a_read(xgzp6847a_t* sensor, xgzp6847a_reading_t* reading);

/**
 * @brief Libera recursos del sensor (ADC handle)
 * @param sensor Estructura del sensor
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t xgzp6847a_deinit(xgzp6847a_t* sensor);

#endif