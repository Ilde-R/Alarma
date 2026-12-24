#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led.h"

#define LED_TAG "LED"

// Constantes centralizadas
#define LED_DEFAULT_PIN LED_ONBOARD_PIN
#define LED_ACTIVE_LEVEL 0  // LED encendido = nivel bajo (común en ESP32-C3 onboard)
#define LED_INACTIVE_LEVEL 1

// Estado interno del driver
static bool s_led_initialized = false;
static int s_led_gpio = LED_DEFAULT_PIN;
static bool s_led_current_state = false;
static SemaphoreHandle_t s_led_mutex = NULL;

/**
 * @brief Inicializa el LED onboard
 * 
 * Configura el GPIO como salida y apaga el LED.
 * Debe llamarse antes de cualquier otra función del módulo.
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si ya inicializado, error GPIO si falla
 */
esp_err_t led_init(void) {
    if (s_led_initialized) {
        ESP_LOGW(LED_TAG, "LED ya inicializado");
        return ESP_ERR_INVALID_STATE;
    }

    s_led_mutex = xSemaphoreCreateMutex();
    if (s_led_mutex == NULL) {
        ESP_LOGE(LED_TAG, "Error creando mutex");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = gpio_reset_pin(s_led_gpio);
    if (err != ESP_OK) {
        ESP_LOGE(LED_TAG, "Error reset GPIO %d: %s", s_led_gpio, esp_err_to_name(err));
        vSemaphoreDelete(s_led_mutex);
        s_led_mutex = NULL;
        return err;
    }

    err = gpio_set_direction(s_led_gpio, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) {
        ESP_LOGE(LED_TAG, "Error configurando dirección GPIO %d: %s", s_led_gpio, esp_err_to_name(err));
        vSemaphoreDelete(s_led_mutex);
        s_led_mutex = NULL;
        return err;
    }

    err = gpio_set_level(s_led_gpio, LED_INACTIVE_LEVEL);
    if (err != ESP_OK) {
        ESP_LOGE(LED_TAG, "Error apagando LED: %s", esp_err_to_name(err));
        vSemaphoreDelete(s_led_mutex);
        s_led_mutex = NULL;
        return err;
    }

    s_led_current_state = false;
    s_led_initialized = true;

    ESP_LOGI(LED_TAG, "LED configurado en GPIO%d (active low)", s_led_gpio);
    return ESP_OK;
}

/**
 * @brief Enciende o apaga el LED de alerta
 * 
 * @param alert true = encender (alerta activa), false = apagar
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado, error GPIO si falla
 */
esp_err_t led_set_alert(bool alert) {
    if (!s_led_initialized || s_led_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(LED_TAG, "Timeout tomando mutex");
        return ESP_ERR_TIMEOUT;
    }

    int level = alert ? LED_ACTIVE_LEVEL : LED_INACTIVE_LEVEL;
    esp_err_t err = gpio_set_level(s_led_gpio, level);
    
    if (err == ESP_OK) {
        s_led_current_state = alert;
    } else {
        ESP_LOGE(LED_TAG, "Error cambiando nivel GPIO: %s", esp_err_to_name(err));
    }

    xSemaphoreGive(s_led_mutex);
    return err;
}

/**
 * @brief Obtiene el estado actual del LED
 * 
 * @param[out] state Puntero a bool para recibir estado actual (true = encendido)
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si puntero nulo, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t led_get_state(bool* state) {
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_led_initialized || s_led_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    *state = s_led_current_state;
    xSemaphoreGive(s_led_mutex);
    return ESP_OK;
}

/**
 * @brief Parpadea el LED un número de veces
 * 
 * Función bloqueante para indicaciones visuales simples.
 * 
 * @param times Número de parpadeos
 * @param on_ms Milisegundos encendido
 * @param off_ms Milisegundos apagado
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t led_blink(uint8_t times, uint32_t on_ms, uint32_t off_ms) {
    if (!s_led_initialized || s_led_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    for (uint8_t i = 0; i < times; i++) {
        if (xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        esp_err_t err = gpio_set_level(s_led_gpio, LED_ACTIVE_LEVEL);
        xSemaphoreGive(s_led_mutex);
        if (err != ESP_OK) return err;
        vTaskDelay(pdMS_TO_TICKS(on_ms));

        if (xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        err = gpio_set_level(s_led_gpio, LED_INACTIVE_LEVEL);
        xSemaphoreGive(s_led_mutex);
        if (err != ESP_OK) return err;
        if (i < times - 1) {
            vTaskDelay(pdMS_TO_TICKS(off_ms));
        }
    }

    // Restaurar el estado de alerta real al terminar el parpadeo
    if (xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        int level = s_led_current_state ? LED_ACTIVE_LEVEL : LED_INACTIVE_LEVEL;
        gpio_set_level(s_led_gpio, level);
        xSemaphoreGive(s_led_mutex);
    }
    return ESP_OK;
}

/**
 * @brief Libera recursos del LED (mutex, GPIO)
 * 
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t led_deinit(void) {
    if (!s_led_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_led_mutex != NULL) {
        xSemaphoreTake(s_led_mutex, portMAX_DELAY);
        gpio_set_level(s_led_gpio, LED_INACTIVE_LEVEL);
        xSemaphoreGive(s_led_mutex);
        vSemaphoreDelete(s_led_mutex);
        s_led_mutex = NULL;
    }

    gpio_reset_pin(s_led_gpio);
    s_led_initialized = false;
    s_led_current_state = false;

    ESP_LOGI(LED_TAG, "LED desinicializado");
    return ESP_OK;
}
