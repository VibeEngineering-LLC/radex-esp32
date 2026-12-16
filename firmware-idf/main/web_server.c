// web_server.c — HTTP-интерфейс шлюза: показания, статус, лог.
//
// Схема: httpd_start + статическая таблица uris[] + EMBED_HTML_HANDLER.
// Макрос заменён на handle_root с gzip/ETag.
// Тело обработчиков реализовано под 5 URI.
//
// max_uri_handlers рассчитывается от размера таблицы.
// Превышение лимита не вызывает ошибки, а приводит к тихому пропуску регистрации последних обработчиков.
// Необходимо держать запас и проверять лимит при добавлении.
#include "net_config.h"
#include "radex_data.h"
#include "ble_radex.h"
#include "ble_radex_journal.h"/* */
#include "radex_link.h"/* канал связи, выключатель Bluetooth */
#include "radex_archive_job.h"/* полная загрузка архива по USB */
#include "radex_archive.h"/* r2: radex_arch_parse_max */
#include "target_switch.h"/* */
#include "label_utf8.h"/* */
#include "radon_test_guard.h"/* */
#include "radex_journal_parse.h" /* RADEX_J_JSON_MAX */
#include "ha_mqtt.h"
#include "log_ring.h"
#include "narodmon.h"
#include "radon_stats.h"
#include <errno.h>
#include "poll_cycle.h"
#include "http_io_gate.h"/* полоса тяжёлых файловых запросов */
#include "ota_github.h"
#include "xlog.h"/* Э1: /api/journal.csv, поля /api/system */
#include "ota_update.h"/* POST /api/ota */
#include "hist_out.h"/* -opt1 (F2, F3): потоковая выдача истории */
#if CONFIG_RADEX_VARIANT_USB
#include "xh_it.h"
#endif
#include <nvs.h>

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <esp_heap_caps.h>
#include "net_time.h"/* источник и состояние времени */
#include <esp_wifi.h>
#if CONFIG_BT_ENABLED
#include <esp_bt.h>              // мощность передатчика BLE — спрашиваем у чипа
#endif
// поля варианта в /api/system: у USB-варианта bt_enabled нет
#if CONFIG_RADEX_VARIANT_USB
#define SYS_VARIANT_FMT "\"variant\":\"usb\","
#define SYS_VARIANT_ARG
#else
#define SYS_VARIANT_FMT "\"bt_enabled\":%s,\"variant\":\"universal\","
#define SYS_VARIANT_ARG radex_link_bt_enabled() ? "true" : "false",
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>   /* isnan в разборе истории */


static const char *TAG = "web";

/* ЕСЛИ ВЫ СОБИРАЕТЕСЬ ДОБАВИТЬ ASYNC-ОБРАБОТЧИК — СНАЧАЛА СЮДА.
   Восемь обработчиков ниже держат буферы ответа в `static char` (~30 КБ):
   handle_history, handle_log, handle_log_download, handle_stats, handle_assess,
   handle_cycle, handle_export_body, handle_history_range_body. На стеке задачи
   httpd им места нет — cfg.stack_size = 6144.
   `static` безопасен ровно по одной причине: esp_http_server обслуживает все
   соединения ОДНОЙ задачей в цикле select(), а асинхронных обработчиков в
   проекте нет (httpd_req_async_handler_begin не вызывается нигде). Два обработчика
   физически не могут идти одновременно, делить буфер не с кем. Второй httpd в
   прошивке есть (captive-портал, wifi_manager.c), но он живёт ТОЛЬКО в
   NET_MODE_SETUP, когда этот сервер не запускается вовсе (см. проверку
   wifi_manager_mode() в main.c).
   Как только появится httpd_req_async_handler_begin(), второй httpd на этих
   же обработчиках или своя задача, их дёргающая, — КАЖДЫЙ буфер станет гонкой.
   Проявится она не отказом, а перемешанными ответами: запрос увидит куски
   чужого JSON. Перед таким шагом перевести буферы на heap_caps_malloc(
   MALLOC_CAP_SPIRAM)+free (образец — handle_tests_list) либо на стек, подняв
   cfg.stack_size. Сейчас динамику не вводим намеренно: 30 КБ malloc/free на
   запрос — фрагментация ради проблемы, которой при однопоточном сервере нет.
   Это НЕ про гонку с задачей BLE — та отдельная. */

/* страница "/" — gzip уровня 9 и ETag из её содержимого (оба делает
   web/build_page.py). Несжатые 458 КБ шли одним httpd_resp_send: 9 из 10
   перезагрузок срывались, плата ~50 с не отвечала. Клиенту без gzip в
   Accept-Encoding — 406: несжатая копия стоила бы +458 КБ флеша ради пути,
   который и вешал плату, а все браузеры gzip шлют (curl — с --compressed). */
#include "http_cache.h"
#include "../web/index_etag.h"

static esp_err_t handle_root(httpd_req_t *req)
{
    extern const uint8_t gz_start[] asm("_binary_index_html_gz_start");
    extern const uint8_t gz_end[]   asm("_binary_index_html_gz_end");
    static char hdr[256];   /* static — см. выше, стек httpd 6144 */
    httpd_resp_set_hdr(req, "ETag", RADEX_PAGE_ETAG);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    /* TRUNC у If-None-Match — заголовок длиннее буфера: считаем «не совпал». */
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", hdr, sizeof(hdr)) == ESP_OK
        && etag_match(hdr, RADEX_PAGE_ETAG)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    /* TRUNC у Accept-Encoding — разбираем уцелевшее начало. */
    esp_err_t r = httpd_req_get_hdr_value_str(req, "Accept-Encoding", hdr, sizeof(hdr));
    if ((r != ESP_OK && r != ESP_ERR_HTTPD_RESULT_TRUNC) || !accept_gzip(hdr)) {
        httpd_resp_set_status(req, "406 Not Acceptable");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "gzip required (curl --compressed)");
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)gz_start, gz_end - gz_start);
}

/* GET /api/method/tables — таблицы UV(t)/Kp(t) методики.
   Нужны странице, чтобы нарисовать сужающийся доверительный интервал: UV берётся
   для длительности КАЖДОЙ точки, а не только текущей. Буфер 1 КБ с запасом:
   21 узел нормального режима + 23 ограниченного дают ~700 байт. */
static esp_err_t handle_method_tables(httpd_req_t *req)
{
    char buf[1024];
    int n = radon_stats_method_tables_json(buf, sizeof(buf));
    if (n < 0) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t handle_data(httpd_req_t *req)
{
    char buf[512];
    int n = radex_data_json(buf, sizeof(buf));
    if (n < 0 || n >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// История показаний для графика. Буфер под HIST_N точек по ~70 символов;
// отдаём одним куском — на 120 точках это ~8 КБ, дробить незачем.
static esp_err_t handle_history(httpd_req_t *req)
{
    static char buf[10240];          // static: 10 КБ на стеке httpd не поместятся   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    int n = log_ring_hist_json(buf, sizeof(buf));
    if (n < 0) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// Лог платы в браузер: канал вывода, ранее недоступный без ребутов через UART.
// * Общий фильтр пользовательского префикса имени файла — жёсткий белый список (латиница, цифры, дефис,
// подчёркивание), потому что префикс уходит прямо в HTTP-заголовок Content-Disposition: перевод строки там позволил
// бы подделать ответ целиком, кавычка — разорвать filename. Раньше цикл был вписан ОДИН раз в handle_export;
// добавляется второй потребитель (лог платы), и дублировать фильтр безопасности — конкретно ту вещь, которую нельзя
// разъехаться молча между копиями. */
static void extract_prefix(httpd_req_t *req, char *out, size_t out_sz)
{
    out[0] = 0;
    char q[160];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return;
    char raw[80];
    if (httpd_query_key_value(q, "prefix", raw, sizeof(raw)) != ESP_OK) return;
    size_t n = 0;
    for (size_t i = 0; raw[i] && n < out_sz - 1; i++) {
        char c = raw[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (ok) out[n++] = c;
    }
    out[n] = 0;
}

static esp_err_t handle_log(httpd_req_t *req)
{
    static char buf[8192];   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    int n = log_ring_dump(buf, sizeof(buf));
    if (n < 0) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, buf, n);
}

/* Требуется импорт лога с префиксом и сброс. Прежний /api/log отдавал text/plain без Content-Disposition — открывался
   прямо в вкладке браузера вместо скачивания, а имени файла не было вовсе. Здесь тот же дамп кольца, но с заголовком
   attachment и тем же префиксом, что у CSV: один набор файлов от одного прибора узнаётся по общему префиксу в имени.
   */
static esp_err_t handle_log_download(httpd_req_t *req)
{
    static char buf[8192];   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    int n = log_ring_dump(buf, sizeof(buf));
    if (n < 0) return httpd_resp_send_500(req);

    char prefix[33];
    extract_prefix(req, prefix, sizeof(prefix));
    char disp[96];
    if (prefix[0]) {
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s-radex-log.txt\"", prefix);
    } else {
        snprintf(disp, sizeof(disp), "attachment; filename=\"radex-log.txt\"");
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    return httpd_resp_send(req, buf, n);
}

/* сброс лога по кнопке. Разрушает только диагностический буфер в
   ОЗУ (не историю показаний на флеш и не настройки) — того же класса действие,
   что и «Очистить» на вкладке «Графики», подтверждение просит сама страница. */
static esp_err_t handle_log_clear(httpd_req_t *req)
{
    log_ring_clear();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ── Народмон ──────────────────────────────────
// Включение действует ТОЛЬКО на текущий сеанс работы платы: признак
// «включено» не сохраняется, любая перезагрузка возвращает выгрузку
// в выключенное состояние (см. шапку narodmon.h).
// Включение NarodMon действует только на текущий сеанс работы платы и не переживает перезагрузку
static esp_err_t handle_nm_get(httpd_req_t *req)
{
    char buf[320];
    int len = narodmon_config_json(buf, sizeof(buf));
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}

static esp_err_t handle_nm_set(httpd_req_t *req)
{
    char body[96];
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    body[ret] = '\0';

    char *sep = strchr(body, '|');
    int interval = 10;
    if (sep != NULL) {
        *sep = '\0';
        interval = atoi(sep + 1);
    }

    if (!narodmon_set_config(body, interval)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handle_nm_enable(httpd_req_t *req)
{
    char body[8];
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    body[ret] = '\0';

    bool enable = (body[0] == '1');
    bool result = narodmon_set_enabled(enable);

    /* След в журнале нужен в обе стороны: отправка данных наружу и её прекращение одинаково важны для разбора постфактум.
       пишем ПО РЕЗУЛЬТАТУ, а не по намерению. Прежняя запись утверждала «ВКЛЮЧЕНА» и тогда, когда модуль отказал
       (адрес станции не задан) — в журнале строки «Попытка включения без заданного MAC-адреса» и «выгрузка ВКЛЮЧЕНА»
       стоят подряд и противоречат друг другу. Журнал, расходящийся с состоянием, хуже отсутствующего: по нему
       разбирают постфактум, когда платы уже нет под рукой. */
    if (result) {
        ESP_LOGW(TAG, "выгрузка на narodmon.ru %s%s",
                 enable ? "ВКЛЮЧЕНА" : "выключена",
                 enable ? " (действует только до перезагрузки платы)" : "");
    } else {
        ESP_LOGW(TAG, "выгрузка на narodmon.ru НЕ %s: модуль отклонил запрос "
                      "(адрес станции не задан)",
                 enable ? "включена" : "выключена");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, result ? "{\"ok\":true}" : "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ── История и оценка соответствия ───────────
// Методика — рациональный метод (АНРИ 2025), см. шапку radon_stats.c.
// Параметры оценки для /api/stats и /api/assess — одна функция, вызовы NVS прежние. */
static void ws_assess_params(int32_t *crl_out, int32_t *ud_out, int8_t *restr_out)
{
    int32_t crl = 200; // норматив для новых и реконструированных зданий, Бк/м3 по ОА
    /* 30, а не 20: паспортные 20 % Radex — заводская спецификация при высокой
       концентрации и длительном наборе. Метрологические испытания партии бытовых
       мониторов дают до 30 % (k=2), и это значение рекомендуется брать без
       собственных данных поверки. Клампом ниже (radon_stats.c,
       "Исправляем u_d, если слишком маленькое") 20% остаётся МИНИМУМОМ приложения,
       а не запретом методики. Этот дефолт (30) НЕЗАВИСИМ от клиентского дефолта
       20% у #device-uncertainty (web/index.src.html) — тот вообще не хранится
       в NVS, это два разных числа для двух разных величин, не общий дефолт с
       переопределением. */
    int32_t ud = 30;
    int8_t restr = 0;  // режим вентиляции: 0 — обычная эксплуатация

    // Отсутствие сохранённых настроек — НОРМА, а не отказ: на чистой плате
    // пространства имён ещё нет. Прежняя версия отдавала на это 500, и вся
    // вкладка оценки была пуста до первого сохранения настроек.
    nvs_handle_t h;
    if (nvs_open("radon", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "crl", &crl);
        nvs_get_i32(h, "ud", &ud);
        nvs_get_i8(h, "restr", &restr);
        nvs_close(h);
    }
    *crl_out = crl;
    *ud_out = ud;
    *restr_out = restr;
}

static esp_err_t handle_stats(httpd_req_t *req) {
    int32_t crl, ud;
    int8_t restr;
    ws_assess_params(&crl, &ud, &restr);

    static char buf[1536];   /* static: 1.5 КБ на стеке httpd не помещаются */   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    int len = radon_stats_json(buf, sizeof(buf), (float)crl, ud / 100.0f, restr != 0);
    if (len < 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}


/* GET /api/assess?from=<эпоха>&to=<эпоха> — заключение по выбранному интервалу
   истории. Границы необязательны: ноль означает «без ограничения».
   Настройки норматива и неопределённости берутся те же, что и для /api/stats —
   иначе одно и то же измерение получало бы разные заключения. */
/* POST /api/tests/delete — удалить сохранённый замер. Тело —
   epoch замера строкой. Идущий замер плата не удаляет (см.
   radon_stats_test_delete): для него есть «Сброс» с подтверждением. */
static esp_err_t handle_test_delete(httpd_req_t *req)
{
    char body[24] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело: epoch замера");
        return ESP_FAIL;
    }

    int recv_len = httpd_req_recv(req, body, len);
    if (recv_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело: epoch замера");
        return ESP_FAIL;
    }

    body[recv_len] = '\0';
    long long start = atoll(body);
    if (start <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело: epoch замера");
        return ESP_FAIL;
    }

    if (!radon_stats_test_delete((time_t)start)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "замер не удалён: идущий замер удалять нельзя, для него есть «Сброс»");
        return ESP_FAIL;
    }

    char resp[64];
    int resp_len = snprintf(resp, sizeof(resp), "{\"ok\":true,\"start\":%lld}", (long long)start);
    if (resp_len < 0 || resp_len >= (int)sizeof(resp)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, resp_len);

    return ESP_OK;
}

/* POST /api/tests/save — «Сохранить замер». Тело — имя (может
   быть пустым). Снимает идущий замер в его файл и подписывает: у неявного
   замера файла нет, и без снимка сохранять было бы нечего. */
static esp_err_t handle_test_save(httpd_req_t *req) {
    char body[256] = {0};   /* было 40 — кириллица в UTF-8 вдвое длиннее */
    int len = req->content_len;
    if (len > 0 && len < (int)sizeof(body)) {
        int received = httpd_req_recv(req, body, len);
        if (received <= 0) {
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        body[received] = '\0';
    }

    uint32_t points = 0;
    time_t start = radon_stats_test_snapshot(&points);
    if (start <= 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "нечего сохранять: истории измерений пока нет");
        return ESP_FAIL;
    }

    radon_stats_test_label_set(start, body);

    /* имя до 48 байт UTF-8, в JSON — через radex_json_escape */
    char stored[RADEX_LABEL_MAX_BYTES + 1] = {0};
    radon_stats_test_label_get(start, stored, sizeof(stored));
    char stored_js[RADEX_LABEL_MAX_BYTES * 6 + 1];
    if (radex_json_escape(stored, stored_js, sizeof(stored_js)) < 0) stored_js[0] = '\0';

    char resp[400];
    /* time_t в IDF 64-битный — печатать %lld с явным приведением, как во всех
       остальных ответах модуля; %ld здесь роняет сборку (-Werror=format). */
    int resp_len = snprintf(resp, sizeof(resp),
                            "{\"ok\":true,\"start\":%lld,\"points\":%u,\"label\":\"%s\"}",
                            (long long)start, (unsigned)points, stored_js);
    if (resp_len < 0 || resp_len >= (int)sizeof(resp)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* POST /api/tests/label — имя сохранённого замера. Тело
   "<start>|<имя>", пустое имя после разделителя снимает имя. Формат тела такой
   же, как у остальных POST страницы (a|b), и это не стилистика: ровно на
   рассинхроне «страница шлёт JSON — обработчик разбирает a|b» три настройки не
   сохранялись месяцами. */
static esp_err_t handle_test_label(httpd_req_t *req)
{
    char body[256] = {0};   /* было 64 */
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело <start>|<имя>");
        return ESP_FAIL;
    }

    int recv_len = httpd_req_recv(req, body, len);
    if (recv_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело <start>|<имя>");
        return ESP_FAIL;
    }
    body[recv_len] = '\0';

    char *sep = strchr(body, '|');
    if (!sep) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужно тело <start>|<имя>");
        return ESP_FAIL;
    }

    *sep = '\0';
    long long start = atoll(body);
    char *label = sep + 1;

    if (start <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "start должен быть epoch замера");
        return ESP_FAIL;
    }

    if (!radon_stats_test_label_set((time_t)start, label)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "не удалось сохранить имя");
        return ESP_FAIL;
    }

    char stored[RADEX_LABEL_MAX_BYTES + 1] = {0};   /* */
    radon_stats_test_label_get((time_t)start, stored, sizeof(stored));
    char stored_js[RADEX_LABEL_MAX_BYTES * 6 + 1];
    if (radex_json_escape(stored, stored_js, sizeof(stored_js)) < 0) stored_js[0] = '\0';

    char resp[400];
    int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"start\":%lld,\"label\":\"%s\"}", start, stored_js);
    if (n < 0 || n >= (int)sizeof(resp)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

/* у оценки появился третий параметр — start. С ним заключение
   считается по файлу ОДНОГО сохранённого замера (архивная оценка уехала на
   «Графики»), без него — по интервалу общей истории, как раньше. Параметры
   взаимоисключающие: при заданном start границы from/to не применяются. */
static esp_err_t handle_assess(httpd_req_t *req)
{
    char query[128];
    char val[32];
    time_t from = 0, to = 0;
    long long start = 0;

    /* разбор ТОЛЬКО по коду возврата. httpd_query_key_value при
       отсутствии ключа не трогает val, и он остаётся со значением ПРОШЛОГО
       ключа — именно так «?start=…» без from/to получил бы чужие границы. */
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "from", val, sizeof(val)) == ESP_OK)  from  = (time_t)atoll(val);
        if (httpd_query_key_value(query, "to", val, sizeof(val)) == ESP_OK)    to    = (time_t)atoll(val);
        if (httpd_query_key_value(query, "start", val, sizeof(val)) == ESP_OK) start = atoll(val);
    }

    int32_t crl, ud;
    int8_t restr;
    ws_assess_params(&crl, &ud, &restr);

    static char buf[512];
    int len;

    if (start > 0) {
        /* from/to относятся к тому же источнику, что и start. При start>0 они отбрасываются, а поля «с»/«по» считаются по
           общей истории платы — для архивного замера это даёт пустой ответ (too_short, c=0). */
        len = radon_stats_assess_test_json(buf, sizeof(buf), (time_t)start, (float)crl, ud / 100.0f, restr != 0, from, to);
    } else {
        len = radon_stats_assess_json(buf, sizeof(buf), from, to, (float)crl, ud / 100.0f, restr != 0);
    }

    if (len < 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}


/* GET /api/cycle — определённый цикл измерений прибора. Модуль
   определения был написан, но наружу не выводился: проверить его работу на
   живых данных было НЕЧЕМ. Механизм, чью работу нельзя наблюдать, нельзя и
   принять — отсюда маршрут. */
/* журнал прибора по NUS. Чтение — только по POST /refresh, не раз в
   N кругов: параметры 0x48 не поняты, а прибор держит за сессию лишь несколько
   ATT-операций — авто-запуск рисковал бы доказанным кругом опроса. */
static esp_err_t handle_journal_get(httpd_req_t *req) {
    /* 64 записи не влезают в 4 КБ: буфер один раз из PSRAM (httpd однопоточный, см. шапку) */
    static char *buf = NULL;
    if (!buf) buf = heap_caps_malloc(RADEX_J_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    int len = ble_radex_journal_json(buf, RADEX_J_JSON_MAX);
    if (len < 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, len);
}
static esp_err_t handle_journal_refresh(httpd_req_t *req) {
    /* не чаще раза в 60 с и не во время сеанса/очереди — 429 */
    static int64_t s_last_us = 0;
    int64_t now = esp_timer_get_time();
    bool busy = ble_radex_journal_busy() || ble_radex_journal_pending();
    if (busy || (s_last_us != 0 && now - s_last_us < 60 * 1000000LL)) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        httpd_resp_set_hdr(req, "Retry-After", "60");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, busy ? "{\"accepted\":false,\"reason\":\"busy\"}"
                                            : "{\"accepted\":false,\"reason\":\"rate limit 60 s\"}");
    }
    s_last_us = now;
    ble_radex_journal_request();   /* исполнит задача BLE в паузе между кругами */
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "{\"accepted\":true,\"connected\":%s}",
                     ble_radex_connected() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* (а) предпросмотр — считает НОВЫЕ точки, ничего не пишет. */
static esp_err_t handle_journal_preview(httpd_req_t *req) {
    /* 4376 байт (sizeof, измерено) — на стек httpd
       (6144 байт) не кладём, как и остальные большие буферы файла;
       static безопасен — httpd однопоточный (см. шапку файла), гонки нет. */
    static radex_journal_t j;
    if (!ble_radex_journal_get_result(&j)) return httpd_resp_send_500(req);
    /* часы шлюза на момент ЗАВЕРШЕНИЯ сеанса (j.finished_unix),
       не на момент этого запроса — иначе задержка до клика сдвинула бы калибровку. */
    int n = radon_stats_journal_preview(&j, j.finished_unix);
    char buf[80];
    int len = snprintf(buf, sizeof(buf), "{\"ready\":%s,\"new_points\":%d}",
                       n >= 0 ? "true" : "false", n >= 0 ? n : 0);
    if (len < 0 || len >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, len);
}

/* пока новый образ на проверке после прошивки по сети, перезагрузка
   откатила бы его (загрузчик переводит PENDING_VERIFY в ABORTED при любом сбросе), а долгая перезапись истории держит
   флеш и поток httpd, живость которого — условие подтверждения. Такие запросы получают 503 с причиной и Retry-After,
   как /api/ota в том же окне. true — ответ отправлен, обработчик возвращает ESP_OK. */
static bool web_ota_refuse(httpd_req_t *req, const char *what)
{
    if (!ota_verify_pending()) return false;
    char b[320];
    int n = snprintf(b, sizeof(b), "{\"ok\":false,\"ota_pending\":true,\"error\":\"%s: новый образ на проверке после "
                     "прошивки по сети (до 5 мин) — повторите после его подтверждения\"}", what);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_hdr(req, "Retry-After", "60");
    httpd_resp_set_type(req, "application/json");
    if (n < 0 || n >= (int)sizeof(b)) httpd_resp_sendstr(req, "{\"ok\":false,\"ota_pending\":true}");
    else httpd_resp_send(req, b, n);
    return true;
}
/* (б) сохранение — отдельная явная кнопка: запись в историю необратима,
   автоматически после чтения журнала не делается. */
static esp_err_t handle_journal_save(httpd_req_t *req) {
    static radex_journal_t j;   /* см. handle_journal_preview */
    if (web_ota_refuse(req, "сохранение журнала")) return ESP_OK;   /* (3.4) */
    if (!ble_radex_journal_get_result(&j)) return httpd_resp_send_500(req);
    /* r4: пока идёт загрузка архива, история принадлежит заданию (очередь живых точек, слияние файла) — 409 */
    int n = radex_archive_busy() ? -2 : radon_stats_journal_save(&j, j.finished_unix);
    char buf[96];
    int len = snprintf(buf, sizeof(buf), "{\"ok\":%s,\"new_points_added\":%d%s}",
                       n >= 0 ? "true" : "false", n >= 0 ? n : 0, n == -2 ? ",\"busy\":true" : "");
    if (len < 0 || len >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    if (n == -2) httpd_resp_set_status(req, "409 Conflict");
    else if (n < 0) httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, len);
}

/* v1.14.0: полная загрузка архива прибора по USB в историю платы. Веб-сервер только ставит запрос и отдаёт
   состояние — чтение идёт в задаче radex_usb (radex_archive_job.c), поэтому однопоточный httpd не блокируется.
   По BLE не работает (409 usb only). Прежние /api/journal* не затронуты. */
static esp_err_t archive_reply_accepted(httpd_req_t *req, int rc)
{
    static const char *const why[] = { "ok", "busy", "usb only", "clock not synced", "journal busy" };
    char b[96];
    int n = snprintf(b, sizeof(b), "{\"accepted\":%s,\"reason\":\"%s\"}", rc == 0 ? "true" : "false",
                     why[(rc >= 0 && rc <= 4) ? rc : 1]);
    if (rc != 0) httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, b, n);
}

static esp_err_t handle_archive_get(httpd_req_t *req)
{
    char b[1024];
    int n = radex_archive_json(b, sizeof(b));
    if (n < 0 || n >= (int)sizeof(b)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, b, n);
}

static esp_err_t handle_archive_preview(httpd_req_t *req)
{
    #if CONFIG_RADEX_VARIANT_USB
    return httpd_resp_send_404(req);   /* Э2.7: предпросмотр — только BLE */
#endif
    return archive_reply_accepted(req, radex_archive_request(RADEX_ARCH_KIND_PREVIEW, 0));
}

/* POST /api/archive/start[?max=N]: N — «только последние N записей» (по умолчанию весь архив). Нечисловое или
   выходящее за 1..65536 значение, а также слишком длинная строка запроса — 400, а не «весь архив» (v1.14.0 r2). */
static esp_err_t archive_start_bad(httpd_req_t *req, const char *json)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t handle_archive_start(httpd_req_t *req)
{
    uint32_t max = 0;
    char q[64];
    if (web_ota_refuse(req, "загрузка архива")) return ESP_OK;   /* (3.4) */
    esp_err_t qe = httpd_req_get_url_query_str(req, q, sizeof(q));
    if (qe != ESP_OK && qe != ESP_ERR_NOT_FOUND) return archive_start_bad(req, "{\"accepted\":false,\"reason\":\"bad query\"}");
    /* строгий разбор (radex_arch_parse_query): любой неизвестный, повторный или усечённый параметр — 400 без запуска;
       dry без mode=replace и max вместе с mode — тоже. */
    int kind = radex_arch_parse_query(qe == ESP_OK ? q : "", &max);
    if (kind == RADEX_ARCH_Q_BAD_MAX) return archive_start_bad(req, "{\"accepted\":false,\"reason\":\"bad max\"}");
    if (kind == RADEX_ARCH_Q_BAD_MODE) return archive_start_bad(req, "{\"accepted\":false,\"reason\":\"bad mode\"}");
    int rk = kind == RADEX_ARCH_Q_REPLACE_DRY ? RADEX_ARCH_KIND_REPLACE_DRY : (kind == RADEX_ARCH_Q_REPLACE ? RADEX_ARCH_KIND_REPLACE : RADEX_ARCH_KIND_LOAD);
    #if CONFIG_RADEX_VARIANT_USB
    if (rk != RADEX_ARCH_KIND_LOAD) return httpd_resp_send_404(req);   /* Э2.7: mode=replace — только BLE */
#endif
    return archive_reply_accepted(req, radex_archive_request(rk, max));
}

static esp_err_t handle_archive_cancel(httpd_req_t *req)
{
    radex_archive_cancel();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_cycle(httpd_req_t *req) {
    static char buf[192];   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    int len = poll_cycle_json(buf, sizeof(buf));
    if (len < 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, len);
}


/* POST /api/compact — принудительное уплотнение истории. Без него правильность агрегации нельзя проверить на живых
   dанных.
   Параметры raw и hour (сутки) — необязательные, умолчания 30 и 365. */
static esp_err_t handle_compact(httpd_req_t *req) {
    #if CONFIG_RADEX_VARIANT_USB
    httpd_resp_set_status(req, "410 Gone");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"reason\":\"not needed: history is the journal\"}");   /* Э2.7 */
#endif
    if (web_ota_refuse(req, "уплотнение")) return ESP_OK;   /* (3.4) */
    uint32_t raw = 30, hour = 365;
    char query[96], val[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "raw", val, sizeof(val)) == ESP_OK)  raw  = (uint32_t)atoi(val);
        if (httpd_query_key_value(query, "hour", val, sizeof(val)) == ESP_OK) hour = (uint32_t)atoi(val);
    }
    if (hour < raw) hour = raw;      /* среднечасовые не могут кончаться раньше сырых */

    int rows = radon_stats_compact(raw, hour);
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":%s,\"rows\":%d,\"raw_days\":%u,\"hour_days\":%u}",
                     rows >= 0 ? "true" : "false", rows, (unsigned)raw, (unsigned)hour);
    if (n < 0 || n >= (int)sizeof(buf)) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* POST /api/reboot - программный перезапуск платы.
   
   esp_restart() снимает залипание BLE-контроллера, восстанавливая связь с прибором без физического доступа.
   
   esp_restart() НЕЛЬЗЯ звать прямо в обработчике: httpd_resp_send() лишь отдаёт данные сокету, доставки к этому
   моменту ещё нет - перезапуск в той
   же функции оборвал бы соединение до того, как браузер получит ответ.
   Поэтому ответ уходит первым, а перезапуск отложен на 500 мс одноразовым
   esp_timer (его callback исполняется в задаче таймеров, вне HTTP-стека). */
static void reboot_timer_cb(void *arg) {
    (void)arg;
    esp_restart();
}

static esp_err_t handle_reboot(httpd_req_t *req) {
    static esp_timer_handle_t s_reboot_timer = NULL;
    esp_err_t err;
    if (web_ota_refuse(req, "перезагрузка")) return ESP_OK;

    if (s_reboot_timer == NULL) {
        esp_timer_create_args_t timer_args = {
            .callback = reboot_timer_cb,
            .arg = NULL,
            .name = "reboot"
        };
        err = esp_timer_create(&timer_args, &s_reboot_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ошибка создания таймера перезагрузки: %s", esp_err_to_name(err));
            s_reboot_timer = NULL;
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
    }

    if (esp_timer_is_active(s_reboot_timer)) {
        esp_timer_stop(s_reboot_timer);
    }

    err = esp_timer_start_once(s_reboot_timer, 500000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ошибка запуска таймера перезагрузки: %s", esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGW(TAG, "перезагрузка по запросу с веб-страницы через 500 мс");

    httpd_resp_set_type(req, "application/json");
    static const char resp[] = "{\"ok\":true,\"delay_ms\":500}";
    return httpd_resp_send(req, resp, sizeof(resp) - 1);
}

static esp_err_t handle_stats_set(httpd_req_t *req) {
    char body[64];
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    body[ret] = '\0';

    int crl, ud, restr;
    if (sscanf(body, "%d|%d|%d", &crl, &ud, &restr) != 3) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    // Проверка диапазонов
    if (crl < 50 || crl > 1000) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (ud < 20 || ud > 50) { // Ниже 20% не рекомендуется по методике из-за межгодовых колебаний
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (restr != 0 && restr != 1) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open("radon", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    nvs_set_i32(h, "crl", crl);
    nvs_set_i32(h, "ud", ud);
    nvs_set_i8(h, "restr", restr);
    err = nvs_commit(h);
    nvs_close(h);

    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Applied settings: crl=%d ud=%d restr=%d", crl, ud, restr);

    httpd_resp_send(req, "{\"ok\":true}", -1);
    return ESP_OK;
}

/* состояние службы времени и её настройка. GET отдаёт всё, что
   нужно человеку, чтобы понять, доверять ли меткам истории: синхронизировано ли
   время, откуда оно взято и какое сейчас по местному поясу. */
extern const char *net_time_ntp_host(void);
extern const char *net_time_tz(void);
extern void net_time_load_config(void);

static esp_err_t handle_ntp_get(httpd_req_t *req) {
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);

    const char *src = "нет";
    switch (net_time_source()) {
        case TIME_SRC_SNTP:    src = "NTP"; break;
        case TIME_SRC_BROWSER: src = "браузер"; break;
        case TIME_SRC_MANUAL:  src = "вручную"; break;
        default: break;
    }

    char buf[288];
    int n = snprintf(buf, sizeof(buf),
        "{\"host\":\"%s\",\"tz\":\"%s\",\"synced\":%s,\"source\":\"%s\","
        "\"now\":%lld,\"local\":\"%s\"}",
        net_time_ntp_host(), net_time_tz(),
        net_time_sntp_synced() ? "true" : "false", src,
        (long long) now, stamp);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, n);
    return ESP_OK;
}

static esp_err_t handle_ntp_set(httpd_req_t *req) {
    char body[128];
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[ret] = 0;

    /* Формат «host|tz». Пустой host запрещён: без сервера служба молча
       перестала бы синхронизироваться, а на странице выглядела бы настроенной. */
    char host[64] = {0}, tz[48] = {0};
    const char *bar = strchr(body, '|');
    if (!bar || bar == body) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, "{\"ok\":false,\"err\":\"host\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    size_t hl = (size_t)(bar - body);
    if (hl >= sizeof(host)) hl = sizeof(host) - 1;
    memcpy(host, body, hl);
    strncpy(tz, bar + 1, sizeof(tz) - 1);

    nvs_handle_t h;
    if (nvs_open("radon", NVS_READWRITE, &h) != ESP_OK) { httpd_resp_send_500(req); return ESP_FAIL; }
    nvs_set_str(h, "ntp_host", host);
    nvs_set_str(h, "tz", tz[0] ? tz : "UTC0");
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) { httpd_resp_send_500(req); return ESP_FAIL; }

    /* Пояс применяем сразу — он не требует перезапуска сети. Сервер NTP
       подхватится при следующем старте: менять его на лету значит гасить
       работающую службу ради настройки, которая меняется раз в жизни. */
    net_time_load_config();
    setenv("TZ", tz[0] ? tz : "UTC0", 1);
    tzset();

    ESP_LOGI(TAG, "NTP: сервер=%s пояс=%s", host, tz);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"restart_needed\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ручной ввод времени пользователем. Формат тела — десятичный
   epoch (секунды UTC) или ISO "YYYY-MM-DDTHH:MM:SS" в местном поясе платы.
   После установки времени будим задачу time_sync — записи, накопленные
   до синхронизации с относительными метками, разово получают реальный epoch и
   входят в историю на общих основаниях.
   Guard net_time_should_accept() уже отбрасывает манипуляции при активном SNTP:
   война источников времени приводит к скачкам меток. */
static esp_err_t handle_time_set(httpd_req_t *req) {
    char body[64];
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[ret] = 0;

    time_t new_time = 0;
    /* Первая попытка — десятичный epoch. Простой формат, годится и для полей
       и для скриптов. */
    char *end = NULL;
    long long v = strtoll(body, &end, 10);
    if (end != body && v > 1700000000LL && v < 4000000000LL) {
        new_time = (time_t)v;
    } else {
        /* Вторая попытка — ISO "YYYY-MM-DDTHH:MM:SS" в местном поясе.
           datetime-local в браузере отдаёт ровно этот формат. */
        struct tm tm = {0};
        int y, mo, d, hh, mm, ss = 0;
        int got = sscanf(body, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mm, &ss);
        if (got >= 5 && y >= 2024) {
            tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
            tm.tm_hour = hh; tm.tm_min = mm; tm.tm_sec = ss;
            tm.tm_isdst = -1;
            new_time = mktime(&tm);
        }
    }
    if (new_time <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false,\"err\":\"bad_time\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    /* Отклоняем при активном SNTP: два источника времени, идущих независимо,
       гарантированно расходятся. Ручное значение имеет смысл только пока
       автосинхронизация не сработала. */
    time_t before = time(NULL);
    int64_t dt = (int64_t)llabs((long long)new_time - (long long)before);
    if (!net_time_should_accept(net_time_sntp_synced(), true, dt)) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false,\"err\":\"sntp_active\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    struct timeval tv = { .tv_sec = new_time, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    net_time_set_source(TIME_SRC_MANUAL);

    /* Перенос меток истории выполняется задачей time_sync (main.c) после SNTP: обработчик только будит её и сразу
       отвечает. Ранее файл истории переписывался в потоке веб-сервера, блокируя его на время переписи (риск отката
       исправного образа после OTA). */
    net_time_rebase_kick();
    ESP_LOGI(TAG, "Ручной ввод времени: %lld, перенос меток истории поручен задаче time_sync", (long long)new_time);

    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"time\":%lld,\"rebased\":\"queued\"}", (long long)new_time);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* 172: тело вынесено в отдельную функцию НАМЕРЕННО. Обёртка ниже
   берёт gate и мьютекс и отпускает их ровно один раз, каким бы из своих
   ветвлений тело ни вышло. Разложить enter/leave по всем return'ам тела было
   бы тем же самым лишь до первой новой ветки: забытый leave навсегда закрывает
   тяжёлую полосу для ВСЕХ запросов, и проявляется это не сразу. */
/* -opt1 (F2, F3): отправка куска ответа для hist_out.h; 0 — отправлено */
static int ws_send_chunk(void *ctx, const char *b, size_t n)
{
    return httpd_resp_send_chunk((httpd_req_t *)ctx, b, (ssize_t)n) == ESP_OK ? 0 : 1;
}

static esp_err_t handle_export_body(httpd_req_t *req, uint32_t gen0) {
    const char *fname = radon_stats_file();
    FILE *f = radon_stats_hist_fopen(fname);
    if (!f) {
        if (errno == ENOENT && radon_stats_mount_error() == 0) {   /* 404 — только при подтверждённом отсутствии файла */
            httpd_resp_send_404(req);
            httpd_resp_send(req, "история пока пуста", -1);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "выгрузка: история не открылась (errno %d, монтирование %d)", errno, radon_stats_mount_error());
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_send(req, "хранилище истории недоступно", -1);
        return ESP_OK;
    }

    /* имя файла начинается с пользовательского префикса — на одном
       компьютере оказываются выгрузки с нескольких приборов и за разные периоды,
       и десяток одинаковых radon-history.csv различить нельзя.
       
       Префикс уходит прямо в HTTP-заголовок, поэтому фильтруется жёстко и по
       БЕЛОМУ списку: латиница, цифры, дефис и подчёркивание. Всё остальное —
       кириллица, пробелы, точки, кавычки — отбрасывается. Причина не в
       придирчивости: перевод строки в заголовке позволил бы подделать ответ
       целиком (инъекция заголовка), а кавычка — разорвать filename. Длина
       ограничена 32 символами. */
    char prefix[33];
    extract_prefix(req, prefix, sizeof(prefix));

    char disp[96];
    if (prefix[0]) {
        snprintf(disp, sizeof(disp),
                 "attachment; filename=\"%s-radon-history.csv\"", prefix);
    } else {
        snprintf(disp, sizeof(disp), "attachment; filename=\"radon-history.csv\"");
    }

    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    // -opt1 (F3): блок 4 КиБ из PSRAM (вызовов отправки вчетверо меньше); не выделился — malloc, затем прежний 1 КиБ. Байты те же.
    static char chunk[1024]; /* тот же довод: стек задачи веб-сервера мал */   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    // Заголовок (8 колонок) уходит каноническим; первая строка — данные: с начала.
    size_t cap = HIST_EXPORT_BLK;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(cap);
    if (!buf) {
        buf = chunk;
        cap = sizeof(chunk);
    }
    unsigned calls = 0;
    int r = hist_export_stream(f, buf, cap, radon_stats_csv_header(), ws_send_chunk, req, &calls);
    fclose(f);
    if (buf != chunk) free(buf);
    if (r != 0) {
        // без завершающего чанка: клиент видит оборванную загрузку, а не «целый» усечённый CSV
        ESP_LOGW(TAG, "выгрузка истории оборвана: %s (отправок %u)", r == -2 ? "ошибка чтения файла" : "клиент не принял данные", calls);
        return ESP_FAIL;
    }
    // поколение сверяется ДО завершающего чанка (до opt1 — после него, и клиент сохранял склейку двух версий файла)
    if (radon_stats_generation() != gen0) {
        ESP_LOGW(TAG, "#RADEX-172: файл истории пересобран во время экспорта, ответ оборван");
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0); // завершение
}

/* Выгрузка всего файла истории — самый тяжёлый запрос платы. Ждём слот до 3 с,
   а не отказываем сразу: выгрузку запускает человек кнопкой, повторить её
   некому, и подождать секунду ему лучше, чем получить 503. */
static esp_err_t handle_export(httpd_req_t *req) {
    if (!http_io_gate_enter_wait_or_503(req, 3000)) return ESP_OK;   /* 503 уже отправлен */
    /* мьютекс здесь НЕ держим — см. подробное обоснование в
       radon_stats.h. Коротко: экспорт файла 188 КБ на RSSI -88 дБм измерен в
       ~14 с, дольше таймаута писателя, и показание терялось. Дозапись
       читателю не мешает, поэтому сверяем ПОКОЛЕНИЕ файла: если за время
       отдачи файл пересобрали (прореживание, compact, reset), ответ битый и
       его надо оборвать, а не досылать вперемешку. */
    uint32_t gen0 = radon_stats_generation();
    esp_err_t rc = handle_export_body(req, gen0);   /* -opt1 (F3): поколение сверяется в теле, до завершающего чанка */
    http_io_gate_leave();
    return rc;
}


// Управление тестом по рациональному методу.
// POST /api/test телом "start" — отметить начало теста, "finish" — завершить его (состояние, данные остаются),
// "reset" — удалить файл замера.
// Разделены намеренно: старт лишь ставит точку отсчёта и данные сохраняет, сброс уничтожает их безвозвратно.
static esp_err_t handle_test_ctl(httpd_req_t *req)
{
    char body[16] = {0};
    int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (httpd_req_recv(req, body, len) <= 0) return httpd_resp_send_500(req);
    body[len] = 0;

    bool ok = false;
    const char *err = "";
    const char *status = "400 Bad Request";
    if (strcmp(body, "start") == 0) {
        /* Явный тест уже идёт — 409, ничего не меняем. Ранее radon_stats_start_test() молча перезаписывала tstart, осиротив
           файл прежнего замера. */
        if (radon_test_start_blocked(radon_stats_test_start(), radon_stats_test_end())) {
            err = "тест уже идёт";
            status = "409 Conflict";
            ESP_LOGW(TAG, "замер по рациональному методу: старт ОТКЛОНЁН — тест уже идёт");
        } else {
            ok = radon_stats_start_test();
            if (!ok) err = "часы платы ещё не синхронизированы";
            ESP_LOGW(TAG, "замер по рациональному методу: старт %s", ok ? "принят" : "ОТКЛОНЁН");
        }
    } else if (strcmp(body, "finish") == 0) {
        /* завершение — не удаление. Ни история, ни файл замера не
           страдают: ставится отметка конца, после которой окно заключения
           перестаёт расти. Отказ возможен по трём причинам, и все три названы
           одной строкой — плата не знает, какая из них удивит человека. */
        ok = radon_stats_finish_test();
        if (!ok) err = "тест не идёт или уже завершён";
        ESP_LOGW(TAG, "завершение теста: %s", ok ? "принято" : "ОТКЛОНЕНО");
    } else if (strcmp(body, "reset") == 0) {
        ok = radon_stats_reset();
        if (!ok) err = "хранилище недоступно";
        ESP_LOGW(TAG, "история показаний СТЁРТА оператором (%s)", ok ? "успешно" : "ошибка");
    } else if (strncmp(body, "as ", 3) == 0) {   /* начало оценки по методу: "as s" или "as <эпоха>" */
        ok = radon_stats_assess_start_set(body + 3);
        if (!ok) err = "дата начала не принята";
    } else {
        err = "неизвестная команда";
    }

    /* 256, а не 128. Русский текст ошибки идёт в UTF-8 по два байта на букву: фраза в 54 знака — это 108 байт, и вместе с
       остальным JSON она переполняла прежний буфер. snprintf возвращал усечение, обработчик уходил в 500, и вместо
       внятного отказа получался «unexpected error». Длину сообщений ограничиваем и здесь, но запас буфера — вторая линия.
       */
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":%s,\"error\":\"%s\",\"start\":%lld}",
                     /* То же ЭФФЕКТИВНОЕ начало, что и в /api/stats.
                        После «Сброса» явная отметка снята, но замер продолжает идти по накопленной истории — вернуть
                        здесь 0 значило бы отдать странице «замер не начат», расходящееся с /api/stats уже в следующем
                        её тике. */
                     ok ? "true" : "false", err, (long long) radon_stats_test_start_eff());
    if (n < 0 || n >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    if (!ok) httpd_resp_set_status(req, status);   /* 409 для «тест уже идёт», иначе 400 */
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"/* esp_read_mac для MAC платы */
#include <stdio.h>
#include <string.h>
#include <time.h>


/* 172: тело + обёртка, довод тот же, что у handle_export. Здесь ветвлений с ранним return четыре (файл не открылся
   дважды, пустой интервал, успех) — ровно тот случай, где ручная расстановка leave отказывает. */
static esp_err_t handle_history_range_body(httpd_req_t *req, uint32_t gen0)
{
    // Буфер для строки из файла (128 байт)
#if !CONFIG_RADEX_VARIANT_USB
    static char line[128];   /* static безопасен только пока httpd однопоточный, см. шапку файла */
#endif
    
    /* Параметры запроса. Разбор ОБЯЗАН идти по коду возврата, а не по длине
       буфера, и в СВОЙ буфер, а не в общий с чтением файла. При запросе «?from=…&max=300»
       отсутствующий параметр оставлял в статическом буфере значение от ПРОШЛОГО запроса,
       from становился меткой последнего измерения — и обработчик отдавал одну
       запись из двадцати семи, а график на странице оставался пустым.
       Тип long long, а не int: метка эпохи перестанет помещаться в int в 2038. */
    char query_str[128];
    char val[32];
    long long from = 0;
    long long to = 0;
    int max = 300;

    if (httpd_req_get_url_query_str(req, query_str, sizeof(query_str)) == ESP_OK) {
        if (httpd_query_key_value(query_str, "from", val, sizeof(val)) == ESP_OK) {
            from = atoll(val);
            if (from < 0) from = 0;
        }
        if (httpd_query_key_value(query_str, "to", val, sizeof(val)) == ESP_OK) {
            to = atoll(val);
            if (to < 0) to = 0;
        }
        if (httpd_query_key_value(query_str, "max", val, sizeof(val)) == ESP_OK) {
            max = atoi(val);
            if (max < 50) max = 50;
            if (max > 1000) max = 1000;
        }
    }
    
    // Открываем файл
#if CONFIG_RADEX_VARIANT_USB
    xhs_t it;
    bool f = xh_it_open(radon_stats_file(), from, to == 0 ? INT64_MAX : to, &it);   /* false + errno — как NULL у fopen */
#else
    FILE *f = radon_stats_hist_fopen(radon_stats_file());
#endif
    if (!f && (errno != ENOENT || radon_stats_mount_error() != 0)) {   /* отказ открытия — не «пусто» */
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"error\":\"storage_unavailable\"}", -1);
    }
    if (!f) {
        // Файл не существует или не открылся — возвращаем пустой ответ
        static char empty_resp[] = "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}";
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, empty_resp, strlen(empty_resp));
    }
    // первый проход — rows (строки файла в интервале) и total (сумма весов); логика — hist_out.h
    long total = 0;
    hstat_t hst;   /* все числа окна — по всем строкам интервала, а не по прореженным точкам */
#if CONFIG_RADEX_VARIANT_USB
    int rows = hist_range_count_it_m(xh_it_next, &it, from, to, &total, &hst);
#else
    int rows = hist_range_count_m(f, line, sizeof(line), radon_csv_parse, from, to, &total, &hst);
    fclose(f);
#endif
    if (rows < 0) {
        // ошибка чтения — обрыв без ответа, а не «целый» JSON с заниженным rows
        ESP_LOGW(TAG, "график: ошибка чтения файла истории (первый проход), ответ оборван");
        return ESP_FAIL;
    }
    if (rows == 0) {
        // Если нет подходящих строк, возвращаем пустой ответ
        static char empty_resp[] = "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}";
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, empty_resp, strlen(empty_resp));
    }
    int step = hist_range_step(rows, max);   // шаг прореживания — по СТРОКАМ
#if CONFIG_RADEX_VARIANT_USB
    f = xh_it_open(radon_stats_file(), from, to == 0 ? INT64_MAX : to, &it);
#else
    f = radon_stats_hist_fopen(radon_stats_file());
#endif
    if (!f && (errno != ENOENT || radon_stats_mount_error() != 0)) {   /* отказ открытия — не «пусто» */
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"error\":\"storage_unavailable\"}", -1);
    }
    if (!f) {
        // Файл не существует или не открылся — возвращаем пустой ответ
        static char empty_resp[] = "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}";
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, empty_resp, strlen(empty_resp));
    }
    // -opt1 (F2): точки копятся в буфере 1 КиБ и уходят пачками (до opt1 — по два вызова отправки на точку); каждая
    // отправка проверяется
    static char chunk[1024];   /* static безопасен только пока httpd однопоточный, см. шапку файла */
    static char pt[384];       /* точка с запятой ~110 Б; заголовок со статистикой окна ~230 Б */
    hout_t o;
    hout_init(&o, ws_send_chunk, req, chunk, sizeof(chunk));
    o.st = hst;
    httpd_resp_set_type(req, "application/json");
#if CONFIG_RADEX_VARIANT_USB
    int sent = hist_range_emit_it(xh_it_next, &it, from, to, max, rows, total, step, &o, pt, sizeof(pt));
#else
    int sent = hist_range_emit(f, line, sizeof(line), radon_csv_parse, from, to, max, rows, total, step, &o, pt, sizeof(pt));
    fclose(f);
#endif
    if (sent < 0) {
        // ошибка чтения второго прохода (-2) обрывает ответ так же, как отказ отправки — без закрытия JSON
        ESP_LOGW(TAG, "график: %s (отправок %u), ответ оборван", sent == -2 ? "ошибка чтения файла" : "клиент не принял данные", o.calls);
        return ESP_FAIL;
    }
    // поколение — ДО закрытия JSON и завершающего чанка: при пересборке файла ответ обрывается, а не приходит «целым».
    // если накопитель уже отправил часть (ответ длиннее 1 КиБ), клиент получает незакрытый JSON;
    // если ответ уместился в 1 КиБ, не отправлено ни байта — ESP_FAIL, httpd закрывает соединение без статуса и тела.
    // Для страницы оба случая — отказ запроса (test/host/test_ws_out.c проверяет оба).
    if (radon_stats_generation() != gen0) {
        ESP_LOGW(TAG, "#RADEX-172: файл пересобран во время выдачи графика");
        return ESP_FAIL;
    }
    // n — в конце: до выдачи число отданных точек неизвестно
    if (hist_range_tail(&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);   // завершающий NULL-чанк
}

/* Запрос графика — интерактивный: страница дёргает его при каждой смене
   диапазона. Ждём слот дольше, чем у export (5 с): мгновенный 503 здесь
   означает пустой график у человека, который ничего плохого не сделал —
   просто в этот момент кто-то качал историю. */
static esp_err_t handle_history_range(httpd_req_t *req)
{
    if (!http_io_gate_enter_wait_or_503(req, 5000)) return ESP_OK;   /* 503 уже отправлен */
    /* Мьютекс не держим — довод тот же, что у handle_export. Согласованность
       ответа обеспечена отсечкой sent >= total внутри тела, а пересборку файла
       ловим по поколению. */
    uint32_t gen0 = radon_stats_generation();
    esp_err_t rc = handle_history_range_body(req, gen0);   /* -opt1 (F2): поколение сверяется в теле, до закрытия JSON */
    http_io_gate_leave();
    return rc;
}

/* список сохранённых замеров для карточки на «Графиках». Буфер —
   из PSRAM (heap_caps_malloc), список может вырасти с числом замеров, а
   стек задачи веб-сервера уже урезан (см. cfg.stack_size ниже). */
static esp_err_t handle_tests_list(httpd_req_t *req)
{
    size_t cap = 8192;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(cap);
    if (!buf) return httpd_resp_send_500(req);

    int n = radon_stats_tests_list_json(buf, cap);
    if (n < 0) { free(buf); return httpd_resp_send_500(req); }

    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_send(req, buf, n);
    free(buf);
    return e;
}

/* GET /api/tests/points?start=<epoch> — точки ОДНОГО замера, тот же формат,
   что /api/history/range (страница переиспользует парсер точек). start —
   query-параметр, не сегмент пути: остальные маршруты с параметром в этом
   проекте (history/range, assess, compact) везде принимают строку запроса,
   отдельный стиль под один маршрут заводить незачем. */
static esp_err_t handle_tests_points_body(httpd_req_t *req)
{
    char query[64], val[24];
    long long start = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "start", val, sizeof(val)) == ESP_OK) start = atoll(val);
    }
    if (start <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "нужен ?start=<epoch>");

    char tf[48];
    radon_stats_test_file((time_t)start, tf, sizeof(tf));
    FILE *chk = tf[0] ? radon_stats_hist_fopen(tf) : NULL;
    if (!chk) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "замер не найден");
    fclose(chk);
    /* 32 КБ хватало на замеры в несколько десятков точек,
       но radon_stats_test_points_json отдаёт ДО RADON_TEST_POINTS_MAX = 1000
       точек, а одна точка в JSON — ~70 байт: годовой импортированный замер
       (8449 измерений → 1000 прореженных) не влезал, функция возвращала -1,
       страница получала 500, и галочка «на графике» у такого замера была
       мёртвой. 96 КБ — с запасом на 1000 точек; буфер берётся из PSRAM
       (8 МБ свободно), на внутреннюю память не давит. */
    size_t cap = 98304;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(cap);
    if (!buf) return httpd_resp_send_500(req);

    int n = radon_stats_test_points_json((time_t)start, buf, cap);
    if (n < 0) { free(buf); return httpd_resp_send_500(req); }

    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_send(req, buf, n);
    free(buf);
    return e;
}

/* 172: тот же интерактивный класс, что history/range. Мьютекс нужен
   и сверх модульного: тело само делает fopen(tf) в обход radon_stats.c. */
static esp_err_t handle_tests_points(httpd_req_t *req)
{
    if (!http_io_gate_enter_wait_or_503(req, 5000)) return ESP_OK;
    /* Здесь мьютекс тоже не держим через отправку: тело собирает ответ целиком
       в буфер вызовом radon_stats_test_points_json(), а тот берёт мьютекс сам
       и отпускает ДО того, как байты уйдут в сеть. Держать его ещё и снаружи
       значило бы вернуть ту самую блокировку писателя на время передачи. */
    esp_err_t rc = handle_tests_points_body(req);
    http_io_gate_leave();
    return rc;
}

/* приём истории извне.
   предел поднят с 256 КБ до 1 МБ. Причина не в «побольше на всякий
   случай»: годовая выгрузка прибора с часовым шагом — 8449 точек, в нашем
   формате это 288 КБ, и она честно упиралась в прежний предел. Память от этого не растёт — тело читается потоком в буфер 1 КБ и
   сразу уходит построчно в файл; предел ограничивает только объём, который
   ляжет на флеш, а раздел storage — 2 МБ (partitions.csv). */
#define RADON_IMPORT_MAX_BYTES (1024 * 1024)

/* принято 0 строк: страница получает причину и число отклонённых строк (JSON), а не голый HTTP 500 */
static esp_err_t import_zero_reply(httpd_req_t *req, bool all_rejected, const char *errmsg)
{
    if (!all_rejected) {   /* отказ (хранилище, запись, нет строк данных) — код ошибки; 200 с rows:0 только «все строки отклонены по содержимому» */
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, errmsg);
        return ESP_FAIL;
    }
    uint32_t want = 0;
    bool part = radon_stats_import_partial(&want);   /* запись оборвалась ещё на первой строке */
    char z[200];
    int zl = snprintf(z, sizeof(z),
                      "{\"ok\":false,\"partial\":%s,\"expected\":%u,\"rejected_w\":%u,\"start\":0,\"rows\":0,\"label\":\"\"}",
                      part ? "true" : "false", (unsigned)want, (unsigned)radon_stats_import_rejected());
    if (zl < 0 || zl >= (int)sizeof(z)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, z, zl);
}
static esp_err_t handle_history_import_body(httpd_req_t *req)
{
    /* content_len у esp_http_server — size_t, поэтому «пусто» это ровно ноль,
       а не «меньше или равно нулю»: со знаковым сравнением компилятор ругается
       на заведомо ложное условие, и проверка выглядела бы работающей. */
    if (req->content_len == 0 || req->content_len > RADON_IMPORT_MAX_BYTES) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "размер тела превышает допустимый");
        return ESP_FAIL;
    }

    if (web_ota_refuse(req, "импорт")) return ESP_OK;   /* (3.4) */
    if (!radon_stats_import_begin()) {
        /* В esp_http_server кода 503 в httpd_err_code_t нет — ближайший по
           смыслу «сервер занят/не может обслужить» это 500; текст объясняет
           причину. Полосу 503 отдаёт обёртка через http_io_gate. */
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "импорт уже идёт либо хранилище недоступно");
        return ESP_FAIL;
    }

    static char rbuf[1024];
    static char lbuf[192];
    static size_t lpos = 0;

    lpos = 0; // обнуляем позицию строки перед началом

    /* Без sys/param.h макроса MIN в этом файле нет, а подключать заголовок ради
       одной строки — лишняя зависимость: берём минимум явно. */
    size_t remaining = req->content_len;
    while (remaining > 0) {
        size_t want = remaining < sizeof(rbuf) ? remaining : sizeof(rbuf);
        int recv_len = httpd_req_recv(req, rbuf, want);
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        } else if (recv_len <= 0) {
            radon_stats_import_abort();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "обрыв приёма");
            return ESP_FAIL;
        }

        for (int i = 0; i < recv_len; ++i) {
            char c = rbuf[i];
            if (c == '\r') {
                continue; // игнорируем \r
            } else if (c == '\n') {
                lbuf[lpos] = '\0';
                if (!radon_stats_import_line(lbuf)) {
                    radon_stats_import_abort();
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ошибка импорта строки");
                    return ESP_FAIL;
                }
                lpos = 0;
            } else {
                if (lpos < sizeof(lbuf) - 1) {
                    lbuf[lpos++] = c;
                }
            }
        }

        remaining -= (size_t)recv_len;
    }

    // если осталась незавершённая строка
    if (lpos > 0) {
        lbuf[lpos] = '\0';
        if (!radon_stats_import_line(lbuf)) {
            radon_stats_import_abort();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ошибка импорта строки");
            return ESP_FAIL;
        }
    }

    /* один и тот же приёмник тела обслуживает ДВА маршрута, различает
       их только фиксация. Условие ПРЯМОЕ и блочное: после этого блока идёт прежний
       путь /api/history/import, который заменяет общую историю. Инверсия с ранним
       return убила бы старый маршрут — он бы отвечал ошибкой на годный импорт. */
    if (strncmp(req->uri, "/api/tests/import", 17) == 0) {
    // Завершаем импорт как отдельный замер
    int rows = 0;
    bool all_rej = radon_stats_import_staged() == 0 && radon_stats_import_rejected() > 0;   /* до commit: он сбрасывает счётчик строк */
    time_t start = radon_stats_import_commit_as_test(&rows);
    if (start <= 0) {
        return import_zero_reply(req, all_rej, "импорт отклонён: годных строк с датой нет либо хранилище занято");
    }

    // Пытаемся извлечь метку из строки запроса
    /* страница шлёт имя encodeURIComponent — кириллица приходит %D0%.. и
       без декодирования терялась бы санитайзером */
    char q[512], val[320], dec[256];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "label", val, sizeof(val)) == ESP_OK) {
        radex_url_decode(val, dec, sizeof(dec));
        radon_stats_test_label_set(start, dec);
    }

    // Читаем сохранённую метку
    char stored[RADEX_LABEL_MAX_BYTES + 1] = {0};
    radon_stats_test_label_get(start, stored, sizeof(stored));
    char stored_js[RADEX_LABEL_MAX_BYTES * 6 + 1];
    if (radex_json_escape(stored, stored_js, sizeof(stored_js)) < 0) stored_js[0] = '\0';

    // Формируем JSON-ответ
    char rout[400];
    uint32_t want = 0;
    bool part = radon_stats_import_partial(&want);   /* запись оборвалась: принята только часть строк */
    int rlen = snprintf(rout, sizeof(rout),
                        "{\"ok\":%s,\"partial\":%s,\"expected\":%u,\"rejected_w\":%u,\"start\":%lld,\"rows\":%d,\"label\":\"%s\"}",
                        part ? "false" : "true", part ? "true" : "false", (unsigned)want,
                        (unsigned)radon_stats_import_rejected(), (long long)start, rows, stored_js);
    if (rlen < 0 || rlen >= (int)sizeof(rout)) {
        return httpd_resp_send_500(req);
    }

    // Отправляем ответ
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, rout, rlen);
    }

    uint32_t staged = radon_stats_import_staged();
    int n = radon_stats_import_commit();
    if (n < 0 || (n == 0 && staged == 0)) {   /* n == 0 при прочитанных строках — все уже есть в истории, это не отказ */
        return import_zero_reply(req, staged == 0 && radon_stats_import_rejected() > 0, "импорт отклонён: годных строк нет либо хранилище занято");
    }

    uint32_t hwant = 0;
    bool hpart = radon_stats_import_partial(&hwant);
    char out[160];
    int len = snprintf(out, sizeof(out), "{\"ok\":%s,\"partial\":%s,\"expected\":%u,\"rejected_w\":%u,\"rows\":%d,\"generation\":%u}",
                       hpart ? "false" : "true", hpart ? "true" : "false", (unsigned)hwant,
                       (unsigned)radon_stats_import_rejected(), n, (unsigned)radon_stats_generation());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, out, len);
    ESP_LOGW(TAG, "#RADEX-174: импорт истории принят, строк: %d", n);

    return ESP_OK;
}

static esp_err_t handle_history_import(httpd_req_t *req)
{
    // импорт переписывает файл истории целиком — это самая тяжёлая
    // файловая операция в прошивке, она обязана идти в той же полосе, что экспорт и график,
    // иначе запись пойдёт одновременно с чтением
    if (!http_io_gate_enter_wait_or_503(req, 5000)) return ESP_OK;
    esp_err_t rc = handle_history_import_body(req);
    http_io_gate_leave();
    return rc;
}

static esp_err_t handle_system(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    wifi_ap_record_t ap;
    int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;

    // Мощности передатчиков спрашиваем У ЧИПА, а не берём из конфигурации.
    // Причина: уставка в конфиге — намерение, а не факт; трое
    // суток сравнений двух прошивок шли на разной мощности и никто этого не
    // видел, потому что на экране её просто не было. Здесь же снимается
    // и путаница «мощность против уровня приёма»: RSSI ниже — это слышимость
    // роутера, к мощности передатчика платы отношения не имеющая.
    int8_t wifi_q = 0;                       // единицы 0.25 dBm
    esp_wifi_get_max_tx_power(&wifi_q);
    int wifi_dbm = wifi_q / 4;
    // Шкала уровней BLE НЕ линейна на верхнем конце: до P18 шаг 3 дБ, а последняя ступень — P20, не P21. Пересчёт
    // формулой (lvl-N0)*3 давал для неё 21 dBm вместо 20. Поэтому таблица.
    #if CONFIG_BT_ENABLED
    static const int8_t BLE_DBM[] = {
        -24, -21, -18, -15, -12, -9, -6, -3, 0, 3, 6, 9, 12, 15, 18, 20
    };
#endif
    /* стек BLE может быть не поднят (прибор на USB с самого старта или Bluetooth
       выключен) — тогда у контроллера мощность не спрашиваем; поле остаётся, значение 0. */
    int ble_dbm = 0;
#if CONFIG_BT_ENABLED
    if (radex_link_ble_stack_up()) {
        esp_power_level_t lvl = esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_DEFAULT);
        ble_dbm = ((int)lvl >= 0 && (int)lvl < (int)(sizeof(BLE_DBM)/sizeof(BLE_DBM[0])))
                  ? BLE_DBM[(int)lvl] : 0;
    }
#endif
    #if CONFIG_RADEX_VARIANT_USB
    char buf[1280];   /* Э2.11: +xlog_fmt, xl_rst, xh_*, sync_* (~200 Б) поверх полей ниже */
#else
    char buf[1024];   /* +ota_enabled; +bt_enabled, +int_free/int_min/int_largest/dma_free; Э1: +xlog_* (~260 Б) */
#endif
    /* адрес прибора, к которому привязана плата. MAC в эфире может
       принадлежать чужому Radex, и раньше по Web UI это было никак не видно. */
    char dev_mac[18] = "";
    ble_radex_target_mac(dev_mac, sizeof(dev_mac));
    /* MAC САМОЙ ПЛАТЫ (Wi-Fi STA) — это её идентификатор на
       narodmon.ru: данные отправляет плата, а не прибор. Пользователь его ниоткуда
       не мог узнать и вводил в поле «Адрес станции» что попало (жалоба 04.09),
       поэтому отдаём страницей. dev_mac рядом — MAC ПРИБОРА, разные вещи. */
    uint8_t sta[6] = {0};
    esp_read_mac(sta, ESP_MAC_WIFI_STA);
    char sta_mac[18];
    snprintf(sta_mac, sizeof(sta_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             sta[0], sta[1], sta[2], sta[3], sta[4], sta[5]);

    int n = snprintf(buf, sizeof(buf),
        "{\"fw\":\"%s\",\"uptime_sec\":%lld,\"free_heap\":%u,\"heap_total\":%u,\"min_free_heap\":%u,"
        "\"psram_free\":%u,\"wifi_rssi\":%d,\"wifi_connected\":%s,\"ap_mode\":%s,"
        /* диагностика регресса страницы: ВНУТРЕННЯЯ память (из неё берут буферы Wi-Fi и
           lwIP при отправке), free_heap выше включает PSRAM и её нехватку не показывает. */
        "\"int_free\":%u,\"int_min\":%u,\"int_largest\":%u,\"dma_free\":%u,"
        /* 172: наблюдаемость защиты от гонки. io_rejects — сколько
           тяжёлых запросов получили 503 (это НЕ ошибка, полоса работает как
           задумано); lock_timeouts — сколько раз мьютекс истории НЕ достался
           за отведённое время. Второй счётчик обязан быть нулём: ненулевой
           означает, что запись измерения из BLE-задачи не дождалась долгого
           читателя (экспорт большого файла на слабом канале) и показание
           потеряно. Молча такое не должно происходить — потому и в /api/system. */
        "\"wifi_tx_dbm\":%d,\"ble_tx_dbm\":%d,"
        "\"io_rejects\":%u,\"lock_timeouts\":%u,\"dev_mac\":\"%s\",\"sta_mac\":\"%s\","
        SYS_VARIANT_FMT "\"ota_enabled\":%s}",
        app ? app->version : "?",
        (long long)(esp_timer_get_time() / 1000000),
        (unsigned)esp_get_free_heap_size(),
        /* без общего объёма процент посчитать не из чего — страница
           показывала бы долю от выдуманного числа. */
        (unsigned)heap_caps_get_total_size(MALLOC_CAP_DEFAULT),
        (unsigned)esp_get_minimum_free_heap_size(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        rssi, wifi_is_connected() ? "true" : "false", wifi_manager_is_ap_mode() ? "true" : "false",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
        wifi_dbm, ble_dbm,
        (unsigned)http_io_gate_reject_count(),
        (unsigned)radon_stats_lock_timeouts(),
        dev_mac, sta_mac, SYS_VARIANT_ARG ota_enabled() ? "true" : "false");
    if (n < 0 || n >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    /* Э1: поля журнала radexlog — вместо закрывающей скобки */
    buf[n - 1] = ',';
    int x = xlog_stats_json(buf + n, sizeof(buf) - (size_t)n);
    if (x < 0 || n + x + 1 >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    n += x;
#if CONFIG_RADEX_VARIANT_USB
    buf[n++] = ',';
    x = xlog_usb_json(buf + n, sizeof(buf) - (size_t)n);   /* Э2.11 */
    if (x < 0 || n + x + 2 >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    n += x;
    buf[n++] = ',';
    x = radex_sync_json(buf + n, sizeof(buf) - (size_t)n);
    if (x < 0 || n + x + 1 >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    n += x;
#endif
    buf[n++] = '}';
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t handle_health(httpd_req_t *req)
{
    bool ok = wifi_is_connected();
    httpd_resp_set_status(req, ok ? "200 OK" : "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, ok ? "ok" : "no-net", HTTPD_RESP_USE_STRLEN);
}


#if !CONFIG_RADEX_VARIANT_USB   // выбор прибора и Bluetooth — только универсальный вариант
static esp_err_t handle_scan(httpd_req_t *req)
{
    char buf[768];
    int n = ble_radex_found_json(buf, sizeof(buf));
    if (n < 0 || n >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

#endif
static void restart_cb(void *arg) { esp_restart(); }
#if !CONFIG_RADEX_VARIANT_USB
// POST /api/target, тело: AA:BB:CC:DD:EE:FF
// Перезагрузка отложена: сначала отдаём ответ, иначе браузер получит обрыв
// соединения вместо подтверждения и не поймёт, применилось ли.
// * Поиск в эфире идёт ТОЛЬКО пока прибор не выбран (ble_radex.c: scan_start вызывается при !s_have_target). Если
// плата успела привязаться к чужому Radex по соседству, свой в списке уже не
// появится — а сброса привязки не было ни в API, ни в UI. Этот эндпоинт его даёт. */
static esp_err_t handle_target_clear(httpd_req_t *req)
{
    ble_radex_clear_target();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* POST /api/bt, тело "1" | "0" (или JSON с true/false) — выключатель Bluetooth.
   Хранится в NVS, применяется без перезагрузки (radex_link.c): выкл — BLE на паузе/не стартует. */
static esp_err_t handle_bt_set(httpd_req_t *req)
{
    char body[32] = {0};
    int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (len <= 0 || httpd_req_recv(req, body, len) <= 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    bool on;
    if (body[0] == '1' || strstr(body, "true")) on = true;
    else if (body[0] == '0' || strstr(body, "false")) on = false;
    else return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected 1/0");
    bool ok = radex_link_set_bt_enabled(on);
    char resp[48];
    int n = snprintf(resp, sizeof(resp), "{\"ok\":%s,\"bt_enabled\":%s}", ok ? "true" : "false",
                     radex_link_bt_enabled() ? "true" : "false");
    if (!ok) httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, n);
}

static esp_err_t handle_target(httpd_req_t *req)
{
    char body[64] = {0};
    int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (len <= 0 || httpd_req_recv(req, body, len) <= 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    body[len] = 0;

    /* смена прибора сама завершает и сохраняет идущий замер; тот же MAC — без перезапуска */
    char resp[256];
    bool restart = false;
    int code = radex_target_switch(body, resp, sizeof(resp), &restart);
    if (code != 200) httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    if (!restart) return ESP_OK;

    const esp_timer_create_args_t a = { .callback = restart_cb, .name = "restart" };
    esp_timer_handle_t th;
    if (esp_timer_create(&a, &th) == ESP_OK) esp_timer_start_once(th, 1500 * 1000);
    return ESP_OK;
}


#endif
// ── Home Assistant (MQTT) ────────────────────────────────────────────────
static esp_err_t handle_ha_get(httpd_req_t *req)
{
    char buf[320];
    int n = ha_mqtt_config_json(buf, sizeof(buf));
    if (n < 0 || n >= (int)sizeof(buf)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// POST /api/ha — тело: uri|user|pass (user и pass могут быть пустыми).
// Разделитель '|' выбран потому, что в MQTT-URI он не встречается.
static esp_err_t handle_ha_set(httpd_req_t *req)
{
    char body[224] = {0};
    int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (len <= 0 || httpd_req_recv(req, body, len) <= 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    body[len] = 0;

    char *user = strchr(body, '|');
    char *pass = NULL;
    if (user) { *user++ = 0; pass = strchr(user, '|'); if (pass) *pass++ = 0; }

    if (!ha_mqtt_set_config(body, user, pass))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad config");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"restart_ms\":1500}", HTTPD_RESP_USE_STRLEN);
    const esp_timer_create_args_t a = { .callback = restart_cb, .name = "restart_ha" };
    esp_timer_handle_t th;
    if (esp_timer_create(&a, &th) == ESP_OK) esp_timer_start_once(th, 1500 * 1000);
    return ESP_OK;
}

static const httpd_uri_t s_uris[] = {
    { .uri = "/",              .method = HTTP_GET, .handler = handle_root   },
    { .uri = "/api/data",      .method = HTTP_GET, .handler = handle_data   },
    { .uri = "/api/system",    .method = HTTP_GET, .handler = handle_system },
    #if !CONFIG_RADEX_VARIANT_USB
    { .uri = "/api/scan",      .method = HTTP_GET,  .handler = handle_scan   },
    { .uri = "/api/target",    .method = HTTP_POST, .handler = handle_target },
    { .uri = "/api/target/clear", .method = HTTP_POST, .handler = handle_target_clear },
    { .uri = "/api/bt",        .method = HTTP_POST, .handler = handle_bt_set },   /* */
#endif
    { .uri = "/api/ha",        .method = HTTP_GET,  .handler = handle_ha_get },
    { .uri = "/api/ha",        .method = HTTP_POST, .handler = handle_ha_set },
    { .uri = "/api/history",   .method = HTTP_GET,  .handler = handle_history },
    { .uri = "/api/log",       .method = HTTP_GET,  .handler = handle_log    },
    { .uri = "/api/log.txt",   .method = HTTP_GET,  .handler = handle_log_download },
    { .uri = "/api/log",       .method = HTTP_DELETE, .handler = handle_log_clear },
    { .uri = "/api/narodmon",  .method = HTTP_GET,  .handler = handle_nm_get },
    { .uri = "/api/narodmon",  .method = HTTP_POST, .handler = handle_nm_set },
    { .uri = "/api/narodmon/enable", .method = HTTP_POST, .handler = handle_nm_enable },
    { .uri = "/api/stats",     .method = HTTP_GET,  .handler = handle_stats },
    { .uri = "/api/stats",     .method = HTTP_POST, .handler = handle_stats_set },
    { .uri = "/api/ntp",       .method = HTTP_GET,  .handler = handle_ntp_get },
    { .uri = "/api/ntp",       .method = HTTP_POST, .handler = handle_ntp_set },
    { .uri = "/api/time",      .method = HTTP_POST, .handler = handle_time_set },
    { .uri = "/api/export.csv",.method = HTTP_GET,  .handler = handle_export },
    { .uri = "/api/test",      .method = HTTP_POST, .handler = handle_test_ctl },
    { .uri = "/api/history/range", .method = HTTP_GET, .handler = handle_history_range },
    { .uri = "/api/history/import", .method = HTTP_POST, .handler = handle_history_import },   /* */
    { .uri = "/api/tests/import", .method = HTTP_POST, .handler = handle_history_import },   /* тот же приёмник, другая фиксация */
    { .uri = "/api/assess", .method = HTTP_GET, .handler = handle_assess },
    { .uri = "/api/method/tables", .method = HTTP_GET, .handler = handle_method_tables },   /* */
    { .uri = "/api/cycle", .method = HTTP_GET, .handler = handle_cycle },
    { .uri = "/api/journal", .method = HTTP_GET, .handler = handle_journal_get },            /* */
    { .uri = "/api/journal/refresh", .method = HTTP_POST, .handler = handle_journal_refresh }, /* */
    { .uri = "/api/journal/preview", .method = HTTP_GET,  .handler = handle_journal_preview },  /* */
    { .uri = "/api/journal/save",    .method = HTTP_POST, .handler = handle_journal_save },     /* */
    { .uri = "/api/archive",         .method = HTTP_GET,  .handler = handle_archive_get },      /* */
    { .uri = "/api/archive/preview", .method = HTTP_POST, .handler = handle_archive_preview },
    { .uri = "/api/archive/start",   .method = HTTP_POST, .handler = handle_archive_start },
    { .uri = "/api/archive/cancel",  .method = HTTP_POST, .handler = handle_archive_cancel },
    { .uri = "/api/compact", .method = HTTP_POST, .handler = handle_compact },
    { .uri = "/api/reboot",  .method = HTTP_POST, .handler = handle_reboot },   /* */
    { .uri = "/api/ota",     .method = HTTP_POST, .handler = ota_http_locked },   /* прошивка по сети */
    { .uri = "/api/ota/github",         .method = HTTP_GET,  .handler = ota_gh_http_get },
    { .uri = "/api/ota/github/check",   .method = HTTP_POST, .handler = ota_gh_http_check },
    { .uri = "/api/ota/github/install", .method = HTTP_POST, .handler = ota_gh_http_install },
    { .uri = "/api/tests",  .method = HTTP_GET, .handler = handle_tests_list },
    { .uri = "/api/tests/points", .method = HTTP_GET, .handler = handle_tests_points },
    { .uri = "/api/tests/label", .method = HTTP_POST, .handler = handle_test_label },   /* */
    { .uri = "/api/tests/save",  .method = HTTP_POST, .handler = handle_test_save },   /* */
    { .uri = "/api/tests/delete", .method = HTTP_POST, .handler = handle_test_delete },   /* */
    { .uri = "/healthcheck",   .method = HTTP_GET,  .handler = handle_health },
    { .uri = "/api/journal.csv",    .method = HTTP_GET,  .handler = xlog_http_csv },      /* Э1: журнал radexlog */
    { .uri = "/api/journal/raw",    .method = HTTP_GET,  .handler = xlog_http_raw },      /* Э1: только foreign */
    { .uri = "/api/journal/format", .method = HTTP_POST, .handler = xlog_http_format },   /* Э1: только foreign */
};
#define URI_COUNT (sizeof(s_uris) / sizeof(s_uris[0]))

void web_server_init(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.core_id           = 1;      // ядро 0 занято радио (Wi-Fi + BLE)
    cfg.max_uri_handlers  = URI_COUNT + 8;   // запас под будущие страницы
    cfg.stack_size        = 6144;
    cfg.max_open_sockets  = 7;
    cfg.lru_purge_enable  = true;
    cfg.uri_match_fn      = httpd_uri_match_wildcard;

    esp_err_t e = httpd_start(&server, &cfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start не удался: %s", esp_err_to_name(e));
        return;
    }
    size_t bad = 0;
    for (size_t i = 0; i < URI_COUNT; i++) {
        e = httpd_register_uri_handler(server, &s_uris[i]);
        if (e != ESP_OK) {
            bad++;
            ESP_LOGE(TAG, "URI %s не зарегистрирован: %s", s_uris[i].uri, esp_err_to_name(e));
        }
    }
    ESP_LOGI(TAG, "web-сервер поднят, обработчиков: %u, не зарегистрировано: %u", (unsigned)URI_COUNT, (unsigned)bad);
    if (bad == 0) ota_health_httpd(server);   /* (R1): дальше живость httpd проверяет задача подтверждения образа */
}
