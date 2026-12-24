#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "backend.h"
#include "backend_config.h"
#include "led.h"
#include "network.h"
#include "provision.h"
#include "sensor.h"

#ifndef APP_FW_VERSION
#define APP_FW_VERSION "1.1.0"
#endif

#define FACTORY_RESET_BUTTON_PIN GPIO_NUM_9  // Botón BOOT integrado en ESP32-C3 (active low)
#define FACTORY_RESET_HOLD_MS 5000
#define FACTORY_RESET_POLL_MS 100

static const char* TAG = "APP_MAIN";

static void factory_reset_task(void* arg) {
    (void)arg;
    gpio_config_t btn_conf = {
        .pin_bit_mask = (1ULL << FACTORY_RESET_BUTTON_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    if (gpio_config(&btn_conf) != ESP_OK) {
        ESP_LOGW(TAG, "No se pudo configurar GPIO %d para Factory Reset", (int)FACTORY_RESET_BUTTON_PIN);
        vTaskDelete(NULL);
        return;
    }

    // Esperar a que el botón esté suelto tras el arranque antes de armar la detección
    while (gpio_get_level(FACTORY_RESET_BUTTON_PIN) == 0) {
        vTaskDelay(pdMS_TO_TICKS(FACTORY_RESET_POLL_MS));
    }

    int held_ms = 0;
    while (1) {
        if (gpio_get_level(FACTORY_RESET_BUTTON_PIN) == 0) {
            held_ms += FACTORY_RESET_POLL_MS;
            if (held_ms >= FACTORY_RESET_HOLD_MS) {
                ESP_LOGW(TAG, "FACTORY RESET activado por botón (GPIO %d). Borrando NVS y reiniciando...",
                         (int)FACTORY_RESET_BUTTON_PIN);
                led_blink(5, 100, 100);
                network_clear_credentials();
                backend_config_clear();
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
        } else {
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(FACTORY_RESET_POLL_MS));
    }
}

static void wifi_rescue_task(void* arg) {
    (void)arg;
    esp_err_t err = provision_start_rescue();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error iniciando portal de rescate: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

static void wifi_rescue_handler(void) {
    BaseType_t res = xTaskCreate(wifi_rescue_task, "RescueTask", 4096, NULL, 2, NULL);
    if (res != pdPASS) {
        ESP_LOGE(TAG, "No se pudo crear RescueTask; intentando arranque directo");
        provision_start_rescue();
    }
}

static void wifi_recovered_task(void* arg) {
    (void)arg;
    provision_http_stop();
    vTaskDelete(NULL);
}

static void wifi_recovered_handler(void) {
    BaseType_t res = xTaskCreate(wifi_recovered_task, "RecoverTask", 3072, NULL, 2, NULL);
    if (res != pdPASS) {
        ESP_LOGW(TAG, "No se pudo crear RecoverTask; deteniendo HTTP directo");
        provision_http_stop();
    }
}

void app_main(void) {
    ESP_LOGI(TAG, "=== Alarma Firmware v%s ===", APP_FW_VERSION);

    esp_err_t err = sensor_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo critico en sensor_init: %s", esp_err_to_name(err));
    }

    err = network_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo critico en network_init: %s", esp_err_to_name(err));
    }

    // Cargar umbral y escala guardados en NVS antes de arrancar el monitoreo del sensor
    // (así operan los valores persistidos incluso si el equipo arranca sin WiFi)
    err = backend_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "backend_init fallo: %s", esp_err_to_name(err));
    }

    err = sensor_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo critico en sensor_start: %s", esp_err_to_name(err));
    }

    if (xTaskCreate(factory_reset_task, "FactoryReset", 2560, NULL, 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "No se pudo iniciar tarea de Factory Reset");
    }

    network_set_rescue_callback(wifi_rescue_handler);
    network_set_recovered_callback(wifi_recovered_handler);

    if (network_get_status() == NETWORK_NEEDS_PROVISIONING) {
        err = provision_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Fallo al iniciar provisionamiento: %s", esp_err_to_name(err));
        }
    } else {
        err = backend_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Fallo al iniciar backend: %s", esp_err_to_name(err));
        }
    }

    // Retornar libera automáticamente el stack de main_task (~3.5 KB)
}
