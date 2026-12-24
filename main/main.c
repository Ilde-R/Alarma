#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "backend.h"
#include "network.h"
#include "provision.h"
#include "sensor.h"

static const char* TAG = "APP_MAIN";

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
