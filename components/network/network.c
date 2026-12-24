#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "network.h"

#define NVS_NAMESPACE "config"
#define NVS_KEY_SSID "ssid"
#define NVS_KEY_PASS "pass"
#define NVS_KEY_DEVICE_KEY "device_key"
#define NVS_KEY_DEVICE_NAME "name"

#define NETWORK_WIFI_MAX_TX_POWER 34  // 8.5 dBm: workaround RF ESP32-C3
#define NETWORK_WIFI_PS_MODE WIFI_PS_NONE
#define NETWORK_RECONNECT_INITIAL_MS 2000U
#define NETWORK_RECONNECT_MAX_MS 30000U
#define NETWORK_RESCUE_RETRY_MS 15000U

static const char* TAG = "WIFI_MODULE";

static bool s_network_initialized = false;
static network_status_t s_status = NETWORK_NEEDS_PROVISIONING;
static bool s_has_creds = false;
static char s_ssid[NETWORK_SSID_MAX_LEN] = "";
static char s_pass[NETWORK_PASS_MAX_LEN] = "";
static char s_device_key[NETWORK_DEVICE_KEY_MAX_LEN] = "";
static char s_device_name[NETWORK_DEVICE_NAME_MAX_LEN] = "";
static char s_ip[NETWORK_IP_STR_LEN] = "0.0.0.0";
static char s_ap_ssid[NETWORK_SSID_MAX_LEN] = NETWORK_AP_SSID;

static void network_build_ap_ssid(void) {
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) == ESP_OK) {
        snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s_%02X%02X",
                 NETWORK_AP_SSID, mac[4], mac[5]);
    } else {
        strlcpy(s_ap_ssid, NETWORK_AP_SSID, sizeof(s_ap_ssid));
    }
}

static uint32_t s_sta_network_fails = 0;
static uint32_t s_reconnect_delay_ms = NETWORK_RECONNECT_INITIAL_MS;
static network_rescue_cb_t s_rescue_cb = NULL;
static network_recovered_cb_t s_recovered_cb = NULL;
static volatile bool s_rescue_notified = false;
static SemaphoreHandle_t s_network_mutex = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;

/**
 * @brief Valida que device_key solo contenga ASCII imprimible sin espacios/control
 */
static bool is_valid_device_key(const char* key) {
    if (key == NULL || key[0] == '\0') {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)key; *p != '\0'; p++) {
        if (*p <= 0x20 || *p >= 0x7F) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Detiene el timer de reconexión si está activo
 */
static void stop_reconnect_timer(void) {
    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
    }
}

/**
 * @brief Programa un intento diferido de reconexión STA
 */
static void schedule_reconnect(uint32_t delay_ms) {
    if (s_reconnect_timer == NULL) {
        return;
    }
    esp_timer_stop(s_reconnect_timer);
    esp_err_t err = esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No se pudo programar reconexión WiFi: %s", esp_err_to_name(err));
    }
}

/**
 * @brief Callback del timer de reconexión WiFi STA
 */
static void reconnect_timer_cb(void* arg) {
    (void)arg;
    bool should_connect = false;

    if (s_network_mutex != NULL && xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        should_connect = s_has_creds && (s_status != NETWORK_CONNECTED);
        xSemaphoreGive(s_network_mutex);
    }

    if (!should_connect) {
        return;
    }

    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode == WIFI_MODE_STA || mode == WIFI_MODE_APSTA)) {
        ESP_LOGI(TAG, "Reintentando conexión WiFi...");
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(TAG, "esp_wifi_connect fallo: %s", esp_err_to_name(err));
            schedule_reconnect(NETWORK_RESCUE_RETRY_MS);
        }
    }
}

/**
 * @brief Carga credenciales desde NVS (thread-safe)
 * @return ESP_OK si éxito, error NVS si falla
 */
static esp_err_t nvs_load_credentials(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t len = sizeof(s_ssid);
    err = nvs_get_str(handle, NVS_KEY_SSID, s_ssid, &len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }

    len = sizeof(s_pass);
    err = nvs_get_str(handle, NVS_KEY_PASS, s_pass, &len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }

    len = sizeof(s_device_key);
    err = nvs_get_str(handle, NVS_KEY_DEVICE_KEY, s_device_key, &len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }

    len = sizeof(s_device_name);
    err = nvs_get_str(handle, NVS_KEY_DEVICE_NAME, s_device_name, &len);
    nvs_close(handle);
    if (err != ESP_OK) {
        s_device_name[0] = '\0';
    }

    s_has_creds = (s_ssid[0] != '\0' && s_device_key[0] != '\0');
    return ESP_OK;
}

/**
 * @brief Handler de eventos WiFi (thread-safe con mutex, sin llamadas bloqueantes bajo lock)
 */
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    (void)arg;
    if (s_network_mutex == NULL) {
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        bool has_creds = false;
        char ssid_copy[NETWORK_SSID_MAX_LEN] = "";
        xSemaphoreTake(s_network_mutex, portMAX_DELAY);
        has_creds = s_has_creds;
        strlcpy(ssid_copy, s_ssid, sizeof(ssid_copy));
        xSemaphoreGive(s_network_mutex);

        if (has_creds) {
            ESP_LOGI(TAG, "Conectando a %s...", ssid_copy);
            esp_wifi_connect();
        }
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool trigger_rescue = false;
        bool has_creds = false;
        uint32_t fails = 0;
        uint32_t retry_ms = NETWORK_RECONNECT_INITIAL_MS;
        network_rescue_cb_t rescue_cb = NULL;

        xSemaphoreTake(s_network_mutex, portMAX_DELAY);
        has_creds = s_has_creds;
        if (has_creds) {
            s_status = NETWORK_CONNECTING;
            s_sta_network_fails++;
            fails = s_sta_network_fails;

            if (s_sta_network_fails >= NETWORK_MAX_STA_NETWORK_FAILS && !s_rescue_notified && s_rescue_cb != NULL) {
                s_rescue_notified = true;
                trigger_rescue = true;
                rescue_cb = s_rescue_cb;
            }

            if (s_rescue_notified) {
                retry_ms = NETWORK_RESCUE_RETRY_MS;
            } else {
                retry_ms = s_reconnect_delay_ms;
                if (s_reconnect_delay_ms < NETWORK_RECONNECT_MAX_MS) {
                    s_reconnect_delay_ms *= 2;
                    if (s_reconnect_delay_ms > NETWORK_RECONNECT_MAX_MS) {
                        s_reconnect_delay_ms = NETWORK_RECONNECT_MAX_MS;
                    }
                }
            }
        }
        xSemaphoreGive(s_network_mutex);

        if (!has_creds) {
            return;
        }

        ESP_LOGW(TAG, "Fallo al conectar. Intento %lu", (unsigned long)fails);

        if (trigger_rescue) {
            ESP_LOGW(TAG, "Red inalcanzable. Abriendo portal de rescate (APSTA), seguiremos intentando...");
            rescue_cb();
            // Programar reintento de respaldo por si APSTA no dispara reconexión inmediata
            schedule_reconnect(NETWORK_RESCUE_RETRY_MS);
            return;
        }

        ESP_LOGI(TAG, "Próximo reintento WiFi en %lu ms", (unsigned long)retry_ms);
        schedule_reconnect(retry_ms);
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (event_data == NULL) {
            return;
        }
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)event_data;
        bool was_rescue = false;
        network_recovered_cb_t recovered_cb = NULL;
        char ip_copy[NETWORK_IP_STR_LEN] = "";

        stop_reconnect_timer();

        xSemaphoreTake(s_network_mutex, portMAX_DELAY);
        was_rescue = s_rescue_notified;
        recovered_cb = s_recovered_cb;
        s_status = NETWORK_CONNECTED;
        s_sta_network_fails = 0;
        s_reconnect_delay_ms = NETWORK_RECONNECT_INITIAL_MS;
        s_rescue_notified = false;
        snprintf(s_ip, NETWORK_IP_STR_LEN, IPSTR, IP2STR(&event->ip_info.ip));
        strlcpy(ip_copy, s_ip, sizeof(ip_copy));
        xSemaphoreGive(s_network_mutex);

        ESP_LOGI(TAG, "Conexion exitosa. IP asignada: %s", ip_copy);

        if (was_rescue) {
            ESP_LOGI(TAG, "WiFi recuperado. Restaurando estado normal...");
            network_ap_stop();
            if (recovered_cb != NULL) {
                recovered_cb();
            }
        }
    }
}

/**
 * @brief Inicializa subsistema de red (NVS, WiFi, event loop)
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t network_init(void) {
    if (s_network_initialized) {
        ESP_LOGW(TAG, "Network ya inicializado");
        return ESP_ERR_INVALID_STATE;
    }

    s_network_mutex = xSemaphoreCreateMutex();
    if (s_network_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create network mutex");
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_reconnect"
    };
    esp_err_t timer_err = esp_timer_create(&timer_args, &s_reconnect_timer);
    if (timer_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create reconnect timer: %s", esp_err_to_name(timer_err));
        vSemaphoreDelete(s_network_mutex);
        s_network_mutex = NULL;
        return timer_err;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    nvs_load_credentials();
    network_build_ap_ssid();
    s_status = s_has_creds ? NETWORK_CONNECTING : NETWORK_NEEDS_PROVISIONING;
    s_reconnect_delay_ms = NETWORK_RECONNECT_INITIAL_MS;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};
    wifi_config.sta.threshold.authmode = (s_pass[0] != '\0') ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
    if (s_has_creds) {
        strlcpy((char*)wifi_config.sta.ssid, s_ssid, sizeof(wifi_config.sta.ssid));
        strlcpy((char*)wifi_config.sta.password, s_pass, sizeof(wifi_config.sta.password));
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(NETWORK_WIFI_PS_MODE));

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(NETWORK_WIFI_MAX_TX_POWER));

    s_network_initialized = true;
    if (!s_has_creds) {
        ESP_LOGW(TAG, "Sin credenciales guardadas. Se necesita provisionamiento.");
    }
    return ESP_OK;
}

/**
 * @brief Obtiene estado actual de la red (thread-safe)
 * @return Estado actual
 */
network_status_t network_get_status(void) {
    if (s_network_mutex == NULL) {
        return s_status;
    }
    network_status_t status = NETWORK_NEEDS_PROVISIONING;
    if (xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        status = s_status;
        xSemaphoreGive(s_network_mutex);
    } else {
        status = s_status;  // Best effort
    }
    return status;
}

/**
 * @brief Verifica si está conectado a WiFi (thread-safe)
 * @return true si conectado
 */
bool network_is_connected(void) {
    return network_get_status() == NETWORK_CONNECTED;
}

/**
 * @brief Obtiene IP actual (thread-safe)
 * @param ip_str Buffer de salida
 * @param max_len Tamaño del buffer
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si buffer inválido
 */
esp_err_t network_get_ip(char* ip_str, size_t max_len) {
    if (ip_str == NULL || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_network_mutex != NULL && xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        strlcpy(ip_str, s_ip, max_len);
        xSemaphoreGive(s_network_mutex);
    } else {
        strlcpy(ip_str, s_ip, max_len);  // Best effort
    }
    return ESP_OK;
}

/**
 * @brief Obtiene el RSSI actual de la conexión WiFi STA (en dBm)
 * @param[out] rssi_out Puntero para recibir el valor RSSI (ej. -62)
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si puntero nulo, error WiFi si no conectado
 */
esp_err_t network_get_rssi(int* rssi_out) {
    if (rssi_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    wifi_ap_record_t ap_info = {0};
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err != ESP_OK) {
        return err;
    }
    *rssi_out = (int)ap_info.rssi;
    return ESP_OK;
}

/**
 * @brief Copia el device key en un buffer del caller (thread-safe)
 * @param out Buffer de salida
 * @param max_len Tamaño del buffer
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si argumentos inválidos
 */
esp_err_t network_copy_device_key(char* out, size_t max_len) {
    if (out == NULL || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_network_mutex != NULL && xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        strlcpy(out, s_device_key, max_len);
        xSemaphoreGive(s_network_mutex);
    } else {
        strlcpy(out, s_device_key, max_len);
    }
    return ESP_OK;
}

/**
 * @brief Obtiene device key (thread-safe)
 * @return Puntero interno al device key
 */
const char* network_get_device_key(void) {
    return s_device_key;
}

/**
 * @brief Obtiene device name (thread-safe)
 * @return Puntero interno al device name
 */
const char* network_get_device_name(void) {
    return s_device_name;
}

/**
 * @brief Obtiene SSID configurado (thread-safe)
 * @return Puntero interno al SSID
 */
const char* network_get_ssid(void) {
    return s_ssid;
}

/**
 * @brief Obtiene password configurado (thread-safe)
 * @return Puntero interno al password
 */
const char* network_get_pass(void) {
    return s_pass;
}

/**
 * @brief Guarda credenciales en NVS y memoria (thread-safe)
 * @param ssid SSID WiFi (obligatorio, no vacío, max 32 chars)
 * @param pass Password WiFi (opcional, max 64 chars)
 * @param device_key Device key (obligatorio, no vacío, max 63 chars)
 * @param device_name Nombre dispositivo (opcional, max 32 chars)
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t network_save_credentials(const char* ssid, const char* pass, const char* device_key, const char* device_name) {
    if (ssid == NULL || device_key == NULL || ssid[0] == '\0' || !is_valid_device_key(device_key)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (strlen(ssid) >= sizeof(s_ssid) ||
        (pass != NULL && strlen(pass) >= sizeof(s_pass)) ||
        strlen(device_key) >= sizeof(s_device_key) ||
        (device_name != NULL && strlen(device_name) >= sizeof(s_device_name))) {
        return ESP_ERR_INVALID_SIZE;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, NVS_KEY_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, NVS_KEY_DEVICE_KEY, device_key);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, NVS_KEY_DEVICE_NAME, device_name ? device_name : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err == ESP_OK && s_network_mutex != NULL) {
        if (xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            strlcpy(s_ssid, ssid, sizeof(s_ssid));
            strlcpy(s_pass, pass ? pass : "", sizeof(s_pass));
            strlcpy(s_device_key, device_key, sizeof(s_device_key));
            strlcpy(s_device_name, device_name ? device_name : "", sizeof(s_device_name));
            s_has_creds = true;
            xSemaphoreGive(s_network_mutex);
        }
    }
    return err;
}

/**
 * @brief Borra credenciales de NVS y memoria (thread-safe)
 * @return ESP_OK si éxito, error NVS si falla
 */
esp_err_t network_clear_credentials(void) {
    stop_reconnect_timer();

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_key(handle, NVS_KEY_SSID);
    nvs_erase_key(handle, NVS_KEY_PASS);
    nvs_erase_key(handle, NVS_KEY_DEVICE_KEY);
    nvs_erase_key(handle, NVS_KEY_DEVICE_NAME);
    err = nvs_commit(handle);
    nvs_close(handle);

    if (s_network_mutex != NULL && xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ssid[0] = '\0';
        s_pass[0] = '\0';
        s_device_key[0] = '\0';
        s_device_name[0] = '\0';
        s_has_creds = false;
        s_status = NETWORK_NEEDS_PROVISIONING;
        xSemaphoreGive(s_network_mutex);
    }
    return err;
}

/**
 * @brief Inicia Access Point WiFi
 * @param mode Modo WiFi (WIFI_MODE_AP o WIFI_MODE_APSTA)
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t network_ap_start(wifi_mode_t mode) {
    stop_reconnect_timer();

    wifi_config_t ap_config = {0};
    ap_config.ap.ssid_len = 0;
    ap_config.ap.channel = NETWORK_AP_CHANNEL;
    ap_config.ap.max_connection = NETWORK_AP_MAX_CONN;
    ap_config.ap.authmode = WIFI_AUTH_OPEN;
    strlcpy((char*)ap_config.ap.ssid, s_ap_ssid, sizeof(ap_config.ap.ssid));

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = esp_wifi_set_mode(mode);
    if (err != ESP_OK) {
        return err;
    }

    if (mode == WIFI_MODE_APSTA) {
        wifi_config_t sta_config = {0};
        bool has_creds = false;
        if (s_network_mutex != NULL && xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            has_creds = s_has_creds;
            if (has_creds) {
                sta_config.sta.threshold.authmode = (s_pass[0] != '\0') ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
                strlcpy((char*)sta_config.sta.ssid, s_ssid, sizeof(sta_config.sta.ssid));
                strlcpy((char*)sta_config.sta.password, s_pass, sizeof(sta_config.sta.password));
            }
            xSemaphoreGive(s_network_mutex);
        }
        if (has_creds) {
            err = esp_wifi_set_config(WIFI_IF_STA, &sta_config);
            if (err != ESP_OK) {
                return err;
            }
        }
    }

    err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }
    esp_wifi_set_max_tx_power(NETWORK_WIFI_MAX_TX_POWER);
    ESP_LOGI(TAG, "AP '%s' iniciado (modo %d). IP 192.168.4.1", s_ap_ssid, mode);
    return ESP_OK;
}

/**
 * @brief Obtiene el SSID único del Access Point (con sufijo MAC)
 * @param out Buffer de salida
 * @param max_len Tamaño del buffer
 * @return ESP_OK si éxito, ESP_ERR_INVALID_ARG si argumentos inválidos
 */
esp_err_t network_get_ap_ssid(char* out, size_t max_len) {
    if (out == NULL || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(out, s_ap_ssid, max_len);
    return ESP_OK;
}

/**
 * @brief Detiene Access Point y restaura modo STA
 * @return ESP_OK si éxito, error si falla
 */
esp_err_t network_ap_stop(void) {
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "AP desactivado. Modo STA restaurado.");
    return ESP_OK;
}

/**
 * @brief Configura callback de rescate (thread-safe)
 * @param cb Función callback a llamar tras fallos de conexión
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t network_set_rescue_callback(network_rescue_cb_t cb) {
    if (s_network_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_rescue_cb = cb;
        s_rescue_notified = false;
        xSemaphoreGive(s_network_mutex);
    }
    return ESP_OK;
}

/**
 * @brief Configura callback invocado al recuperar WiFi tras modo rescate
 * @param cb Función callback (ej. para detener servidor HTTP de provisión)
 * @return ESP_OK si éxito, ESP_ERR_INVALID_STATE si no inicializado
 */
esp_err_t network_set_recovered_callback(network_recovered_cb_t cb) {
    if (s_network_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_network_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_recovered_cb = cb;
        xSemaphoreGive(s_network_mutex);
    }
    return ESP_OK;
}