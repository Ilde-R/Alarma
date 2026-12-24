#include <math.h>
#include "xgzp6847a.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "soc/soc_caps.h"

#define XGZP6847A_NUM_SAMPLES 16
#define XGZP6847A_SAMPLE_DELAY_US 50
#define XGZP6847A_ADC_BITWIDTH ADC_BITWIDTH_DEFAULT
#define XGZP6847A_ADC_ATTEN ADC_ATTEN_DB_12
#define XGZP6847A_ADC_MAX_RAW 4095
#define XGZP6847A_ADC_REF_MV 2500

static const char* TAG = "XGZP6847A_DRIVER";

/**
 * @brief Inicializa el driver del sensor de presión XGZP6847A
 * 
 * Configura la unidad ADC y el canal para lecturas del sensor.
 * Valida la configuración antes de inicializar hardware.
 * 
 * @param sensor Puntero a estructura del sensor (debe ser válida)
 * @param config Configuración: ADC unit/channel, offset, full_scale, max_pressure
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si config inválida, error ADC si falla
 */
esp_err_t xgzp6847a_init(xgzp6847a_t* sensor, const xgzp6847a_config_t* config) {
    if (sensor == NULL || config == NULL) {
        ESP_LOGE(TAG, "Punteros nulos");
        return ESP_ERR_INVALID_ARG;
    }

    // Validar configuración según capacidades reales del SoC (ESP32-C3: ADC1 ch 0-4, ADC2 ch 0)
    if (config->adc_unit != ADC_UNIT_1 && config->adc_unit != ADC_UNIT_2) {
        ESP_LOGE(TAG, "ADC unit inválido: %d", (int)config->adc_unit);
        return ESP_ERR_INVALID_ARG;
    }
    if ((int)config->adc_channel < 0 || (int)config->adc_channel >= SOC_ADC_CHANNEL_NUM(config->adc_unit)) {
        ESP_LOGE(TAG, "ADC channel inválido para unidad %d: %d (max %d)",
                 (int)config->adc_unit, (int)config->adc_channel,
                 SOC_ADC_CHANNEL_NUM(config->adc_unit) - 1);
        return ESP_ERR_INVALID_ARG;
    }
    if (isnan(config->offset_mv) || isinf(config->offset_mv) ||
        isnan(config->full_scale_mv) || isinf(config->full_scale_mv) ||
        isnan(config->max_pressure_kpa) || isinf(config->max_pressure_kpa)) {
        ESP_LOGE(TAG, "Parámetros float inválidos (NaN/Inf)");
        return ESP_ERR_INVALID_ARG;
    }
    if (config->offset_mv >= config->full_scale_mv) {
        ESP_LOGE(TAG, "offset_mv debe ser < full_scale_mv");
        return ESP_ERR_INVALID_ARG;
    }
    if (config->max_pressure_kpa <= 0.0f) {
        ESP_LOGE(TAG, "max_pressure_kpa debe ser > 0");
        return ESP_ERR_INVALID_ARG;
    }
    if (config->full_scale_mv > (float)XGZP6847A_ADC_REF_MV) {
        ESP_LOGW(TAG, "full_scale_mv (%.1f mV) supera la referencia ADC (%d mV); "
                      "las lecturas saturarán antes del fondo de escala",
                 (double)config->full_scale_mv, XGZP6847A_ADC_REF_MV);
    }

    sensor->config = *config;
    sensor->adc_handle = NULL;
    sensor->cali_handle = NULL;
    sensor->cali_enabled = false;

    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = sensor->config.adc_unit,
    };

    esp_err_t err = adc_oneshot_new_unit(&init_config, &sensor->adc_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error al crear unidad ADC: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_config = {
        .bitwidth = XGZP6847A_ADC_BITWIDTH,
        .atten = XGZP6847A_ADC_ATTEN,
    };

    err = adc_oneshot_config_channel(sensor->adc_handle, sensor->config.adc_channel, &chan_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error al configurar canal ADC: %s", esp_err_to_name(err));
        adc_oneshot_del_unit(sensor->adc_handle);
        sensor->adc_handle = NULL;
        return err;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = sensor->config.adc_unit,
        .chan = sensor->config.adc_channel,
        .atten = XGZP6847A_ADC_ATTEN,
        .bitwidth = XGZP6847A_ADC_BITWIDTH,
    };
    esp_err_t cali_err = adc_cali_create_scheme_curve_fitting(&cali_config, &sensor->cali_handle);
    if (cali_err == ESP_OK) {
        sensor->cali_enabled = true;
        ESP_LOGI(TAG, "Calibración ADC por eFuse (curve fitting) habilitada");
    } else {
        ESP_LOGW(TAG, "Calibración ADC no disponible (%s); usando conversión lineal",
                 esp_err_to_name(cali_err));
    }
#else
    ESP_LOGW(TAG, "Curve fitting no soportado en este SoC; usando conversión lineal");
#endif

    return ESP_OK;
}

/**
 * @brief Realiza una lectura promediada del sensor de presión
 * 
 * Toma XGZP6847A_NUM_SAMPLES muestras con delay entre ellas,
 * promedia el valor raw y convierte a presión en kPa.
 * 
 * @param sensor Puntero a estructura del sensor inicializada
 * @param reading Puntero a estructura de salida para la lectura
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si punteros nulos, error ADC si falla
 */
esp_err_t xgzp6847a_read(xgzp6847a_t* sensor, xgzp6847a_reading_t* reading) {
    if (sensor == NULL || reading == NULL || sensor->adc_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t sum_raw = 0;
    int current_raw = 0;

    for (int i = 0; i < XGZP6847A_NUM_SAMPLES; i++) {
        esp_err_t err = adc_oneshot_read(sensor->adc_handle, sensor->config.adc_channel, &current_raw);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Fallo lectura ADC muestra %d: %s", i, esp_err_to_name(err));
            return err;
        }
        sum_raw += current_raw;
        esp_rom_delay_us(XGZP6847A_SAMPLE_DELAY_US);
    }

    int raw_val = sum_raw / XGZP6847A_NUM_SAMPLES;
    reading->raw_adc = raw_val;

    // Convertir raw ADC a voltaje en el pin (mV) usando calibración eFuse si está disponible
    float pin_voltage_mv = 0.0f;
    if (sensor->cali_enabled && sensor->cali_handle != NULL) {
        int calibrated_mv = 0;
        esp_err_t cali_err = adc_cali_raw_to_voltage(sensor->cali_handle, raw_val, &calibrated_mv);
        if (cali_err == ESP_OK) {
            pin_voltage_mv = (float)calibrated_mv;
        } else {
            ESP_LOGW(TAG, "Fallo conversión calibrada ADC (%s); usando lineal",
                     esp_err_to_name(cali_err));
            pin_voltage_mv = ((float)raw_val * XGZP6847A_ADC_REF_MV) / XGZP6847A_ADC_MAX_RAW;
        }
    } else {
        pin_voltage_mv = ((float)raw_val * XGZP6847A_ADC_REF_MV) / XGZP6847A_ADC_MAX_RAW;
    }

    // Restar offset para obtener voltaje del sensor
    reading->voltage_mv = pin_voltage_mv - sensor->config.offset_mv;

    // Convertir a presión (kPa)
    float span_mv = sensor->config.full_scale_mv - sensor->config.offset_mv;
    reading->pressure_kpa = (reading->voltage_mv * sensor->config.max_pressure_kpa) / span_mv;

    // Clamp a rango válido
    if (reading->pressure_kpa < 0.0f) {
        reading->pressure_kpa = 0.0f;
    } else if (reading->pressure_kpa > sensor->config.max_pressure_kpa) {
        ESP_LOGW(TAG, "Presión fuera de rango: %.2f kPa (max %.2f)", 
                 reading->pressure_kpa, sensor->config.max_pressure_kpa);
        reading->pressure_kpa = sensor->config.max_pressure_kpa;
    }

    return ESP_OK;
}

/**
 * @brief Libera recursos del sensor (ADC handle)
 * 
 * @param sensor Puntero a estructura del sensor
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si puntero nulo
 */
esp_err_t xgzp6847a_deinit(xgzp6847a_t* sensor) {
    if (sensor == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (sensor->cali_enabled && sensor->cali_handle != NULL) {
        adc_cali_delete_scheme_curve_fitting(sensor->cali_handle);
        sensor->cali_handle = NULL;
        sensor->cali_enabled = false;
    }
#endif
    if (sensor->adc_handle != NULL) {
        esp_err_t err = adc_oneshot_del_unit(sensor->adc_handle);
        sensor->adc_handle = NULL;
        return err;
    }
    return ESP_OK;
}