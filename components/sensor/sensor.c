#include "sensor.h"
#include "xgzp6847a.h"
#include "led.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <math.h>
#include "esp_task_wdt.h"

#define SENSOR_ADC_UNIT ADC_UNIT_1
#define SENSOR_ADC_CHANNEL ADC_CHANNEL_0
#define SENSOR_TASK_STACK_SIZE 4096
#define SENSOR_TASK_PRIORITY 5
#define SENSOR_TASK_WDT_TIMEOUT_MS 10000
#define SENSOR_MAX_CONFIRMATIONS 100
#define SENSOR_HYSTERESIS_PSI 0.05f

static const char *TAG = "SENSOR_LOGIC";

static xgzp6847a_t pressure_sensor;
static float current_pressure = 0.0f;
static float last_valid_pressure = 0.0f;
static float current_threshold = SENSOR_DEFAULT_UMBRAL;
static float current_scale = SENSOR_DEFAULT_SCALE;
static bool alert_active = false;
static int confirmation_counter = 0;
static TaskHandle_t sensor_task_handle = NULL;
static SemaphoreHandle_t sensor_mutex = NULL;

/**
 * @brief Inicializa hardware del sensor (GPIO, LED, driver presión)
 * @return ESP_OK si éxito, error del driver si falla
 */
esp_err_t sensor_init(void) {
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << SENSOR_OUTPUT_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 0,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO config failed: %s", esp_err_to_name(err));
        return err;
    }
    gpio_set_level(SENSOR_OUTPUT_PIN, 0);

    led_init();

    xgzp6847a_config_t hl_config = {
        .adc_unit = SENSOR_ADC_UNIT,
        .adc_channel = SENSOR_ADC_CHANNEL,
        .offset_mv = SENSOR_OFFSET_MV,
        .full_scale_mv = SENSOR_FULL_SCALE_MV,
        .max_pressure_kpa = SENSOR_MAX_KPA
    };

    sensor_mutex = xSemaphoreCreateMutex();
    if (sensor_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create mutex");
        return ESP_ERR_NO_MEM;
    }

    return xgzp6847a_init(&pressure_sensor, &hl_config);
}

/**
 * @brief Task principal de lectura de sensor y lógica de alarma
 * Protegido por Task Watchdog, usa mutex para estado compartido
 */
static void sensor_task(void *pvParameters) {
    xgzp6847a_reading_t reading;

    esp_task_wdt_add(NULL);

    while (1) {
        esp_task_wdt_reset();

        esp_err_t read_err = xgzp6847a_read(&pressure_sensor, &reading);
        if (read_err == ESP_OK) {
            float new_pressure = reading.pressure_kpa * KPA_TO_PSI * current_scale;

            if (new_pressure > SENSOR_MAX_PSI) {
                ESP_LOGW(TAG, "Tope superado (Calc: %.2f PSI | Scale: %.4f). Limitando a %.2f PSI",
                         new_pressure, current_scale, SENSOR_MAX_PSI);
                new_pressure = SENSOR_MAX_PSI;
            }

            bool is_startup = (last_valid_pressure < 0.1f);

            if (!is_startup && fabs(new_pressure - last_valid_pressure) > SUSPICIOUS_JUMP_PSI) {
                ESP_LOGW(TAG, "Salto ignorado! Ant: %.2f PSI, Nuevo: %.2f PSI", last_valid_pressure, new_pressure);
            } else {
                if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    current_pressure = new_pressure;
                    last_valid_pressure = new_pressure;

                    float threshold_low = current_threshold - SENSOR_HYSTERESIS_PSI;
                    float threshold_high = current_threshold + SENSOR_HYSTERESIS_PSI;

                    if (current_pressure < threshold_low) {
                        if (confirmation_counter < SENSOR_MAX_CONFIRMATIONS) {
                            confirmation_counter++;
                        }
                        if (confirmation_counter >= REQUIRED_CONFIRMATIONS && !alert_active) {
                            alert_active = true;
                            gpio_set_level(SENSOR_OUTPUT_PIN, 1);
                            led_set_alert(true);
                            ESP_LOGE(TAG, "ALARMA ACTIVA! Actual: %.2f PSI", current_pressure);
                        }
                    } else if (current_pressure > threshold_high) {
                        confirmation_counter = 0;
                        if (alert_active) {
                            alert_active = false;
                            gpio_set_level(SENSOR_OUTPUT_PIN, 0);
                            led_set_alert(false);
                            ESP_LOGI(TAG, "Presion normalizada. Alarma desactivada.");
                        } else {
                            ESP_LOGI(TAG, "Presion normal. Actual: %.2f PSI", current_pressure);
                        }
                    }
                    xSemaphoreGive(sensor_mutex);
                }
            }
        } else {
            ESP_LOGE(TAG, "Failed to read sensor hardware: %s", esp_err_to_name(read_err));
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/**
 * @brief Inicia task de sensor y registra en Task Watchdog
 * @return ESP_OK si éxito, ESP_FAIL si no pudo crear task
 */
esp_err_t sensor_start(void) {
    // Inicializar TWDT una sola vez (idempotente)
    esp_task_wdt_config_t twdt_config = {
        .timeout_ms = SENSOR_TASK_WDT_TIMEOUT_MS,
        .idle_core_mask = 0,
        .trigger_panic = true
    };
    esp_task_wdt_init(&twdt_config);

    BaseType_t res = xTaskCreate(sensor_task, "sensor_task",
                                 SENSOR_TASK_STACK_SIZE, NULL,
                                 SENSOR_TASK_PRIORITY, &sensor_task_handle);
    if (res != pdPASS) {
        ESP_LOGE(TAG, "Failed to create sensor task");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Sensor task started (stack=%d, prio=%d, wdt=%dms)",
             SENSOR_TASK_STACK_SIZE, SENSOR_TASK_PRIORITY, SENSOR_TASK_WDT_TIMEOUT_MS);
    return ESP_OK;
}

/**
 * @brief Detiene task de sensor limpiamente
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no estaba corriendo
 */
esp_err_t sensor_stop(void) {
    if (sensor_task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    vTaskDelete(sensor_task_handle);
    sensor_task_handle = NULL;
    esp_task_wdt_delete(NULL);
    ESP_LOGI(TAG, "Sensor task stopped");
    return ESP_OK;
}

/**
 * @brief Obtiene presión actual (thread-safe)
 * @return Presión en PSI
 */
float sensor_get_pressure(void) {
    float pressure = 0.0f;
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        pressure = current_pressure;
        xSemaphoreGive(sensor_mutex);
    }
    return pressure;
}

/**
 * @brief Obtiene umbral de alarma actual (thread-safe)
 * @return Umbral en PSI
 */
float sensor_get_threshold(void) {
    float threshold = 0.0f;
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        threshold = current_threshold;
        xSemaphoreGive(sensor_mutex);
    }
    return threshold;
}

/**
 * @brief Establece umbral de alarma con validación (thread-safe)
 * @param psi Umbral en PSI (0.1 - SENSOR_MAX_PSI)
 * @return true si se aplicó, false si valor inválido
 */
bool sensor_set_threshold(float psi) {
    if (isnan(psi) || isinf(psi) || psi < 0.1f || psi > SENSOR_MAX_PSI) {
        ESP_LOGW(TAG, "Threshold inválido ignorado: %.2f PSI (rango 0.1-%.2f)", psi, SENSOR_MAX_PSI);
        return false;
    }
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        current_threshold = psi;
        xSemaphoreGive(sensor_mutex);
        ESP_LOGI(TAG, "Threshold actualizado a: %.2f PSI", psi);
        return true;
    }
    return false;
}

/**
 * @brief Verifica si alarma está activa (thread-safe)
 * @return true si alarma activa
 */
bool sensor_get_alert(void) {
    bool alert = false;
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        alert = alert_active;
        xSemaphoreGive(sensor_mutex);
    }
    return alert;
}

/**
 * @brief Establece factor de escala con validación (thread-safe)
 * @param scale Factor (0.05 - 10.0)
 * @return true si se aplicó, false si valor inválido
 */
bool sensor_set_scale(float scale) {
    if (isnan(scale) || isinf(scale) || scale < 0.05f || scale > 10.0f) {
        ESP_LOGW(TAG, "Escala inválida ignorada: %.2f (rango 0.05-10.0)", scale);
        return false;
    }
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        current_scale = scale;
        // NO resetear last_valid_pressure - mantener continuidad
        xSemaphoreGive(sensor_mutex);
        ESP_LOGI(TAG, "Escala actualizada a %.4f", scale);
        return true;
    }
    return false;
}