// Прошивка по сети: чистая логика без ESP-IDF (хост-тест test/host/test_ota_check.c): проверка
// заголовка присланного образа, решение до приёма тела (ota_gate), отказ без сброса соединения (ota_reject_drain),
// подтверждение нового образа по живости (ota_health_decide); вне режима клиента домашней сети — отказ (OTA_G_NOSTA).
// Пароля OTA нет: /api/ota открыта всем в сети платы, как и остальные маршруты /api/*.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define OTA_HDR_MIN 112   // байт: заголовок образа (24) + заголовок сегмента (8) + описание приложения до project_name включительно

enum { OTA_IMG_OK = 0, OTA_IMG_SHORT = 1, OTA_IMG_MAGIC = 2, OTA_IMG_CHIP = 3, OTA_IMG_DESC = 4, OTA_IMG_PROJECT = 5, OTA_IMG_VARIANT = 6 };

// тип тела. Образ принимается только с «Content-Type: application/octet-stream» (регистр не важен, после типа
// допустимы пробел и параметры через «;»). Страница платы и curl из документации этот заголовок ставят. Чужая веб-страница
// в браузере с таким заголовком может отправить запрос только после предзапроса CORS (OPTIONS), которого плата не
// обслуживает; без заголовка (простой запрос) — получает 415. От подмены DNS (страница на чужом имени, указывающем
// на адрес платы, для браузера «своя») это не защищает. Пустое значение и отсутствие заголовка — отказ.
static inline bool ota_ctype_ok(const char *v)
{
    static const char want[] = "application/octet-stream";
    size_t n = sizeof(want) - 1;
    if (!v) return false;
    for (size_t i = 0; i < n; i++) {
        char c = v[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if (c != want[i]) return false;
    }
    return v[n] == '\0' || v[n] == ';' || v[n] == ' ' || v[n] == '\t';
}

// чтение заголовка из запроса и решение по типу. get — обёртка над httpd_req_get_hdr_value_str: 0 — значение
// прочитано целиком, иначе заголовка нет либо значение не влезло в буфер (IDF при обрезке отдаёт ошибку и усечённую копию,
// при отсутствии заголовка буфер не трогает). При любой ошибке буфер обнуляется — отказ. Ограничения (по httpd_parse.c IDF):
// значение — до OTA_CT_BUF - 1 = 127 байт, длиннее — отказ (415), хотя бы тип и верный; перед значением IDF пропускает только
// пробелы, табуляция в начале значения — отказ. Страница платы и curl из документации шлют ровно application/octet-stream.
#define OTA_CT_BUF 128
typedef int (*ota_hdr_get_fn)(void *ctx, char *buf, size_t n);

static inline bool ota_req_type_ok(ota_hdr_get_fn get, void *ctx)
{
    char ct[OTA_CT_BUF];
    if (get(ctx, ct, sizeof(ct)) != 0) ct[0] = '\0';
    return ota_ctype_ok(ct);
}

// Порядок действий: если образ уже принят (409), идёт проверка нового образа (503: esp_ota_begin в этом состоянии всё
// равно откажет). Если плата не клиент домашней сети с подключением (409: в режиме своей точки доступа и настройки
// новый образ не подтверждается и через 5 мин откатывается — честнее отказать сразу).
enum { OTA_G_GO = 0, OTA_G_DONE = 1, OTA_G_PENDING = 2, OTA_G_NOSTA = 4 };

static inline int ota_gate(bool done, bool pending, bool sta_ok)
{
    if (done) return OTA_G_DONE;
    if (pending) return OTA_G_PENDING;
    if (!sta_ok) return OTA_G_NOSTA;
    return OTA_G_GO;
}

// Откат вернул ошибку — только перезагрузка. Решение перенесено прямо в ota_rollback_now (ota_update.c), отдельной
// функции нет. Место вызова проверяет хост-тест test_src_gate.

// Отказ: тело до OTA_DRAIN_MAX — ответ без закрытия, остаток дочитывает httpd (httpd_req_delete), клиент получает
// текст ответа без сброса соединения. Тело больше (образ до 3 МБ) — «Connection: close» и закрытие: дочитывать
// мегабайты по Wi-Fi значит держать единственный поток httpd десятки секунд.
#define OTA_DRAIN_MAX 16384

static inline bool ota_reject_drain(size_t content_len)
{
    return content_len <= OTA_DRAIN_MAX;
}

// Подтверждение нового образа после прошивки по сети. Признаки — ЖИВОСТЬ, а не разовые флаги запуска: последний
// отклик веб-сервера на собственную работу (httpd_queue_work выполнена потоком httpd) и последний круг задачи связи с
// прибором — оба не старше OTA_HEALTH_FRESH_S. Плата — клиент домашней сети и подключена (в режиме собственной точки
// доступа и настройки образ не подтверждается: по такой сети его не проверить и не заменить). Образ прожил
// OTA_HEALTH_MIN_UP_S. Отметки — секунды работы, <0 — отметки не было. Не набрал к OTA_HEALTH_DEADLINE_S — откат.
#define OTA_H_HTTPD 1u
#define OTA_H_LINK  2u
#define OTA_HEALTH_MIN_UP_S 90
#define OTA_HEALTH_DEADLINE_S 300
#define OTA_HEALTH_FRESH_S 15
enum { OTA_HV_WAIT = 0, OTA_HV_CONFIRM = 1, OTA_HV_ROLLBACK = 2 };

static inline bool ota_beat_fresh(int64_t beat, int64_t up_s)
{
    return beat >= 0 && beat <= up_s && up_s - beat <= OTA_HEALTH_FRESH_S;
}

// условие «OTA в образе включена» снято — OTA есть в каждом образе.
static inline int ota_health_decide(int64_t up_s, int64_t httpd_beat, int64_t link_beat, bool sta_ok)
{
    if (sta_ok && up_s >= OTA_HEALTH_MIN_UP_S && ota_beat_fresh(httpd_beat, up_s) &&
        ota_beat_fresh(link_beat, up_s)) {
        return OTA_HV_CONFIRM;
    }
    if (up_s >= OTA_HEALTH_DEADLINE_S) return OTA_HV_ROLLBACK;
    return OTA_HV_WAIT;
}

// Первые байты присланного файла: образ приложения этого проекта для этого чипа. Раскладка — esp_image_header_t (24 Б,
// chip_id @12), esp_image_segment_header_t (8 Б), esp_app_desc_t (magic_word @32 = 0xABCD5432, project_name @80).
// Полную проверку (контрольная сумма, SHA-256 образа) делает esp_ota_end после приёма.
static inline int ota_image_check(const uint8_t *b, size_t n, uint16_t chip_id, const char *project)
{
    if (n < OTA_HDR_MIN) return OTA_IMG_SHORT;
    if (b[0] != 0xE9) return OTA_IMG_MAGIC;
    if ((uint16_t)(b[12] | b[13] << 8) != chip_id) return OTA_IMG_CHIP;
    uint32_t m = (uint32_t)b[32] | (uint32_t)b[33] << 8 | (uint32_t)b[34] << 16 | (uint32_t)b[35] << 24;
    if (m != 0xABCD5432u) return OTA_IMG_DESC;
    if (strncmp((const char *)b + 80, project, 32) != 0) return OTA_IMG_PROJECT;
    return OTA_IMG_OK;
}

#include <stdio.h>

/*
 * Проект у обоих вариантов один (radex-gw-idf): v1.14.3–v1.14.5 принимают по Wi-Fi только его.
 * Вариант задан меткой сразу после esp_app_desc_t (.rodata_custom_desc), смещение в файле — 288.
 * Образ без метки — выпуски до v1.14.6, все универсальные ("ble").
 */

#define OTA_PROJECT     "radex-gw-idf"
#define OTA_VAR_OFF     288
#define OTA_VAR_END     (OTA_VAR_OFF + 16)
#define OTA_VAR_MAGIC   0x31565852u

typedef struct { uint32_t magic; char variant[12]; } ota_variant_desc_t;

extern const ota_variant_desc_t radex_variant_desc;

/* Базовое имя файла .bin для варианта */
static inline const char *ota_variant_base(const char *variant)
{
    return strcmp(variant, "usb") == 0 ? "radex-gw-idf-usb" : "radex-gw-idf";
}

/* Читаем вариант из образа; b должна быть не короче OTA_VAR_END байт */
static inline const char *ota_image_variant(const uint8_t *b)
{
    uint32_t m = (uint32_t)b[OTA_VAR_OFF]
               | ((uint32_t)b[OTA_VAR_OFF + 1] << 8)
               | ((uint32_t)b[OTA_VAR_OFF + 2] << 16)
               | ((uint32_t)b[OTA_VAR_OFF + 3] << 24);
    if (m != OTA_VAR_MAGIC)
        return "ble";
    const char *v = (const char *)b + OTA_VAR_OFF + 4;
    if (strncmp(v, "usb", 12) == 0) return "usb";
    if (strncmp(v, "ble", 12) == 0) return "ble";
    return NULL;
}

/* Полная проверка с учётом варианта; want — NULL/"" если переход не подтверждён */
static inline int ota_image_check_variant(const uint8_t *b, size_t n,
                                          uint16_t chip_id,
                                          const char *own, const char *want,
                                          bool usb_link)
{
    int rc = ota_image_check(b, n, chip_id, OTA_PROJECT);
    if (rc != OTA_IMG_OK) return rc;
    if (n < OTA_VAR_END) return OTA_IMG_SHORT;
    const char *in = ota_image_variant(b);
    if (in == NULL) return OTA_IMG_VARIANT;
    if (strcmp(in, own) == 0) return OTA_IMG_OK;
    if (want == NULL || want[0] == '\0' || strcmp(want, in) != 0)
        return OTA_IMG_VARIANT;
    if (strcmp(in, "usb") == 0 && !usb_link) return OTA_IMG_VARIANT;
    return OTA_IMG_OK;
}

/* Человекочитаемое сообщение об ошибке */
static inline const char *ota_image_err(int rc, const char *own)
{
    static char buf[320];
    const char *file = ota_variant_base(own);
    switch (rc) {
    case OTA_IMG_OK:      return "ok";
    case OTA_IMG_SHORT:   return "образ короче заголовка";
    case OTA_IMG_MAGIC:   return "не образ ESP: в начале нет 0xE9";
    case OTA_IMG_CHIP:    return "образ собран для другого чипа";
    case OTA_IMG_DESC:    snprintf(buf, sizeof buf, "не образ приложения: factory.bin и загрузчик не принимаются, нужен %s.bin", file); return buf;
    case OTA_IMG_PROJECT: snprintf(buf, sizeof buf, "образ другого проекта, нужен %s.bin", file); return buf;
    case OTA_IMG_VARIANT: snprintf(buf, sizeof buf, "другой вариант прошивки, нужен %s.bin (на USB — только при приборе на USB)", file); return buf;
    default:              return "неизвестная ошибка образа";
    }
}
