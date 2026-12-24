#include <ctype.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "network.h"
#include "provision.h"

#define PROVISION_MAX_BODY 512
#define PROVISION_HTTPD_MAX_OPEN_SOCKETS 4
#define PROVISION_HTTPD_STACK 4096
#define PROVISION_RECV_MAX_TIMEOUTS 5

static const char* TAG = "PROVISION";

static httpd_handle_t s_server = NULL;

/**
 * @brief Tarea FreeRTOS para reinicio diferido del dispositivo
 *
 * Espera 1.5 segundos para permitir que la respuesta HTTP "OK" se envíe
 * completamente al cliente antes de reiniciar el ESP32 con las nuevas
 * credenciales WiFi guardadas en NVS.
 *
 * @param arg No utilizado (NULL)
 * @return void (nunca retorna, llama a esp_restart())
 */
static void delayed_restart_task(void* arg) {
    vTaskDelay(pdMS_TO_TICKS(1500)); 
    esp_restart();
    vTaskDelete(NULL); 
}

typedef enum {
    JSON_FIELD_OK = 0,
    JSON_FIELD_NOT_FOUND,
    JSON_FIELD_INVALID,
    JSON_FIELD_TOO_LONG,
} json_field_result_t;

/**
 * @brief Avanza sobre un string JSON (desde la comilla de apertura) respetando escapes
 * @return Puntero al carácter posterior a la comilla de cierre, o NULL si está truncado
 */
static const char* json_skip_string(const char* p) {
    if (p == NULL || *p != '"') {
        return NULL;
    }
    p++;
    while (*p != '\0') {
        if (*p == '\\') {
            p++;
            if (*p == '\0') {
                return NULL;
            }
        } else if (*p == '"') {
            return p + 1;
        }
        p++;
    }
    return NULL;
}

/**
 * @brief Avanza sobre un valor JSON plano (string, número, bool, null)
 */
static const char* json_skip_value(const char* p) {
    if (p == NULL) {
        return NULL;
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '"') {
        return json_skip_string(p);
    }
    int depth = 0;
    while (*p != '\0') {
        if (*p == '"') {
            p = json_skip_string(p);
            if (p == NULL) return NULL;
            continue;
        }
        if (*p == '{' || *p == '[') {
            depth++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0) return p;
            depth--;
            if (depth == 0) return p + 1;
        } else if (*p == ',' && depth == 0) {
            return p;
        }
        p++;
    }
    return p;
}

/**
 * @brief Extrae un valor string de un objeto JSON plano sin truncar ni confundir valores con claves
 *
 * @param json  String JSON completo (null-terminated)
 * @param key   Clave a buscar (sin comillas)
 * @param out   Buffer de salida
 * @param out_len Tamaño del buffer out (incluye null terminator)
 * @return JSON_FIELD_OK, JSON_FIELD_NOT_FOUND, JSON_FIELD_INVALID o JSON_FIELD_TOO_LONG
 */
static json_field_result_t json_get_string(const char* json, const char* key, char* out, size_t out_len) {
    if (json == NULL || key == NULL || out == NULL || out_len == 0) {
        return JSON_FIELD_INVALID;
    }

    size_t key_len = strlen(key);
    const char* p = json;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') {
        return JSON_FIELD_INVALID;
    }
    p++;

    while (*p != '\0') {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '}') {
            return JSON_FIELD_NOT_FOUND;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"') {
            return JSON_FIELD_INVALID;
        }

        const char* ks = p + 1;
        const char* ke = json_skip_string(p);
        if (ke == NULL) {
            return JSON_FIELD_INVALID;
        }
        size_t found_len = (size_t)((ke - 1) - ks);
        bool key_match = (found_len == key_len && strncmp(ks, key, key_len) == 0);

        p = ke;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != ':') {
            return JSON_FIELD_INVALID;
        }
        p++;
        while (*p && isspace((unsigned char)*p)) p++;

        if (!key_match) {
            p = json_skip_value(p);
            if (p == NULL) {
                return JSON_FIELD_INVALID;
            }
            continue;
        }

        if (*p != '"') {
            return JSON_FIELD_INVALID;
        }
        p++;

        size_t i = 0;
        while (*p != '\0' && *p != '"') {
            char c;
            if (*p == '\\') {
                p++;
                if (*p == '\0') {
                    return JSON_FIELD_INVALID;
                }
                switch (*p) {
                    case '"': c = '"'; break;
                    case '\\': c = '\\'; break;
                    case '/': c = '/'; break;
                    case 'n': c = '\n'; break;
                    case 'r': c = '\r'; break;
                    case 't': c = '\t'; break;
                    case 'b': c = '\b'; break;
                    case 'f': c = '\f'; break;
                    case 'u': return JSON_FIELD_INVALID;
                    default: return JSON_FIELD_INVALID;
                }
            } else {
                if ((unsigned char)*p < 0x20) {
                    return JSON_FIELD_INVALID;
                }
                c = *p;
            }

            if (i >= out_len - 1) {
                return JSON_FIELD_TOO_LONG;
            }
            out[i++] = c;
            p++;
        }

        if (*p != '"') {
            return JSON_FIELD_INVALID;
        }
        out[i] = '\0';
        return JSON_FIELD_OK;
    }

    return JSON_FIELD_INVALID;
}

static bool is_safe_device_key(const char* key) {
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
 * @brief Handler HTTP POST /configure - Provisionamiento WiFi
 */
static esp_err_t configure_handler(httpd_req_t* req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    char body[PROVISION_MAX_BODY + 1];
    char ssid[NETWORK_SSID_MAX_LEN] = "";
    char pass[NETWORK_PASS_MAX_LEN] = "";
    char device_key[NETWORK_DEVICE_KEY_MAX_LEN] = "";
    char device_name[NETWORK_DEVICE_NAME_MAX_LEN] = "";

    int total = req->content_len;
    if (total <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Cuerpo vacio");
        return ESP_OK;
    }
    if (total > PROVISION_MAX_BODY) {
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Cuerpo demasiado grande");
        return ESP_OK;
    }

    char content_type[64];
    esp_err_t hdr_err = httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type));
    if (hdr_err != ESP_OK || strstr(content_type, "application/json") == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content-Type debe ser application/json");
        return ESP_OK;
    }

    int received = 0;
    int timeouts = 0;
    while (received < total) {
        int chunk = httpd_req_recv(req, body + received, total - received);
        if (chunk == HTTPD_SOCK_ERR_TIMEOUT) {
            timeouts++;
            if (timeouts >= PROVISION_RECV_MAX_TIMEOUTS) {
                httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Timeout recibiendo cuerpo");
                return ESP_OK;
            }
            continue;
        }
        if (chunk <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Cuerpo incompleto");
            return ESP_OK;
        }
        timeouts = 0;
        received += chunk;
    }
    body[received] = '\0';

    json_field_result_t ssid_res = json_get_string(body, "ssid", ssid, sizeof(ssid));
    json_field_result_t key_res = json_get_string(body, "deviceKey", device_key, sizeof(device_key));
    if (ssid_res == JSON_FIELD_TOO_LONG || key_res == JSON_FIELD_TOO_LONG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid o deviceKey excede longitud maxima");
        return ESP_OK;
    }
    if (ssid_res != JSON_FIELD_OK || key_res != JSON_FIELD_OK ||
        ssid[0] == '\0' || !is_safe_device_key(device_key)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid y/o deviceKey invalidos o faltantes");
        return ESP_OK;
    }

    json_field_result_t pass_res = json_get_string(body, "pass", pass, sizeof(pass));
    if (pass_res == JSON_FIELD_TOO_LONG || pass_res == JSON_FIELD_INVALID) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pass invalido o demasiado largo");
        return ESP_OK;
    }

    json_field_result_t name_res = json_get_string(body, "name", device_name, sizeof(device_name));
    if (name_res == JSON_FIELD_TOO_LONG || name_res == JSON_FIELD_INVALID) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name invalido o demasiado largo");
        return ESP_OK;
    }

    esp_err_t err = network_save_credentials(ssid, pass, device_key, device_name);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Error al guardar");
        return ESP_OK;
    }

    httpd_resp_sendstr(req, "OK");
    ESP_LOGI(TAG, "Credenciales guardadas. Reiniciando en 1.5s...");

    BaseType_t task_created = xTaskCreate(delayed_restart_task, "RestartTask", 2048, NULL, 5, NULL);
    if (task_created != pdPASS) {
        ESP_LOGW(TAG, "No se pudo crear RestartTask; reiniciando desde handler...");
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_restart();
    }

    return ESP_OK;
}

/**
 * @brief Handler HTTP OPTIONS /configure - Preflight CORS
 *
 * Responde a peticiones preflight CORS del navegador antes del POST real.
 * Configura headers de acceso cross-origin y devuelve 204 No Content.
 *
 * @param req Petición HTTP entrante
 * @return ESP_OK siempre
 */
static esp_err_t options_handler(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/**
 * @brief Handler HTTP GET / - Página web de configuración
 *
 * Sirve la página HTML embebida para configurar WiFi desde navegador.
 * La página incluye formulario con campos: SSID, contraseña, Device Key, nombre equipo.
 * Al enviar, hace POST a /configure con JSON y muestra alerta de éxito.
 *
 * @param req Petición HTTP entrante
 * @return ESP_OK siempre
 */
static esp_err_t html_handler(httpd_req_t *req) {
    const char* html_page = 
        "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<style>body{font-family:sans-serif; padding:20px; background:#f4f4f9;} "
        "input, button{width:100%; padding:10px; margin:8px 0; border-radius:5px; border:1px solid #ccc; box-sizing:border-box;}"
        "button{background:#007BFF; color:white; font-weight:bold; border:none; padding:15px; margin-top:15px;}</style></head>"
        "<body><h2>Configurar Sensor</h2>"
        "<input type='text' id='s' placeholder='Nombre del WiFi (SSID)'>"
        "<input type='password' id='p' placeholder='Contrase&ntilde;a del WiFi'>"
        "<input type='text' id='k' placeholder='Device Key'>"
        "<input type='text' id='n' placeholder='Nombre del Equipo'>"
        "<button onclick='enviar()'>Guardar y Conectar</button>"
        "<script>function enviar(){"
        "var d={ssid:document.getElementById('s').value, pass:document.getElementById('p').value,"
        "deviceKey:document.getElementById('k').value, name:document.getElementById('n').value};"
        "fetch('/configure',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(d)})"
        ".then(function(r){if(r.ok){alert('Listo! El equipo se reiniciara. Ya puedes cerrar esta pagina.');}"
        "else{r.text().then(function(t){alert('Error ('+r.status+'): '+t);});}})"
        ".catch(function(){alert('Error de conexion con el equipo.');});"
        "}</script></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html_page, strlen(html_page));
    return ESP_OK;
}

/**
 * @brief Inicia el servidor HTTP de provisionamiento
 *
 * Crea e inicia el servidor httpd en el puerto 80 con configuración:
 * - max_open_sockets: 4
 * - stack_size: 4096 bytes
 * Registra 3 handlers:
 *   GET  /           -> html_handler (página web)
 *   OPTIONS /configure -> options_handler (CORS preflight)
 *   POST  /configure -> configure_handler (guarda credenciales)
 *
 * @return ESP_OK si éxito, error de httpd_start si falla
 */
esp_err_t provision_http_start(void) {
    if (s_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    httpd_cfg.max_open_sockets = PROVISION_HTTPD_MAX_OPEN_SOCKETS;
    httpd_cfg.stack_size = PROVISION_HTTPD_STACK;
    esp_err_t err = httpd_start(&s_server, &httpd_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo al iniciar servidor HTTP: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t uri_get = { .uri = "/", .method = HTTP_GET, .handler = html_handler };
    httpd_register_uri_handler(s_server, &uri_get);

    httpd_uri_t uri_options = { .uri = "/configure", .method = HTTP_OPTIONS, .handler = options_handler };
    httpd_register_uri_handler(s_server, &uri_options);

    httpd_uri_t uri_post = { .uri = "/configure", .method = HTTP_POST, .handler = configure_handler };
    httpd_register_uri_handler(s_server, &uri_post);

    ESP_LOGI(TAG, "Servidor HTTP activo en 192.168.4.1 (Web y POST)");
    return ESP_OK;
}

/**
 * @brief Detiene el servidor HTTP de provisionamiento
 *
 * Detiene el servidor httpd si está corriendo y limpia el handle global.
 *
 * @return void
 */
void provision_http_stop(void) {
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
        ESP_LOGI(TAG, "Servidor HTTP detenido.");
    }
}

/**
 * @brief Inicia el modo de provisionamiento completo (AP + HTTP)
 *
 * 1. Inicia Access Point WiFi abierto (SSID: "Alarma_Setup", canal 1, max 4 conexiones)
 * 2. Inicia servidor HTTP en 192.168.4.1 para servir página web y recibir configuración
 *
 * @return ESP_OK si éxito, error de network_ap_start o provision_http_start si falla
 */
static esp_err_t provision_start_with_mode(wifi_mode_t mode, const char* label) {
    esp_err_t err = network_ap_start(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo al iniciar AP (%s): %s", label, esp_err_to_name(err));
        return err;
    }

    err = provision_http_start();
    if (err != ESP_OK) {
        return err;
    }

    char ap_ssid[NETWORK_SSID_MAX_LEN] = NETWORK_AP_SSID;
    network_get_ap_ssid(ap_ssid, sizeof(ap_ssid));
    ESP_LOGI(TAG, "Modo %s activo: WiFi '%s' (abierta) | IP 192.168.4.1 | Web/POST",
             label, ap_ssid);
    return ESP_OK;
}

esp_err_t provision_start(void) {
    return provision_start_with_mode(WIFI_MODE_AP, "provisionamiento");
}

esp_err_t provision_start_rescue(void) {
    return provision_start_with_mode(WIFI_MODE_APSTA, "rescate");
}