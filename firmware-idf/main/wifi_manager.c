#include "net_config.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_timer.h"// fallback-таймер STA→AP
#include "nvs_flash.h"
#include "esp_http_server.h"
#include "mdns.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include <string.h>

static const char *TAG = "wifi_mgr";

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static int s_retry_count = 0;
#define MAX_RETRY 10

// STA не получила IP за FALLBACK_SEC → ребут в полевой AP.
#define FALLBACK_SEC 90

// текущий сетевой режим. Дефолт STA, устанавливается в развилке init.
static net_run_mode_t s_mode = NET_MODE_STA;

// параметры полевого AP (дефолты — из ТЗ разд. 9).
#define AP_SSID_DEFAULT "RadexGW-Outdoor"
#define AP_PASS_DEFAULT "radex-gw"
static char s_ap_ssid[WIFI_SSID_MAX] = AP_SSID_DEFAULT;
static char s_ap_pass[WIFI_PASS_MAX] = AP_PASS_DEFAULT;
static bool s_ap_pass_default = true;   // пароль AP не менялся
static bool s_ap_forced = false;        // field_ap липкий (ap_mode=1) vs fallback

static esp_timer_handle_t s_fallback_timer = NULL;

/* ---- DNS captive portal ---- */

static void dns_captive_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint8_t rx[512], tx[512];
    while (1) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, rx, sizeof(rx), 0,
                           (struct sockaddr *)&client, &clen);
        if (len < 12) continue;
        // P2-2: ниже к ответу дописываются 16 байт A-записи (off = len + 16).
        // Без этой проверки запрос длиной > sizeof(tx)-16 переполнил бы tx[].
        if (len > (int)sizeof(tx) - 16) continue;

        memcpy(tx, rx, len);
        tx[2] = 0x80 | (rx[2] & 0x79);
        tx[3] = 0x80;
        tx[6] = 0; tx[7] = 1;

        int off = len;
        tx[off++] = 0xC0; tx[off++] = 0x0C;
        tx[off++] = 0x00; tx[off++] = 0x01;
        tx[off++] = 0x00; tx[off++] = 0x01;
        tx[off++] = 0x00; tx[off++] = 0x00;
        tx[off++] = 0x00; tx[off++] = 0x3C;
        tx[off++] = 0x00; tx[off++] = 0x04;
        tx[off++] = 192;  tx[off++] = 168;
        tx[off++] = 4;    tx[off++] = 1;

        sendto(sock, tx, off, 0,
               (struct sockaddr *)&client, clen);
    }
}

/* ---- Captive setup portal HTTP (свежая плата, NET_MODE_SETUP) ---- */

static esp_err_t handle_setup_root(httpd_req_t *req)
{
    extern const uint8_t setup_html_start[] asm("_binary_setup_html_start");
    extern const uint8_t setup_html_end[]   asm("_binary_setup_html_end");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)setup_html_start,
                    setup_html_end - setup_html_start);
    return ESP_OK;
}

static esp_err_t handle_setup_scan(httpd_req_t *req)
{
    wifi_scan_config_t scan_cfg = { .show_hidden = false };
    esp_wifi_scan_start(&scan_cfg, true);

    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > 20) num = 20;

    wifi_ap_record_t *records = calloc(num, sizeof(wifi_ap_record_t));
    if (!records) {
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    esp_wifi_scan_get_ap_records(&num, records);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", (char *)records[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddNumberToObject(item, "auth", records[i].authmode);
        cJSON_AddItemToArray(arr, item);
    }
    free(records);

    char *json = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(arr);
    return ESP_OK;
}

/* ---- проверка сети прямо из портала ----
   Портал раньше сохранял сеть и сразу перезагружался: пользователь оставался на
   мёртвой странице, не зная ни адреса платы, ни того, верен ли пароль. Теперь
   плата пробует подключиться, пока точка доступа ещё жива, и отдаёт странице
   полученный IP. Перезагрузка — отложенным таймером, чтобы ответ успел уйти. */
typedef enum { SETUP_PROBE_IDLE = 0, SETUP_PROBE_RUNNING, SETUP_PROBE_OK, SETUP_PROBE_FAIL } setup_probe_state_t;
static volatile setup_probe_state_t s_probe_state = SETUP_PROBE_IDLE;
static char s_probe_ip[16] = "";
static esp_timer_handle_t s_probe_reboot_timer = NULL;

/**
 * Колбэк таймера перезагрузки после успешной настройки
 */
static void setup_probe_reboot_cb(void *arg) {
    (void)arg;
    ESP_LOGW(TAG, "настройка завершена, перезагружаюсь в рабочий режим");
    esp_restart();
}

/**
 * Обработчик событий во время проверки подключения
 */
static void setup_probe_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        if (e == NULL) return;
        snprintf(s_probe_ip, sizeof(s_probe_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_probe_state = SETUP_PROBE_OK;
        ESP_LOGI(TAG, "проверка сети: подключился, IP %s", s_probe_ip);

        if (s_probe_reboot_timer == NULL) {
            esp_timer_create_args_t timer_args = {
                .callback = setup_probe_reboot_cb,
                .arg = NULL,
                .name = "setup_reboot"
            };
            esp_err_t err = esp_timer_create(&timer_args, &s_probe_reboot_timer);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "ошибка создания таймера перезагрузки: %s", esp_err_to_name(err));
                return;
            }
        }
        esp_err_t err = esp_timer_start_once(s_probe_reboot_timer, 20000000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ошибка запуска таймера перезагрузки: %s", esp_err_to_name(err));
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        if (s_probe_state == SETUP_PROBE_RUNNING) {
            s_probe_state = SETUP_PROBE_FAIL;
            ESP_LOGW(TAG, "проверка сети: не удалось подключиться, reason=%u", (unsigned)(e ? e->reason : 0));
        }
    }
}

/**
 * Обработчик HTTP-запроса статуса проверки подключения
 */
static esp_err_t handle_setup_status(httpd_req_t *req) {
    char buf[160];
    switch (s_probe_state) {
        case SETUP_PROBE_IDLE:
            snprintf(buf, sizeof(buf), "{\"state\":\"idle\"}");
            break;
        case SETUP_PROBE_RUNNING:
            snprintf(buf, sizeof(buf), "{\"state\":\"connecting\"}");
            break;
        case SETUP_PROBE_OK:
            snprintf(buf, sizeof(buf), "{\"state\":\"ok\",\"ip\":\"%s\",\"url\":\"http://%s/\"}", s_probe_ip, s_probe_ip);
            break;
        case SETUP_PROBE_FAIL:
            snprintf(buf, sizeof(buf), "{\"state\":\"fail\"}");
            break;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/**
 * Запуск проверки подключения к Wi-Fi
 */
static void setup_probe_start(const char *ssid, const char *password) {
    if (s_probe_state == SETUP_PROBE_RUNNING) return;

    s_probe_state = SETUP_PROBE_RUNNING;
    s_probe_ip[0] = '\0';

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, setup_probe_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, setup_probe_event, NULL, NULL);

    wifi_config_t sta = {0};
    strncpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid) - 1);
    sta.sta.ssid[sizeof(sta.sta.ssid) - 1] = '\0';
    if (password != NULL) {
        strncpy((char *)sta.sta.password, password, sizeof(sta.sta.password) - 1);
        sta.sta.password[sizeof(sta.sta.password) - 1] = '\0';
    } else {
        memset(sta.sta.password, 0, sizeof(sta.sta.password));
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ошибка установки конфигурации Wi-Fi: %s", esp_err_to_name(err));
    }

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ошибка запуска подключения Wi-Fi: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "проверка сети: пробую подключиться к '%s'", ssid);
}

static esp_err_t handle_setup_connect(httpd_req_t *req)
{
    char body[256] = {0};
    int recv_len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (recv_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty");
        return ESP_FAIL;
    }
    body[recv_len] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON");
        return ESP_FAIL;
    }

    const char *ssid = cJSON_GetStringValue(
        cJSON_GetObjectItem(root, "ssid"));
    const char *pass = cJSON_GetStringValue(
        cJSON_GetObjectItem(root, "pass"));

    if (!ssid || strlen(ssid) == 0) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No SSID");
        return ESP_FAIL;
    }

    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        // пароль WiFi пишется в NVS открытым текстом. Любой с физическим доступом к плате может вычитать flash (esptool
        // read_flash 0x9000 0x6000 nvs.bin) и достать пароль строкой — шифрования нет. Это осознанный компромисс для модели
        // "доверенный домашний LAN". Единственная корректная защита — включить шифрование flash (NVS-encryption работает
        // поверх него): заготовка CONFIG_SECURE_FLASH_ENC_ENABLED + CONFIG_NVS_ENCRYPTION лежит закомментированной в
        // sdkconfig.defaults. ⚠ Необратимо (прожигает eFuse), поэтому по умолчанию выкл — это решение владельца платы, здесь не
        // трогаем.
        nvs_set_str(nvs, "pass", pass ? pass : "");
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "WiFi config saved: SSID=%s", ssid);
    }

    // пробуем подключиться СРАЗУ, не перезагружаясь. Страница опросит
    // /api/status и покажет реальный IP (или сообщит, что пароль не подошёл).
    setup_probe_start(ssid, pass);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"probe\":true}");
    return ESP_OK;
}

// из setup-портала — «Работать без роутера (полевой режим)».
// Ставит forced-флаг Outdoor и ребутит: свежая плата сразу в поле без домашней сети.
static esp_err_t handle_setup_field(httpd_req_t *req)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "ap_mode", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    ESP_LOGI(TAG, "FIELD-2c: field mode requested from setup -> reboot");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static esp_err_t handle_setup_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_sendstr(req, "");
    return ESP_OK;
}

// События точки доступа в режиме настройки. Пишутся только по событию, поэтому
// эфир лога не забивают, зато при жалобе «не подключается» сразу видно, на каком
// шаге всё встало: ассоциация, выдача адреса или клиент ушёл сам.
static void setup_ap_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *)data;
        if (e) {
            ESP_LOGI(TAG, "портал: клиент подключился, AID=%d", e->aid);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = (wifi_event_ap_stadisconnected_t *)data;
        if (e) {
            ESP_LOGW(TAG, "портал: клиент ушёл, AID=%d reason=%u", e->aid, (unsigned)e->reason);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        ip_event_ap_staipassigned_t *e = (ip_event_ap_staipassigned_t *)data;
        if (e) {
            ESP_LOGI(TAG, "портал: клиенту выдан адрес " IPSTR, IP2STR(&e->ip));
        }
    }
}

static void start_captive_portal(void)
{
    s_mode = NET_MODE_SETUP;

    esp_netif_create_default_wifi_ap();
    // STA-интерфейс нужен здесь же — иначе при проверке сети
    // не запустится DHCP-клиент и событие с адресом не придёт вовсе.
    esp_netif_create_default_wifi_sta();

    // Обработчики — до старта, чтобы не пропустить ранние события.
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
        &setup_ap_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
        &setup_ap_event_handler, NULL, NULL);

    wifi_config_t ap_config = {
        .ap = {
            .ssid = "RadexGW-Setup",
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = 4,
        }
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Setup AP: SSID=RadexGW-Setup, IP=192.168.4.1");

    xTaskCreate(dns_captive_task, "dns_captive", 4096, NULL, 5, NULL);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        const httpd_uri_t uris[] = {
            {"/",              HTTP_GET,  handle_setup_root,     NULL},
            {"/api/scan",      HTTP_GET,  handle_setup_scan,     NULL},
            {"/api/status",    HTTP_GET,  handle_setup_status,   NULL},
            {"/api/connect",   HTTP_POST, handle_setup_connect,  NULL},
            {"/api/field-mode",HTTP_POST, handle_setup_field,    NULL},
            {"/*",             HTTP_GET,  handle_setup_redirect, NULL},
        };
        for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
            httpd_register_uri_handler(server, &uris[i]);
        ESP_LOGI(TAG, "Captive portal started");
    }
}

/* ---- mDNS (radex-gw.local) ---- */

static void start_mdns(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed: %s", esp_err_to_name(err));
        return;
    }
    mdns_hostname_set("radex-gw");
    mdns_instance_name_set("Radex MR107ion Gateway");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    ESP_LOGI(TAG, "mDNS started: http://radex-gw.local/");
}

/* ---- Полевой AP (Outdoor, NET_MODE_FIELD_AP) ---- */

// подтянуть SSID/пароль AP из NVS (иначе — документированные дефолты).
static void load_ap_config(void)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t len = sizeof(s_ap_ssid);
    nvs_get_str(nvs, "ap_ssid", s_ap_ssid, &len);   // not-found → дефолт цел
    len = sizeof(s_ap_pass);
    if (nvs_get_str(nvs, "ap_pass", s_ap_pass, &len) == ESP_OK)
        s_ap_pass_default = false;
    nvs_close(nvs);
}

// полевой AP-режим. AP-only (не APSTA), полный Web UI поднимает main.c.
// DNS-hijack + mDNS здесь; captive-пробы и REST — в web_server.
static void start_field_ap(void)
{
    s_mode = NET_MODE_FIELD_AP;
    load_ap_config();

    esp_netif_create_default_wifi_ap();

    wifi_config_t ap = {
        .ap = {
            .channel        = 1,   // A10: мягкое требование (AP-only гарантирует)
            .max_connection = 4,
            .authmode = (strlen(s_ap_pass) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
        }
    };
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_ssid);
    strlcpy((char *)ap.ap.password, s_ap_pass, sizeof(ap.ap.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "FIELD-1: Outdoor AP up: SSID=%s auth=%s IP=192.168.4.1",
             s_ap_ssid, (ap.ap.authmode == WIFI_AUTH_OPEN) ? "OPEN" : "WPA2");

    xTaskCreate(dns_captive_task, "dns_captive", 4096, NULL, 5, NULL);
    start_mdns();
}

/* ---- STA fallback → полевой AP (FIELD-2a, способ A4: ребут+одноразовый флаг) ---- */

// set_fb_flag_and_reboot() удалена вместе с политикой «ребут в AP»:
// шлюз стоит стационарно и должен переподключаться, а не уходить в AP.

static void fallback_timer_cb(void *arg)
{
    (void)arg;
    // Ребут в AP по 90-с таймеру снят — см. пояснение в wifi_event_handler. Просто сообщаем и продолжаем попытки.
    if (!wifi_is_connected())
        ESP_LOGW(TAG, "STA не получила IP за %d с — продолжаю попытки без ребута", FALLBACK_SEC);
}

/* ---- STA mode ---- */

/* пауза перед переподключением — таймером, а не vTaskDelay в обработчике: обработчик выполняется в цикле
   событий по умолчанию, и пауза до 5 с задерживала все остальные события (адрес, SNTP, обработчики esp_netif). */
static esp_timer_handle_t s_reconnect_timer = NULL;

// Результат попытки — в журнал. Отказ — новая попытка тем же таймером через WIFI_RECONNECT_RETRY_MS: после отказа
// событие STA_DISCONNECTED не придёт, и без повтора плата осталась бы без сети до перезагрузки. Не повторяем, когда
// Wi-Fi не запущен или не в режиме станции (переход в точку доступа): там повтор бесполезен.
#define WIFI_RECONNECT_RETRY_MS 5000
static void wifi_reconnect_now(void)
{
    esp_err_t e = esp_wifi_connect();
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "переподключение: попытка начата (#%d)", s_retry_count);
        return;
    }
    bool again = s_reconnect_timer != NULL && e != ESP_ERR_WIFI_NOT_INIT && e != ESP_ERR_WIFI_NOT_STARTED &&
                 e != ESP_ERR_WIFI_MODE;
    ESP_LOGW(TAG, "переподключение: esp_wifi_connect вернул %s (#%d)%s", esp_err_to_name(e), s_retry_count,
             again ? ", повтор через 5 с" : "");
    if (again) esp_timer_start_once(s_reconnect_timer, (uint64_t)WIFI_RECONNECT_RETRY_MS * 1000u);
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    wifi_reconnect_now();
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        uint8_t reason = disc ? disc->reason : 0;
        ESP_LOGW(TAG, "STA disconnected reason=%u", (unsigned)reason);
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        // После MAX_RETRY попыток плата перезагружается в AP-режим. Это допустимо для полевых условий, где нет домашней сети.
        // Для стационарного шлюза ребут недопустим: он приводит к потере данных и разрыву BLE-соединения (прибор не принимает
        // новые соединения 4–6 минут). Стратегия: бесконечное переподключение с паузой, без перезагрузки.
        s_retry_count++;
        uint32_t delay_ms = (s_retry_count < 5) ? 1000 : 5000;   // не долбить эфир
        ESP_LOGW(TAG, "Reconnecting (#%d, пауза %u мс) reason=%u...",
                 s_retry_count, (unsigned)delay_ms, (unsigned)reason);
        if (s_reconnect_timer == NULL) {
            const esp_timer_create_args_t ra = { .callback = reconnect_timer_cb, .name = "wifi_reconnect" };
            if (esp_timer_create(&ra, &s_reconnect_timer) != ESP_OK) s_reconnect_timer = NULL;
        }
        if (s_reconnect_timer == NULL) {
            wifi_reconnect_now();   // таймера нет (память) — сразу, без паузы, но и без остановки цикла событий
        } else {
            esp_timer_stop(s_reconnect_timer);   // ESP_ERR_INVALID_STATE, если не был запущен, — не ошибка
            esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000u);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_count = 0;
        // STA поднялась — отменить fallback-таймер
        if (s_fallback_timer) esp_timer_stop(s_fallback_timer);
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

void wifi_manager_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // режимные флаги NVS
    uint8_t ap_mode = 0, ap_fb_once = 0;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "ap_mode", &ap_mode);
        nvs_get_u8(nvs, "ap_fb_once", &ap_fb_once);
        nvs_close(nvs);
    }

    // одноразовый fallback после неудачной STA — войти в поле, сбросить флаг.
    // Не липкий: следующий ребут снова пробует STA (FIELD-3).
    if (ap_fb_once) {
        if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_erase_key(nvs, "ap_fb_once");
            nvs_commit(nvs);
            nvs_close(nvs);
        }
        ESP_LOGW(TAG, "FIELD-2a: entering field AP (one-shot fallback)");
        s_ap_forced = false;   // это fallback, не липкий forced
        start_field_ap();
        return;
    }

    // forced Outdoor (липкий; снимается переключателем Indoor/Outdoor в UI).
    if (ap_mode) {
        ESP_LOGI(TAG, "FIELD-2b: forced Outdoor (ap_mode=1)");
        s_ap_forced = true;    // липкий forced (снимается переключателем)
        start_field_ap();
        return;
    }

    // STA-конфиг из NVS
    wifi_config_t wifi_config = {0};
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(wifi_config.sta.ssid);
        nvs_get_str(nvs, "ssid", (char *)wifi_config.sta.ssid, &len);
        len = sizeof(wifi_config.sta.password);
        nvs_get_str(nvs, "pass", (char *)wifi_config.sta.password, &len);
        nvs_close(nvs);
        ESP_LOGI(TAG, "WiFi from NVS: SSID=%s", wifi_config.sta.ssid);
    }

    if (wifi_config.sta.ssid[0] == 0) {
        ESP_LOGW(TAG, "No WiFi config, starting setup captive portal");
        start_captive_portal();
        return;
    }

    // Indoor (STA) + fallback-таймер 90с (FIELD-2a).
    esp_event_handler_instance_t inst_any, inst_got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
        &wifi_event_handler, NULL, &inst_any);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
        &wifi_event_handler, NULL, &inst_got_ip);

    esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* дефолтный для STA MIN_MODEM power save даёт джиттер ICMP/HTTP RTT
     на idle-плате почти без потерь. Trade-off: выше потребление в STA.
     Не критично для загрузки — при ошибке продолжаем на дефолтном PS. */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(NONE) failed: %s, keeping default PS",
                 esp_err_to_name(ps_err));
    } else {
        wifi_ps_type_t ps = WIFI_PS_NONE;
        if (esp_wifi_get_ps(&ps) == ESP_OK) {
            ESP_LOGI(TAG, "WiFi PS mode=%d (0=NONE)", (int)ps);
        }
    }

    start_mdns();
    s_mode = NET_MODE_STA;

    // fallback-таймер: нет IP за 90с → ребут в полевой AP
    const esp_timer_create_args_t targs = {
        .callback = fallback_timer_cb,
        .name = "wifi_fb",
    };
    if (esp_timer_create(&targs, &s_fallback_timer) == ESP_OK)
        esp_timer_start_once(s_fallback_timer, (uint64_t)FALLBACK_SEC * 1000000);

    ESP_LOGI(TAG, "WiFi STA starting, SSID=%s (fallback %ds)",
             wifi_config.sta.ssid, FALLBACK_SEC);
}

/* Ждём АДРЕС на STA-интерфейсе, а не бит события. В режиме портала wifi_event_handler не регистрируется вовсе
   (wifi_manager_init ставит его только на ветке STA), и ожидание WIFI_CONNECTED_BIT там не кончилось бы никогда —
   плата подключилась бы, а Improv отрапортовал бы отказ. */
static bool wifi_manager_provision_try(const char *ssid, const char *pass,
                                       char *ip_out, size_t ip_sz,
                                       uint32_t timeout_ms);
static bool wifi_wait_ip(char *ip_out, size_t ip_sz, uint32_t timeout_ms);

/* Сеть проверена — только теперь она попадает в NVS. Записать раньше значило бы после ближайшей перезагрузки увести
   плату в сеть, которой нет. Пароль ложится открытым текстом — тот же компромисс, что в портале
   (handle_setup_connect). */
static bool wifi_provision_commit(const char *ssid, const char *pass,
                                  char *ip_out, size_t ip_sz, uint32_t timeout_ms)
{
    if (!wifi_wait_ip(ip_out, ip_sz, timeout_ms)) {
        ESP_LOGW(TAG, "Improv: сеть «%s» не поднялась", ssid);
        return false;
    }
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        nvs_set_str(nvs, "pass", pass != NULL ? pass : "");
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "Improv: сеть «%s» принята, адрес %s", ssid, ip_out ? ip_out : "?");
    return true;
}

static bool wifi_wait_ip(char *ip_out, size_t ip_sz, uint32_t timeout_ms)
{
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (nif == NULL) return false;
    for (uint32_t waited = 0; waited < timeout_ms; waited += 250) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(nif, &info) == ESP_OK && info.ip.addr != 0) {
            if (ip_out != NULL && ip_sz > 0)
                snprintf(ip_out, ip_sz, IPSTR, IP2STR(&info.ip));
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    return false;
}

bool wifi_is_connected(void)
{
    return (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

/* шаг Б: сеть, пришедшая по Improv Serial. Обоснование и контракт —
   в net_config.h. Подключение проверяется ДО записи в NVS. */
bool wifi_manager_provision(const char *ssid, const char *pass,
                            char *ip_out, size_t ip_sz, uint32_t timeout_ms)
{
    if (ssid == NULL || ssid[0] == '\0') return false;
    if (ip_out != NULL && ip_sz > 0) ip_out[0] = '\0';
    return wifi_manager_provision_try(ssid, pass, ip_out, ip_sz, timeout_ms);
}

static bool wifi_manager_provision_try(const char *ssid, const char *pass,
                                       char *ip_out, size_t ip_sz,
                                       uint32_t timeout_ms)
{
    wifi_config_t sta = {0};
    strncpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid) - 1);
    if (pass != NULL) {
        strncpy((char *)sta.sta.password, pass, sizeof(sta.sta.password) - 1);
    }
    esp_wifi_disconnect();   /* прежнее соединение мешало бы новому конфигу */
    if (esp_wifi_set_config(WIFI_IF_STA, &sta) != ESP_OK) return false;
    if (esp_wifi_connect() != ESP_OK) return false;
    ESP_LOGI(TAG, "Improv: пробую сеть «%s»", ssid);
    return wifi_provision_commit(ssid, pass, ip_out, ip_sz, timeout_ms);
}

net_run_mode_t wifi_manager_mode(void)
{
    return s_mode;
}

bool wifi_manager_is_ap_mode(void)
{
    return s_mode != NET_MODE_STA;   // FIELD_AP или SETUP
}

int wifi_manager_ap_clients(void)
{
    if (s_mode == NET_MODE_STA) return -1;
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) return list.num;
    return 0;
}

const char *wifi_manager_ap_ssid(void)
{
    if (s_mode == NET_MODE_FIELD_AP) return s_ap_ssid;
    if (s_mode == NET_MODE_SETUP)    return "RadexGW-Setup";
    return "";
}

bool wifi_manager_ap_forced(void)
{
    return s_ap_forced;
}

bool wifi_manager_ap_pass_is_default(void)
{
    return s_ap_pass_default;
}
