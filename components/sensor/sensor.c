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
#define SENSOR_JUMP_CONFIRMATIONS 2
#define SENSOR_STOP_TIMEOUT_MS 2000
#define SENSOR_MAX_CONSECUTIVE_READ_ERRS 5

static const char *TAG = "SENSOR_LOGIC";

static xgzp6847a_t pressure_sensor;
static float current_pressure = 0.0f;
static float last_valid_pressure = 0.0f;
static bool has_valid_pressure = false;
static int suspicious_jump_counter = 0;
static float current_threshold = SENSOR_DEFAULT_UMBRAL;
static float current_scale = SENSOR_DEFAULT_SCALE;
static bool alert_active = false;
static int confirmation_counter = 0;
static bool s_sensor_initialized = false;
static volatile bool s_sensor_stop_requested = false;
static TaskHandle_t sensor_task_handle = NULL;
static SemaphoreHandle_t sensor_mutex = NULL;

/**
 * @brief Inicializa hardware del sensor (GPIO, LED, driver presión)
 * @return ESP_OK si éxito, error del driver si falla
 */
esp_err_t sensor_init(void) {
    if (s_sensor_initialized) {
        ESP_LOGW(TAG, "Sensor ya inicializado");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = gpio_reset_pin(SENSOR_OUTPUT_PIN);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO reset failed: %s", esp_err_to_name(err));
        return err;
    }

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << SENSOR_OUTPUT_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO config failed: %s", esp_err_to_name(err));
        return err;
    }
    gpio_set_level(SENSOR_OUTPUT_PIN, 0);

    esp_err_t led_err = led_init();
    if (led_err != ESP_OK && led_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "LED init warning: %s", esp_err_to_name(led_err));
    }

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

    err = xgzp6847a_init(&pressure_sensor, &hl_config);
    if (err != ESP_OK) {
        vSemaphoreDelete(sensor_mutex);
        sensor_mutex = NULL;
        return err;
    }

    s_sensor_initialized = true;
    return ESP_OK;
}

/**
 * @brief Task principal de lectura de sensor y lógica de alarma
 * Protegido por Task Watchdog, usa mutex para estado compartido
 */
static void sensor_task(void *pvParameters) {
    (void)pvParameters;
    xgzp6847a_reading_t reading;
    int consecutive_read_errors = 0;

    esp_task_wdt_add(NULL);

    while (!s_sensor_stop_requested) {
        esp_task_wdt_reset();

        esp_err_t read_err = xgzp6847a_read(&pressure_sensor, &reading);
        if (read_err == ESP_OK) {
            if (consecutive_read_errors > 0) {
                ESP_LOGI(TAG, "Lectura de sensor recuperada tras %d fallos consecutivos",
                         consecutive_read_errors);
                consecutive_read_errors = 0;
            }
            float scale_snapshot = SENSOR_DEFAULT_SCALE;
            if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                scale_snapshot = current_scale;
                xSemaphoreGive(sensor_mutex);
            }

            float new_pressure = reading.pressure_kpa * KPA_TO_PSI * scale_snapshot;

            if (new_pressure > SENSOR_MAX_PSI) {
                ESP_LOGW(TAG, "Tope superado (Calc: %.2f PSI | Scale: %.4f). Limitando a %.2f PSI",
                         new_pressure, scale_snapshot, SENSOR_MAX_PSI);
                new_pressure = SENSOR_MAX_PSI;
            }

            bool accept_reading = true;
            if (has_valid_pressure && fabsf(new_pressure - last_valid_pressure) > SUSPICIOUS_JUMP_PSI) {
                suspicious_jump_counter++;
                if (suspicious_jump_counter < SENSOR_JUMP_CONFIRMATIONS) {
                    ESP_LOGW(TAG, "Salto sospechoso (%d/%d) ignorado! Ant: %.2f PSI, Nuevo: %.2f PSI",
                             suspicious_jump_counter, SENSOR_JUMP_CONFIRMATIONS,
                             last_valid_pressure, new_pressure);
                    accept_reading = false;
                } else {
                    ESP_LOGW(TAG, "Salto confirmado como cambio real: %.2f -> %.2f PSI",
                             last_valid_pressure, new_pressure);
                    suspicious_jump_counter = 0;
                }
            } else {
                suspicious_jump_counter = 0;
            }

            if (accept_reading) {
                if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    current_pressure = new_pressure;
                    last_valid_pressure = new_pressure;
                    has_valid_pressure = true;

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
                    } else if (!alert_active) {
                        // En banda muerta sin alerta activa, no acumular lecturas bajas aisladas
                        confirmation_counter = 0;
                    }
                    xSemaphoreGive(sensor_mutex);
                }
            }
        } else {
            consecutive_read_errors++;
            ESP_LOGE(TAG, "Failed to read sensor hardware (%d): %s",
                     consecutive_read_errors, esp_err_to_name(read_err));
            if (consecutive_read_errors == SENSOR_MAX_CONSECUTIVE_READ_ERRS) {
                ESP_LOGE(TAG, "Sensor sin respuesta tras %d intentos consecutivos; revisar cableado/ADC",
                         consecutive_read_errors);
            }
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }

    esp_task_wdt_delete(NULL);
    sensor_task_handle = NULL;
    vTaskDelete(NULL);
}

/**
 * @brief Inicia task de sensor y registra en Task Watchdog
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado o ya corriendo, ESP_FAIL si error
 */
esp_err_t sensor_start(void) {
    if (!s_sensor_initialized) {
        ESP_LOGE(TAG, "Sensor no inicializado");
        return ESP_ERR_INVALID_STATE;
    }
    if (sensor_task_handle != NULL) {
        ESP_LOGW(TAG, "Sensor task ya está en ejecución");
        return ESP_ERR_INVALID_STATE;
    }

    // Configurar o reconfigurar TWDT (en ESP-IDF suele venir pre-inicializado en arranque)
    esp_task_wdt_config_t twdt_config = {
        .timeout_ms = SENSOR_TASK_WDT_TIMEOUT_MS,
        .idle_core_mask = (1 << 0),
        .trigger_panic = true
    };
    esp_err_t wdt_err = esp_task_wdt_init(&twdt_config);
    if (wdt_err == ESP_ERR_INVALID_STATE) {
        wdt_err = esp_task_wdt_reconfigure(&twdt_config);
    }
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "No se pudo configurar TWDT: %s", esp_err_to_name(wdt_err));
    }

    s_sensor_stop_requested = false;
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

    TaskHandle_t handle = sensor_task_handle;
    s_sensor_stop_requested = true;
    xTaskNotifyGive(handle);

    int waited_ms = 0;
    while (sensor_task_handle != NULL && waited_ms < SENSOR_STOP_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited_ms += 10;
    }

    if (sensor_task_handle != NULL) {
        ESP_LOGW(TAG, "Timeout deteniendo sensor_task; forzando salida");
        esp_task_wdt_delete(sensor_task_handle);
        vTaskDelete(sensor_task_handle);
        sensor_task_handle = NULL;
    }

    ESP_LOGI(TAG, "Sensor task stopped");
    return ESP_OK;
}

/**
 * @brief Libera todos los recursos del sensor (tarea, ADC, LED, GPIO y mutex)
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t sensor_deinit(void) {
    if (!s_sensor_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (sensor_task_handle != NULL) {
        sensor_stop();
    }

    gpio_set_level(SENSOR_OUTPUT_PIN, 0);
    gpio_reset_pin(SENSOR_OUTPUT_PIN);
    led_deinit();
    xgzp6847a_deinit(&pressure_sensor);

    if (sensor_mutex != NULL) {
        vSemaphoreDelete(sensor_mutex);
        sensor_mutex = NULL;
    }

    current_pressure = 0.0f;
    last_valid_pressure = 0.0f;
    has_valid_pressure = false;
    suspicious_jump_counter = 0;
    alert_active = false;
    confirmation_counter = 0;
    s_sensor_initialized = false;

    ESP_LOGI(TAG, "Sensor desinicializado");
    return ESP_OK;
}

/**
 * @brief Obtiene presión actual (thread-safe)
 * @return Presión en PSI
 */
float sensor_get_pressure(void) {
    if (sensor_mutex == NULL) {
        return current_pressure;
    }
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
    if (sensor_mutex == NULL) {
        return current_threshold;
    }
    float threshold = 0.0f;
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        threshold = current_threshold;
        xSemaphoreGive(sensor_mutex);
    }
    return threshold;
}

/**
 * @brief Establece umbral de alarma con validación (thread-safe)
 * @param psi Umbral en PSI (SENSOR_MIN_THRESHOLD_PSI - SENSOR_MAX_THRESHOLD_PSI)
 * @return true si se aplicó, false si valor inválido
 */
bool sensor_set_threshold(float psi) {
    if (sensor_mutex == NULL || isnan(psi) || isinf(psi) ||
        psi < SENSOR_MIN_THRESHOLD_PSI || psi > SENSOR_MAX_THRESHOLD_PSI) {
        ESP_LOGW(TAG, "Threshold inválido ignorado: %.2f PSI (rango %.2f-%.2f)",
                 psi, SENSOR_MIN_THRESHOLD_PSI, SENSOR_MAX_THRESHOLD_PSI);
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
    if (sensor_mutex == NULL) {
        return alert_active;
    }
    bool alert = false;
    if (xSemaphoreTake(sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        alert = alert_active;
        xSemaphoreGive(sensor_mutex);
    }
    return alert;
}

/**
 * @brief Establece factor de escala con validación (thread-safe)
 * @param scale Factor (SENSOR_MIN_SCALE - SENSOR_MAX_SCALE)
 * @return true si se aplicó, false si valor inválido
 */
bool sensor_set_scale(float scale) {
    if (sensor_mutex == NULL || isnan(scale) || isinf(scale) ||
        scale < SENSOR_MIN_SCALE || scale > SENSOR_MAX_SCALE) {
        ESP_LOGW(TAG, "Escala inválida ignorada: %.2f (rango %.2f-%.2f)",
                 scale, SENSOR_MIN_SCALE, SENSOR_MAX_SCALE);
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