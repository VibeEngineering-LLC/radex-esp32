// Хост-тест прошивки по сети (main/ota_check.h); v1.14.3 — без пароля (проверки SHA-256, Base64, пароля и частоты
// удалены вместе с кодом):
// проверка заголовка образа на настоящих первых байтах сборок (radex-gw-idf.bin и firmware.factory.bin rc1).
// Usage: test_ota_check; exit code = число провалов.
#include "ota_check.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

/* Первые 112 байт radex-gw-idf.bin v1.14.2-rc1 (образ приложения) */
static const uint8_t APP[112] = {
    0xe9,0x06,0x02,0x4f,0xec,0x5a,0x37,0x40,0xee,0x00,0x00,0x00,0x09,0x00,0x00,0x00,
    0x00,0x63,0x00,0x00,0x00,0x00,0x00,0x01,0x20,0x00,0x14,0x3c,0xb0,0xf7,0x07,0x00,
    0x32,0x54,0xcd,0xab,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x76,0x31,0x2e,0x31,0x34,0x2e,0x32,0x2d,0x72,0x63,0x31,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x72,0x61,0x64,0x65,0x78,0x2d,0x67,0x77,0x2d,0x69,0x64,0x66,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
};
/* Первые 112 байт firmware.factory.bin v1.14.2-rc1 (с адреса 0 — загрузчик) */
static const uint8_t FACTORY[112] = {
    0xe9,0x03,0x02,0x4f,0x04,0x89,0x3c,0x40,0xee,0x00,0x00,0x00,0x09,0x00,0x00,0x00,
    0x00,0x63,0x00,0x00,0x00,0x00,0x00,0x01,0x20,0x28,0xce,0x3f,0xf0,0x14,0x00,0x00,
    0x50,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x76,0x36,0x2e,0x31,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x44,0x65,0x63,0x20,0x20,0x34,0x20,0x32,
    0x30,0x32,0x36,0x20,0x32,0x31,0x3a,0x32,0x34,0x3a,0x34,0x30,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
};

static void t_image(void)
{
    uint8_t b[112];
    CHECK(ota_image_check(APP, sizeof(APP), 9, "radex-gw-idf") == OTA_IMG_OK, "образ: radex-gw-idf.bin принимается");
    CHECK(ota_image_check(FACTORY, sizeof(FACTORY), 9, "radex-gw-idf") == OTA_IMG_DESC, "образ: factory.bin отклоняется");
    CHECK(ota_image_check(APP, 100, 9, "radex-gw-idf") == OTA_IMG_SHORT, "образ: короче заголовка — отказ");
    memcpy(b, APP, sizeof(b)); b[0] = 0x7f;
    CHECK(ota_image_check(b, sizeof(b), 9, "radex-gw-idf") == OTA_IMG_MAGIC, "образ: нет 0xE9 — отказ");
    CHECK(ota_image_check(APP, sizeof(APP), 5, "radex-gw-idf") == OTA_IMG_CHIP, "образ: другой чип — отказ");
    CHECK(ota_image_check(APP, sizeof(APP), 9, "radex-gw") == OTA_IMG_PROJECT, "образ: другой проект — отказ");
    memcpy(b, APP, sizeof(b)); b[33] = 0x55;
    CHECK(ota_image_check(b, sizeof(b), 9, "radex-gw-idf") == OTA_IMG_DESC, "образ: испорчено описание приложения — отказ");
    CHECK(strcmp(ota_image_err(OTA_IMG_DESC), "ok") != 0 && strcmp(ota_image_err(OTA_IMG_OK), "ok") == 0, "образ: текст ошибки");
}

/* Решение до приёма тела; rc5: не клиент домашней сети — отказ сразу; R6: режим отказа */
static void t_gate(void)
{
    CHECK(ota_gate(true, true, false) == OTA_G_DONE, "вход: образ принят — 409 раньше всего");
    CHECK(ota_gate(false, true, false) == OTA_G_PENDING, "вход: новый образ на проверке — 503");
    CHECK(ota_gate(false, false, false) == OTA_G_NOSTA, "вход: своя точка доступа — отказ, образ не подтвердился бы");
    CHECK(ota_gate(false, false, true) == OTA_G_GO, "вход: клиент домашней сети, образ не на проверке — приём без пароля");
    CHECK(ota_reject_drain(0) && ota_reject_drain(OTA_DRAIN_MAX), "отказ: небольшое тело дочитывается");
    CHECK(!ota_reject_drain(OTA_DRAIN_MAX + 1) && !ota_reject_drain(3u << 20), "отказ: образ не дочитывается, соединение закрывается");
}

static void t_health(void)
{
    const int64_t M = OTA_HEALTH_MIN_UP_S, D = OTA_HEALTH_DEADLINE_S, F = OTA_HEALTH_FRESH_S;
    CHECK(ota_health_decide(0, 0, 0, true) == OTA_HV_WAIT, "подтверждение: сразу после старта — ждать");
    CHECK(ota_health_decide(M - 1, M - 1, M - 1, true) == OTA_HV_WAIT, "подтверждение: прожил меньше порога — ждать");
    CHECK(ota_health_decide(M, M - 2, M - 1, true) == OTA_HV_CONFIRM, "подтверждение: живы веб-сервер и связь, прожил порог");
    CHECK(ota_health_decide(M, M - 2, M - 1, false) == OTA_HV_WAIT, "подтверждение: не клиент домашней сети — ждать");
    CHECK(ota_health_decide(D, D - 2, D - 1, false) == OTA_HV_ROLLBACK, "подтверждение: своя точка доступа к сроку — откат");
    CHECK(ota_health_decide(M, M - F - 1, M - 1, true) == OTA_HV_WAIT, "подтверждение: веб-сервер давно не отвечал — ждать");
    CHECK(ota_health_decide(M, M - 1, M - F - 1, true) == OTA_HV_WAIT, "подтверждение: задача связи давно не крутилась — ждать");
    CHECK(ota_health_decide(M, M - F, M - F, true) == OTA_HV_CONFIRM, "подтверждение: отметки ровно на границе свежести");
    CHECK(ota_health_decide(M, -1, M - 1, true) == OTA_HV_WAIT, "подтверждение: отклика веб-сервера не было — ждать");
    CHECK(ota_health_decide(D, 10, 12, true) == OTA_HV_ROLLBACK, "подтверждение: всё встало после старта — к сроку откат");
    CHECK(ota_health_decide(D - 1, -1, -1, true) == OTA_HV_WAIT, "подтверждение: до срока — ждать");
    CHECK(ota_health_decide(D + 5, D + 4, D + 3, true) == OTA_HV_CONFIRM, "подтверждение: живо — подтверждать и после срока");
}

/* тип тела запроса /api/ota — только application/octet-stream (защита от межсайтового «простого» запроса) */
static void t_ctype(void)
{
    CHECK(ota_ctype_ok("application/octet-stream"), "тип: octet-stream принимается (страница и curl из документации)");
    CHECK(ota_ctype_ok("Application/Octet-Stream"), "тип: регистр не важен");
    CHECK(ota_ctype_ok("application/octet-stream; charset=binary") && ota_ctype_ok("application/octet-stream ;x=1"),
          "тип: параметры после типа допустимы");
    CHECK(!ota_ctype_ok(NULL) && !ota_ctype_ok(""), "тип: нет заголовка или пустой — отказ");
    CHECK(!ota_ctype_ok("application/x-www-form-urlencoded") && !ota_ctype_ok("text/plain") && !ota_ctype_ok("multipart/form-data; boundary=x"),
          "тип: типы простого межсайтового запроса — отказ");
    CHECK(!ota_ctype_ok("application/octet-streamX") && !ota_ctype_ok("application/octet-stream-x") && !ota_ctype_ok("application/octet-strea"),
          "тип: только точное совпадение имени типа (приставка и обрезка — отказ)");
    CHECK(!ota_ctype_ok("xapplication/octet-stream") && !ota_ctype_ok(" application/octet-stream"), "тип: лишнее в начале — отказ");
    CHECK(ota_ctype_ok("application/octet-stream\tx"), "тип: табуляция после типа допустима");
}

/* чтение заголовка запроса. Подмена повторяет httpd_req_get_hdr_value_str (httpd_parse.c IDF): значение копируется с
   усечением по размеру буфера, не влезло — ошибка и усечённая копия остаётся; заголовка нет — ошибка, буфер не
   трогается (здесь в нём
   «остаётся» годный тип — худший случай мусора на стеке). */
static int fake_hdr(void *ctx, char *buf, size_t n)
{
    const char *v = (const char *)ctx;
    if (!v) {
        if (n > 24) memcpy(buf, "application/octet-stream", 25);
        return 1;
    }
    size_t l = strlen(v);
    if (l + 1 > n) { memcpy(buf, v, n - 1); buf[n - 1] = '\0'; return 1; }
    memcpy(buf, v, l + 1);
    return 0;
}

static void t_req(void)
{
    char v127[128], v128[129];
    const char *t = "application/octet-stream";
    size_t tl = strlen(t);
    memcpy(v127, t, tl); memset(v127 + tl, ' ', 127 - tl); v127[127] = '\0';      /* 127 байт: тип и пробелы */
    memcpy(v128, t, tl); memset(v128 + tl, ' ', 128 - tl); v128[128] = '\0';      /* 128 байт — на байт больше буфера */
    CHECK(ota_req_type_ok(fake_hdr, (void *)t) && ota_req_type_ok(fake_hdr, v127),
          "тип запроса: заголовок до 127 байт принимается (буфер вмещает «application/octet-stream» и значение в 127 байт)");
    CHECK(!ota_req_type_ok(fake_hdr, v128),
          "тип запроса: значение в 128 байт — отказ (при ошибке чтения заголовка буфер не годится), предел задокументирован");
    CHECK(!ota_req_type_ok(fake_hdr, NULL),
          "тип запроса: нет заголовка — отказ (при ошибке чтения заголовка буфер не годится), даже при годном типе в буфере");
    CHECK(!ota_req_type_ok(fake_hdr, (void *)"text/plain") && !ota_req_type_ok(fake_hdr, (void *)"\tapplication/octet-stream"),
          "тип запроса: чужой тип и табуляция в начале значения — отказ");
}

int main(void)
{
    t_ctype();
    t_req();
    t_image();
    t_gate();
    t_health();
    printf("test_ota_check: %d fail(s)\n", fails);
    return fails;
}
