// Прошивка по сети (OTA). Приём образа потоком в свободный OTA-раздел (ota_0/ota_1 таблицы partitions.csv; раздел
// storage с историей не затрагивается), проверка заголовка до записи (ota_check.h), полная проверка образа в
// esp_ota_end, переключение загрузки, перезагрузка через 2 с.
// Откат обязателен; новый образ подтверждается по живости (своя задача, поток httpd, круг задачи связи, режим клиента
// домашней сети), иначе по сроку — откат. На время проверки сторожевой таймер задач перезагружает плату, чтобы
// зависший образ откатился без снятия питания; OTA-запросы в это время получают 503, повторный приём после принятого
// образа — 409, вне режима клиента домашней сети — отказ.
// Пароля нет: /api/ota открыта всем в сети платы.
#include "ota_update.h"
#include "ota_check.h"
#include "net_config.h"
#include "radex_link.h"
#include <stdio.h>
#include <string.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>/* Паника сторожевого таймера на время проверки образа */
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "sdkconfig.h"

#if !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "OTA требует отката: CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y (sdkconfig.defaults). Старый sdkconfig держит явное «is not set»: включите в idf.py menuconfig (Bootloader config -> Application Rollback -> Enable app rollback support) или пересоздайте sdkconfig"
#endif

// Метка варианта в образе; читается принимающей прошивкой по смещению OTA_VAR_OFF.
// Ссылка из CMakeLists (-u) не даёт линковщику выбросить секцию.
const __attribute__((section(".rodata_custom_desc"), used)) ota_variant_desc_t radex_variant_desc = {
    OTA_VAR_MAGIC,
#if CONFIG_RADEX_VARIANT_USB
    "usb"
#else
    "ble"
#endif
};
static const char *TAG = "ota";

#define OTA_BUF 4096
#define OTA_RECV_TIMEOUTS 5      // таймаутов приёма ПОДРЯД, после которых загрузка обрывается
#define OTA_HEALTH_TICK_MS 5000

static esp_timer_handle_t s_restart_timer;
static httpd_handle_t s_httpd;            // веб-сервер с полным набором обработчиков (ota_health_httpd)
static int32_t s_beat[2] = { -1, -1 };    // секунды работы последней отметки: [0] — поток httpd, [1] — задача связи
static volatile bool s_pending;           // первый запуск образа после прошивки по сети, ждёт подтверждения
static bool s_ota_done;                   // образ принят, загрузка переключена, ждём перезагрузки (F6)

static int64_t ota_up_s(void)
{
    return esp_timer_get_time() / 1000000;
}

// Клиент домашней сети с подключением — единственный режим, в котором новый образ может быть подтверждён.
static bool ota_sta_ok(void)
{
    return wifi_manager_mode() == NET_MODE_STA && wifi_is_connected();
}

static void ota_send(httpd_req_t *req, const char *status, const char *msg)
{
    char b[400];
    bool ok = strcmp(status, "200 OK") == 0;
    snprintf(b, sizeof(b), "{\"ok\":%s,\"%s\":\"%s\"}", ok ? "true" : "false", ok ? "message" : "error", msg);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, b);
}

// Отказ (R6): небольшое тело — ответ и ESP_OK, остаток дочитывает httpd (httpd_req_delete), соединение живо; большое —
// «Connection: close» и ESP_FAIL: httpd закрывает сокет, не дочитывая мегабайты.
static esp_err_t ota_reject(httpd_req_t *req, const char *status, const char *msg)
{
    bool drain = ota_reject_drain(req->content_len);
    if (!drain) httpd_resp_set_hdr(req, "Connection", "close");
    ota_send(req, status, msg);
    return drain ? ESP_OK : ESP_FAIL;
}

static void ota_restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

// Чтение Content-Type запроса для ota_req_type_ok (ota_check.h): 0 — значение прочитано целиком.
static int ota_ct_get(void *ctx, char *buf, size_t n)
{
    return httpd_req_get_hdr_value_str((httpd_req_t *)ctx, "Content-Type", buf, n) == ESP_OK ? 0 : 1;
}

/* Один писатель OTA-раздела: ручная загрузка (поток httpd) и обновление с GitHub (ota_github.c, своя задача). */
static bool s_busy;

bool ota_try_claim(void) { return !__atomic_exchange_n(&s_busy, true, __ATOMIC_ACQ_REL); }
void ota_release(void) { __atomic_store_n(&s_busy, false, __ATOMIC_RELEASE); }
int  ota_gate_now(void) { return ota_gate(s_ota_done, s_pending, ota_sta_ok()); }
void ota_mark_done(void) { s_ota_done = true; }

/* POST /api/ota под замком; этот обработчик и регистрируется в веб-сервере. */
esp_err_t ota_http_locked(httpd_req_t *req)
{
    if (!ota_try_claim())
        return ota_reject(req, "409 Conflict", "идёт обновление с GitHub — дождитесь его окончания");
    esp_err_t e = ota_http_handler(req);
    ota_release();
    return e;
}

esp_err_t ota_http_handler(httpd_req_t *req)
{
    if (!ota_req_type_ok(ota_ct_get, req)) {
        return ota_reject(req, "415 Unsupported Media Type",
                          "прошивка принимается только с заголовком Content-Type: application/octet-stream (страница платы и команда curl из документации его ставят)");
    }
    int64_t now = ota_up_s();
    int g = ota_gate(s_ota_done, s_pending, ota_sta_ok());
    if (g == OTA_G_DONE) {
        return ota_reject(req, "409 Conflict", "образ уже принят, плата перезагружается — повторите после перезапуска");
    }
    if (g == OTA_G_PENDING) {
        char ra[24];
        int64_t left = OTA_HEALTH_DEADLINE_S - now;
        snprintf(ra, sizeof(ra), "%lld", (long long)(left > 5 ? left : 5));
        httpd_resp_set_hdr(req, "Retry-After", ra);
        return ota_reject(req, "503 Service Unavailable",
                          "новый образ ещё на проверке после прошивки по сети — повторите после его подтверждения или отката (Retry-After, с)");
    }
    if (g == OTA_G_NOSTA) {
        return ota_reject(req, "409 Conflict",
                          "прошивка по сети — только когда плата подключена к домашней сети: в режиме своей точки доступа новый образ не подтвердится и через 5 мин откатится");
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) return ota_reject(req, "500 Internal Server Error", "нет свободного OTA-раздела");
    const char *own = radex_variant_desc.variant;
    if (req->content_len < OTA_VAR_END || req->content_len > part->size) {
        return ota_reject(req, "400 Bad Request", ota_image_err(OTA_IMG_PROJECT, own));
    }
    // переход на другой вариант — только по ?crossgrade=; на USB-вариант — только при приборе на USB
    char q[32] = "", xg[8] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) httpd_query_key_value(q, "crossgrade", xg, sizeof(xg));
    static uint8_t buf[OTA_BUF];   /* static: httpd однопоточный, на стеке 4 КБ не помещаются */
    esp_ota_handle_t h = 0;
    bool begun = false;
    size_t got = 0, fill = 0;
    int timeouts = 0;
    int64_t t0 = esp_timer_get_time();
    ESP_LOGW(TAG, "приём образа: %u Б в раздел %s", (unsigned)req->content_len, part->label);
    while (got < req->content_len) {
        size_t want = req->content_len - got;
        if (want > sizeof(buf) - fill) want = sizeof(buf) - fill;
        int r = httpd_req_recv(req, (char *)buf + fill, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= OTA_RECV_TIMEOUTS) continue;
        if (r <= 0) {
            if (begun) esp_ota_abort(h);
            ESP_LOGE(TAG, "приём образа прерван на %u из %u Б (%d)", (unsigned)got, (unsigned)req->content_len, r);
            return ESP_FAIL;
        }
        timeouts = 0;   // F7: таймауты считаются подряд
        got += (size_t)r;
        fill += (size_t)r;
        if (!begun) {
            if (fill < OTA_VAR_END) continue;
            int rc = ota_image_check_variant(buf, fill, (uint16_t)CONFIG_IDF_FIRMWARE_CHIP_ID, own, xg,
                                             radex_link_transport() == RADEX_TRANSPORT_USB);
            if (rc != OTA_IMG_OK) {
                ESP_LOGW(TAG, "образ отклонён: %s", ota_image_err(rc, own));
                return ota_reject(req, "400 Bad Request", ota_image_err(rc, own));
            }
            esp_err_t eb = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
            if (eb != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(eb));
                return ota_reject(req, "500 Internal Server Error", "не удалось начать запись образа");
            }
            begun = true;
        }
        esp_err_t ew = esp_ota_write(h, buf, fill);
        if (ew != ESP_OK) {
            esp_ota_abort(h);
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(ew));
            return ota_reject(req, "500 Internal Server Error", "ошибка записи образа во флеш");
        }
        fill = 0;
    }

    esp_err_t e = esp_ota_end(h);
    if (e == ESP_ERR_OTA_VALIDATE_FAILED) {
        ESP_LOGW(TAG, "образ не прошёл проверку esp_ota_end");
        ota_send(req, "400 Bad Request", "образ повреждён: проверка контрольной суммы не прошла, загрузка не переключена");
        return ESP_OK;
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(e));
        ota_send(req, "500 Internal Server Error", "не удалось завершить запись образа");
        return ESP_OK;
    }
    e = esp_ota_set_boot_partition(part);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(e));
        ota_send(req, "500 Internal Server Error", "не удалось переключить загрузку");
        return ESP_OK;
    }
    s_ota_done = true;
    ESP_LOGW(TAG, "образ %u Б записан в %s за %lld мс, перезагрузка через 2 с", (unsigned)got, part->label,
             (long long)((esp_timer_get_time() - t0) / 1000));
    if (!s_restart_timer) {
        esp_timer_create_args_t ta = { .callback = ota_restart_cb, .name = "ota_restart" };
        if (esp_timer_create(&ta, &s_restart_timer) != ESP_OK) s_restart_timer = NULL;
    }
    if (!s_restart_timer || esp_timer_start_once(s_restart_timer, 2000000ULL) != ESP_OK) {
        ESP_LOGE(TAG, "таймер перезагрузки не запущен — новый образ загрузится при следующем перезапуске платы");
        ota_send(req, "200 OK", "образ принят, но плата сама не перезагрузится: перезапустите её (POST /api/reboot)");
        return ESP_OK;
    }
    ota_send(req, "200 OK",
             "образ принят, перезагрузка через 2 с; новый образ подтверждается, если за 5 мин веб-сервер отвечает и плата в домашней сети, иначе плата вернётся к прежнему");
    return ESP_OK;
}

void ota_health_beat(unsigned bit)
{
    if (!s_pending) return;
    __atomic_store_n(&s_beat[bit == OTA_H_HTTPD ? 0 : 1], (int32_t)ota_up_s(), __ATOMIC_RELAXED);
}

void ota_health_httpd(httpd_handle_t h)
{
    __atomic_store_n(&s_httpd, h, __ATOMIC_RELEASE);
}

// Работа в потоке httpd: выполнилась — поток жив и разбирает свою очередь.
static void ota_httpd_work(void *arg)
{
    (void)arg;
    ota_health_beat(OTA_H_HTTPD);
}


#ifdef CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
#define OTA_TWDT_CPU0 1u
#else
#define OTA_TWDT_CPU0 0u
#endif
#ifdef CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
#define OTA_TWDT_CPU1 2u
#else
#define OTA_TWDT_CPU1 0u
#endif

// Сторожевой таймер задач в сборке без паники (CONFIG_ESP_TASK_WDT_PANIC не задан) только пишет в журнал.
// На время проверки нового образа — паника: перезагрузка, и загрузчик переводит образ «на проверке» в ABORTED и грузит
// прежний (bootloader_utility.c:394-400). После подтверждения — прежний режим. Вызывается только из app_main
// (ota_boot_check) и затем из задачи ota_health — не одновременно.
static void ota_twdt_panic(bool on)
{
#if CONFIG_ESP_TASK_WDT_INIT
    const esp_task_wdt_config_t c = { .timeout_ms = CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000,
                                      .idle_core_mask = OTA_TWDT_CPU0 | OTA_TWDT_CPU1,
                                      .trigger_panic = on };
    esp_err_t e = esp_task_wdt_reconfigure(&c);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "сторожевой таймер задач: паника %s не установлена (%s)", on ? "вкл" : "выкл", esp_err_to_name(e));
    }
#else
    (void)on;
#endif
}

// esp_ota_mark_app_invalid_rollback_and_reboot при успехе не возвращается. Вернулась — только перезагрузка,
// работающий образ не подтверждается никогда: после перезагрузки загрузчик
// переводит образ «на проверке» в ABORTED и грузит прежний (bootloader_utility.c:394-420). Отказ функции IDF значит, что
// esp_ota_check_rollback_is_possible (esp_ota_ops.c:1077-1124) не нашла второй годной записи otadata; после прошивки по USB
// так не бывает: загрузчик при первом старте пишет otadata[0] = {seq 1, VALID}, и первая OTA пишет вторую запись.
static void ota_rollback_now(void)
{
    esp_err_t e = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "откат функцией IDF не выполнен (%s) — перезагрузка: загрузчик признает негодным образ на проверке и "
                  "загрузит прежний", esp_err_to_name(e));
    esp_restart();
}

static void ota_health_task(void *arg)
{
    (void)arg;
    uint32_t confirm_errs = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(OTA_HEALTH_TICK_MS));
        httpd_handle_t h = __atomic_load_n(&s_httpd, __ATOMIC_ACQUIRE);
        if (h) (void)httpd_queue_work(h, ota_httpd_work, NULL);   // отметка придёт, если поток httpd её выполнит
        int64_t up = ota_up_s();
        int64_t hb = __atomic_load_n(&s_beat[0], __ATOMIC_RELAXED);
        int64_t lb = __atomic_load_n(&s_beat[1], __ATOMIC_RELAXED);
        net_run_mode_t mode = wifi_manager_mode();
        bool sta = ota_sta_ok();
        int v = ota_health_decide(up, hb, lb, sta);
        if (v == OTA_HV_WAIT) continue;
        if (v == OTA_HV_CONFIRM) {
            esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
            if (e == ESP_OK) {
                s_pending = false;
                ota_twdt_panic(false);
                ESP_LOGW(TAG, "новый образ подтверждён через %lld с работы (поток веб-сервера отвечает, задача выбора канала "
                              "связи крутится, плата в домашней сети), откат отменён", (long long)up);
                break;
            }
            if (confirm_errs++ % 12 == 0) {
                ESP_LOGE(TAG, "подтверждение образа не записано (%s) — повтор через %d мс", esp_err_to_name(e),
                         OTA_HEALTH_TICK_MS);
            }
            continue;
        }
        ESP_LOGE(TAG, "новый образ не подтверждён за %d с (веб-сервер: %lld с назад, задача связи: %lld с назад, режим "
                      "сети %d, подключена: %s) — откат к прежнему",
                 OTA_HEALTH_DEADLINE_S, (long long)(hb >= 0 ? up - hb : -1), (long long)(lb >= 0 ? up - lb : -1),
                 (int)mode, sta ? "да" : "нет");
        ota_rollback_now();
    }
    vTaskDelete(NULL);
}

void ota_boot_check(void)
{
    ESP_LOGW(TAG, "прошивка по сети: POST /api/ota без пароля — открыта всем в сети платы, как остальные /api/*");

    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    esp_err_t e = run ? esp_ota_get_state_partition(run, &st) : ESP_ERR_NOT_FOUND;
    ESP_LOGW(TAG, "откат после прошивки по сети: включён в сборке; работает раздел %s, состояние образа %d (%s)",
             run ? run->label : "?", (int)st, e == ESP_OK ? "прочитано" : esp_err_to_name(e));
    if (e == ESP_OK && st == ESP_OTA_IMG_NEW) {
        ESP_LOGW(TAG, "образ после прошивки по сети остался в состоянии NEW: загрузчик на плате собран без отката и проверку "
                      "образа не включил — откат не сработает; залейте factory.bin этой версии по USB");
    }
    s_pending = (e == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY);
    if (!s_pending) return;
    ota_twdt_panic(true);
    ESP_LOGW(TAG, "первый запуск образа после прошивки по сети: подтверждение по живости веб-сервера и задачи связи в "
                  "домашней сети не раньше %d с, срок %d с; до решения OTA отвечает 503, зависание задач — перезагрузка "
                  "и откат", OTA_HEALTH_MIN_UP_S, OTA_HEALTH_DEADLINE_S);
}

void ota_health_start(void)
{
    if (!s_pending) return;
    if (xTaskCreate(ota_health_task, "ota_health", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "задача подтверждения не создана (память?) — образ не подтверждается, откат к прежнему");
        ota_rollback_now();
    }
}

// Признак для /api/system (v1.14.3 — всегда true); долгая работа с флешем ждёт конца проверки образа.
bool ota_enabled(void)        { return true; }   // OTA есть в каждом образе, пароля нет
bool ota_verify_pending(void) { return s_pending; }
