#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <psa/crypto.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include "sdkconfig.h"
#include "ota_update.h"
#include "ota_check.h"
#include "net_config.h"
#include "ota_gh.h"
#include "ota_github_redirect.h"
#include "ota_github.h"

static const char *TAG = "ota_gh";

#define API_URL "https://api.github.com/repos/VibeEngineering-LLC/radex-esp32/releases/latest"
#define CMD_CHECK   (1u << 0)
#define CMD_INSTALL (1u << 1)
#define GH_BUF      (128 * 1024)

typedef struct {
    char     state[16];
    char     error[160];
    char     latest[32];
    int      newer;
    uint32_t got;
    uint32_t total;
    uint32_t size;
    int64_t  last_check_s;
} ota_gh_st_t;

static SemaphoreHandle_t s_lock;
static TaskHandle_t      s_task;
static ota_gh_st_t       s_st;

/* ---------- вспомогательные ---------- */

static void st_set(const char *state, const char *error)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strncpy(s_st.state, state, sizeof(s_st.state) - 1);
    s_st.state[sizeof(s_st.state) - 1] = '\0';
    if (error) {
        strncpy(s_st.error, error, sizeof(s_st.error) - 1);
        s_st.error[sizeof(s_st.error) - 1] = '\0';
    } else {
        s_st.error[0] = '\0';
    }
    xSemaphoreGive(s_lock);
}

static void gh_close(esp_http_client_handle_t cl)
{
    if (!cl) return;
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
}

static esp_http_client_handle_t gh_open(const char *url, int64_t *clen)
{
    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        .buffer_size       = 8192,
        .buffer_size_tx    = 4096,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) return NULL;

    esp_http_client_set_header(cl, "User-Agent", "radex-gw");
    esp_http_client_set_header(cl, "Accept", "*/*");

    int hop;
    for (hop = 0; hop <= 5; hop++) {
        if (esp_http_client_open(cl, 0) != ESP_OK) { gh_close(cl); return NULL; }
        *clen = esp_http_client_fetch_headers(cl);
        int status = esp_http_client_get_status_code(cl);
        ota_http_redirect_action_t act = ota_http_redirect_decide(status, hop, 5);
        if (act == OTA_HTTP_REDIRECT_STOP_OK)
            return cl;
        if (act == OTA_HTTP_REDIRECT_CONTINUE) {
            esp_http_client_set_redirection(cl);
            esp_http_client_close(cl);
            if (esp_http_client_get_transport_type(cl) != HTTP_TRANSPORT_OVER_SSL) {
                gh_close(cl);
                return NULL;
            }
            continue;
        }
        gh_close(cl);
        return NULL;
    }
    gh_close(cl);
    return NULL;
}

/* ---------- проверка ---------- */

static bool do_check(ota_gh_rel_t *rel)
{
    st_set("checking", NULL);

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.last_check_s = esp_timer_get_time() / 1000000;
        xSemaphoreGive(s_lock);
    }

    if (wifi_manager_mode() != NET_MODE_STA || !wifi_is_connected()) {
        st_set("error", "нет подключения к домашней сети");
        return false;
    }

    char *buf = (char *)heap_caps_malloc(GH_BUF, MALLOC_CAP_SPIRAM);
    esp_http_client_handle_t cl = NULL;
    bool ok = false;

    if (!buf) {
        st_set("error", "нет памяти для ответа");
        goto done;
    }

    int64_t clen = 0;
    cl = gh_open(API_URL, &clen);
    if (!cl) {
        st_set("error", "GitHub недоступен");
        goto done;
    }

    size_t fill = 0;
    int r;
    while ((r = esp_http_client_read(cl, buf + fill, GH_BUF - fill < 8192 ? GH_BUF - fill : 8192)) > 0) {
        fill += (size_t)r;
        if (fill >= GH_BUF) {
            st_set("error", "ответ GitHub слишком велик");
            goto done;
        }
    }
    if (r < 0) {
        st_set("error", "обрыв при чтении ответа GitHub");
        goto done;
    }
    gh_close(cl);
    cl = NULL;

    const char *project = ota_variant_base(radex_variant_desc.variant);   /* файл релиза своего варианта */
    int rc = ota_gh_parse_release(buf, fill, project, rel);
    if (rc != OTA_GH_OK) {
        st_set("error", ota_gh_err(rc, project));
        goto done;
    }

    int newer = ota_gh_is_newer(rel->tag, esp_app_get_description()->version);
    if (newer < 0) {
        st_set("error", "не разобрана версия релиза");
        goto done;
    }

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strncpy(s_st.latest, rel->tag, sizeof(s_st.latest) - 1);
        s_st.latest[sizeof(s_st.latest) - 1] = '\0';
        s_st.newer = newer;
        s_st.size  = rel->size;
        xSemaphoreGive(s_lock);
    }
    st_set("idle", NULL);
    ok = true;

done:
    if (cl)  gh_close(cl);
    if (buf) heap_caps_free(buf);

    ESP_LOGI(TAG, "heap int: free=%u min=%u largest=%u hwm=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));

    return ok;
}

/* ---------- установка ---------- */

static void do_install(void)
{
    /* 1. шлюз */
    int gate = ota_gate_now();
    if (gate != OTA_G_GO) {
        const char *msg = "неизвестная причина";
        if      (gate == OTA_G_DONE)    msg = "образ уже принят";
        else if (gate == OTA_G_PENDING) msg = "новый образ ещё на проверке";
        else if (gate == OTA_G_NOSTA)   msg = "нет домашней сети";
        st_set("error", msg);
        return;
    }

    /* 2. свежая проверка */
    ota_gh_rel_t rel;
    if (!do_check(&rel)) return;

    int newer = 0;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        newer = s_st.newer;
        xSemaphoreGive(s_lock);
    }
    if (newer != 1) {
        st_set("error", "на GitHub нет версии новее установленной");
        return;
    }

    st_set("downloading", NULL);   /* соединение с ассетом занимает секунды */

    /* 3. заявка */
    if (!ota_try_claim()) {
        st_set("error", "уже идёт другая прошивка");
        return;
    }

    /* дальше — только через fail */
    if (ota_gate_now() != OTA_G_GO) {   /* пока шла проверка, образ могли принять вручную */
        st_set("error", "плата уже приняла другой образ");
        ota_release();
        return;
    }
    const esp_partition_t *part = NULL;
    esp_http_client_handle_t cl = NULL;
    esp_ota_handle_t h = 0;
    bool begun = false;
    bool end_called = false;
    bool hash_on = false;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    static uint8_t buf[4096];

    /* 4. раздел */
    part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        st_set("error", "нет раздела для обновления");
        goto fail;
    }
    if (rel.size < OTA_HDR_MIN || rel.size > part->size) {
        st_set("error", "размер не подходит для раздела");
        goto fail;
    }

    /* 5. подключение */
    int64_t clen = 0;
    cl = gh_open(rel.url, &clen);
    if (!cl) {
        st_set("error", "GitHub недоступен");
        goto fail;
    }
    if (clen > 0 && clen != (int64_t)rel.size) {
        st_set("error", "размер файла не совпал с релизом");
        goto fail;
    }

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_st.state, sizeof(s_st.state), "downloading");
        s_st.total = rel.size;
        s_st.got   = 0;
        s_st.error[0] = '\0';
        xSemaphoreGive(s_lock);
    }

    /* 6. хэш + загрузка */
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        st_set("error", "PSA init failed");
        goto fail;
    }
    hash_on = true;

    size_t fill = 0;
    int r;
    while (fill < OTA_VAR_END) {
        r = esp_http_client_read(cl, (char *)buf + fill, 4096 - fill);
        if (r <= 0) { st_set("error", "обрыв загрузки"); goto fail; }
        fill += (size_t)r;
    }

    int irc = ota_image_check_variant(buf, fill, (uint16_t)CONFIG_IDF_FIRMWARE_CHIP_ID,
                                      radex_variant_desc.variant, NULL, false);   /* только свой вариант */
    if (irc != OTA_IMG_OK) {
        st_set("error", ota_image_err(irc, radex_variant_desc.variant));
        goto fail;
    }
    if (strncmp((const char *)buf + 48, rel.tag, 32) != 0) {   /* esp_app_desc_t.version против тега релиза */
        st_set("error", "версия внутри образа не совпала с тегом релиза");
        goto fail;
    }

    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) {
        st_set("error", "esp_ota_begin failed");
        goto fail;
    }
    begun = true;

    if (esp_ota_write(h, buf, fill) != ESP_OK) {
        st_set("error", "обрыв загрузки");
        goto fail;
    }
    psa_hash_update(&op, buf, fill);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.got = (uint32_t)fill;
        xSemaphoreGive(s_lock);
    }

    for (;;) {
        r = esp_http_client_read(cl, (char *)buf, 4096);
        if (r < 0) { st_set("error", "обрыв загрузки"); goto fail; }
        if (r == 0) break;

        if (esp_ota_write(h, buf, (size_t)r) != ESP_OK) {
            st_set("error", "обрыв загрузки");
            goto fail;
        }
        psa_hash_update(&op, buf, (size_t)r);

        if (s_lock) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_st.got += (uint32_t)r;
            bool over = (s_st.got > rel.size);
            xSemaphoreGive(s_lock);
            if (over) {
                st_set("error", "файл слишком большой");
                goto fail;
            }
        }
    }
    gh_close(cl);
    cl = NULL;

    /* 7. завершение хэша и сравнение — ДО esp_ota_end */
    {
        uint32_t got = 0;
        if (s_lock) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            got = s_st.got;
            xSemaphoreGive(s_lock);
        }
        if (got != rel.size) {
            st_set("error", "файл загружен не полностью");
            goto fail;
        }
    }

    uint8_t digest[32];
    size_t dlen = 0;
    if (psa_hash_finish(&op, digest, sizeof(digest), &dlen) != PSA_SUCCESS) {
        st_set("error", "SHA256 не завершён");
        goto fail;
    }
    hash_on = false;

    char hex[65];
    ota_gh_hex(digest, hex);
    if (strcasecmp(hex, rel.sha256) != 0) {
        st_set("error", "SHA256 не совпал, образ отброшен");
        goto fail;
    }

    /* 8. фиксация */
    end_called = true;
    if (esp_ota_end(h) != ESP_OK) {
        st_set("error", "образ не прошёл проверку");
        goto fail;
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        st_set("error", "не удалось переключить boot");
        goto fail;
    }

    ota_mark_done();
    st_set("rebooting", NULL);
    vTaskDelay(pdMS_TO_TICKS(2500));
    esp_restart();
    /* не возвращаемся */

fail:
    if (hash_on)      psa_hash_abort(&op);
    if (begun && !end_called) esp_ota_abort(h);
    if (cl)           gh_close(cl);
    ota_release();
}

/* ---------- задача ---------- */

static void gh_task(void *arg)
{
    ota_gh_rel_t rel;
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, 0xFFFFFFFF, &bits, pdMS_TO_TICKS(30000));

        if (bits & CMD_INSTALL) {
            do_install();
        } else {
            int64_t lc = -1;
            if (s_lock) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                lc = s_st.last_check_s;
                xSemaphoreGive(s_lock);
            }
            if ((bits & CMD_CHECK) ||
                (ota_gh_due(esp_timer_get_time() / 1000000, lc) &&
                 wifi_manager_mode() == NET_MODE_STA &&
                 wifi_is_connected())) {
                do_check(&rel);
            }
        }
    }
}

void ota_github_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return;

    memset(&s_st, 0, sizeof(s_st));
    strcpy(s_st.state, "idle");
    s_st.last_check_s = -1;

    if (xTaskCreate(gh_task, "ota_github", 8192, NULL, 2, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "не удалось создать задачу ota_github");
        s_task = NULL;
    }
}

/* ---------- HTTP ---------- */

static int ct_get(void *ctx, char *buf, size_t n)
{
    httpd_req_t *req = (httpd_req_t *)ctx;
    return httpd_req_get_hdr_value_str(req, "Content-Type", buf, n) == ESP_OK ? 0 : 1;
}

esp_err_t ota_gh_http_get(httpd_req_t *req)
{
    char state[16]   = "error";
    char error[160]   = "";
    char latest[32]  = "";
    int   newer      = 0;
    uint32_t got = 0, total = 0, size = 0;
    int64_t checked_ago = -1;

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strncpy(state,  s_st.state,  sizeof(state)  - 1);  state[sizeof(state)-1]  = 0;
        strncpy(error,  s_st.error,  sizeof(error)  - 1);  error[sizeof(error)-1]  = 0;
        strncpy(latest, s_st.latest, sizeof(latest) - 1);  latest[sizeof(latest)-1]= 0;
        newer  = s_st.newer;
        got    = s_st.got;
        total  = s_st.total;
        size   = s_st.size;
        if (s_st.last_check_s > 0)
            checked_ago = esp_timer_get_time() / 1000000 - s_st.last_check_s;
        xSemaphoreGive(s_lock);
    }

    char out[640];
    int len = snprintf(out, sizeof(out),
        "{\"current\":\"%s\",\"latest\":\"%s\",\"newer\":%s,"
        "\"state\":\"%s\",\"error\":\"%s\","
        "\"got\":%u,\"total\":%u,\"size\":%u,"
        "\"checked_ago\":%lld,"
        "\"int_free\":%u,\"int_largest\":%u}",
        esp_app_get_description()->version,
        latest,
        newer ? "true" : "false",
        state, error,
        (unsigned)got, (unsigned)total, (unsigned)size,
        (long long)checked_ago,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, out, (size_t)len);
}

static esp_err_t command(httpd_req_t *req, uint32_t bit)
{
    if (!ota_req_type_ok(ct_get, req)) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "415 Unsupported Media Type");
        const char *b = "{\"ok\":false,\"error\":\"нужен Content-Type: application/octet-stream\"}";
        return httpd_resp_send(req, b, (size_t)strlen(b));
    }

    if (!s_task) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "503 Service Unavailable");
        const char *b = "{\"ok\":false,\"error\":\"сервис обновлений недоступен\"}";
        return httpd_resp_send(req, b, (size_t)strlen(b));
    }

    /* блокировка на установку */
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool busy = (strcmp(s_st.state, "checking") == 0 || strcmp(s_st.state, "downloading") == 0 ||
                     strcmp(s_st.state, "rebooting")   == 0);
        if (!busy) {
            if (bit & CMD_CHECK)
                snprintf(s_st.state, sizeof(s_st.state), "checking");
            else
                snprintf(s_st.state, sizeof(s_st.state), "downloading");
            s_st.got   = 0;
            s_st.total = 0;
            s_st.error[0] = '\0';
        }
        xSemaphoreGive(s_lock);

        if (busy) {
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_status(req, "409 Conflict");
            const char *b = "{\"ok\":false,\"error\":\"плата занята, повторите позже\"}";
            return httpd_resp_send(req, b, (size_t)strlen(b));
        }
    }

    xTaskNotify(s_task, bit, eSetBits);

    httpd_resp_set_type(req, "application/json");
    const char *ok_body = "{\"ok\":true}";
    return httpd_resp_send(req, ok_body, (size_t)strlen(ok_body));
}

esp_err_t ota_gh_http_check(httpd_req_t *req)  { return command(req, CMD_CHECK);   }
esp_err_t ota_gh_http_install(httpd_req_t *req) { return command(req, CMD_INSTALL); }
