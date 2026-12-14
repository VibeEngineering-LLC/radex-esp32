#include "../../main/xlog_part.h"
#include <stdio.h>
#include <string.h>

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
    else         { printf("ok: %s\n", msg); } \
} while (0)

/* --- Заглушки для xlog_part_open --- */
static int   g_found;
static const void *g_find_ptr;
static int   g_reg_calls;
static int   g_reg_rc;
static const void *g_reg_out;
static uint32_t g_reg_off;
static uint32_t g_reg_size;
static int   g_reg_subtype;
static char  g_reg_label[64];

static const void *stub_find(void *ctx, const char *label) {
    (void)ctx; (void)label;
    return g_found ? g_find_ptr : NULL;
}

static int stub_reg(void *ctx, uint32_t off, uint32_t size, const char *label, int subtype, const void **out) {
    (void)ctx;
    g_reg_calls++;
    g_reg_off = off;
    g_reg_size = size;
    g_reg_subtype = subtype;
    strncpy(g_reg_label, label, sizeof(g_reg_label) - 1);
    g_reg_label[sizeof(g_reg_label) - 1] = '\0';
    *out = g_reg_out;
    return g_reg_rc;
}

/* --- Модель в ОЗУ для xlog_scan --- */
#define MODEL_SECTORS 8u
static uint8_t g_model[MODEL_SECTORS * XLOG_SECTOR];
static uint8_t g_buf[XLOG_SECTOR];
static int g_fail_at;/* -1 — без ошибки, иначе индекс сектора, где сбоя */

static int model_rd(void *ctx, uint32_t off, void *buf, size_t n) {
    (void)ctx;
    uint32_t idx = off / XLOG_SECTOR;
    if ((int)idx == g_fail_at) return 0x102;
    memcpy(buf, &g_model[off], n);
    return 0;
}

static void reset_model(int fill_byte) {
    memset(g_model, (unsigned char)fill_byte, sizeof(g_model));
    g_fail_at = -1;
}

int main(void) {
    int fails = 0;
    const xlog_part_ops_t ops = { .find = stub_find, .reg = stub_reg, .ctx = NULL };
    const void *out = (const void *)0x1; /* инициализация для проверки */

    /* --- Открытие: раздел найден --- */
    g_found = 1; g_find_ptr = (const void *)0xDEAD;
    g_reg_calls = 0;
    out = (const void *)0x1;
    int rc = xlog_part_open(&ops, "radexlog", XLOG_OFF, XLOG_SIZE, XLOG_SUBTYPE, &out);
    CHECK(rc == 0, "open: found rc==0");
    CHECK(out == (const void *)0xDEAD, "open: found *out==found_ptr");
    CHECK(g_reg_calls == 0, "open: found reg не вызывался");

    /* --- Открытие: не найден, reg успех --- */
    g_found = 0;
    g_reg_calls = 0; g_reg_rc = 0; g_reg_out = (const void *)0xBEEF;
    out = (const void *)0x1;
    rc = xlog_part_open(&ops, "radexlog", XLOG_OFF, XLOG_SIZE, XLOG_SUBTYPE, &out);
    CHECK(rc == 0, "open: reg успех rc==0");
    CHECK(out == (const void *)0xBEEF, "open: reg *out==reg_out");
    CHECK(g_reg_calls == 1, "open: reg вызван 1 раз");
    CHECK(g_reg_off == XLOG_OFF, "open: reg off==XLOG_OFF");
    CHECK(g_reg_size == XLOG_SIZE, "open: reg size==XLOG_SIZE");
    CHECK(strcmp(g_reg_label, "radexlog") == 0, "open: reg label==radexlog");
    CHECK(g_reg_subtype == 0x40, "open: reg subtype==0x40");

    /* --- Отказы reg --- */
    int err_codes[] = { 0x102, 0x104, 0x101 };
    for (int i = 0; i < 3; i++) {
        g_found = 0; g_reg_calls = 0; g_reg_rc = err_codes[i]; g_reg_out = NULL;
        out = (const void *)0x1;
        rc = xlog_part_open(&ops, "radexlog", XLOG_OFF, XLOG_SIZE, XLOG_SUBTYPE, &out);
        char msg[64];
        snprintf(msg, sizeof(msg), "open: reg отказ %d", err_codes[i]);
        CHECK(rc == err_codes[i], msg);
        CHECK(out == NULL, "open: отказ *out==NULL");
    }

    /* --- reg вернул 0, но *out == NULL --- */
    g_found = 0; g_reg_calls = 0; g_reg_rc = 0; g_reg_out = NULL;
    out = (const void *)0x1;
    rc = xlog_part_open(&ops, "radexlog", XLOG_OFF, XLOG_SIZE, XLOG_SUBTYPE, &out);
    CHECK(rc == -1, "open: reg 0 без указателя → -1");
    CHECK(out == NULL, "open: reg 0 без указателя *out==NULL");

    /* --- Константы --- */
    CHECK(XLOG_OFF + XLOG_SIZE == XBAK_OFF, "const: XLOG_OFF+XLOG_SIZE==XBAK_OFF");
    CHECK(XBAK_OFF + XBAK_SIZE == 0x1000000u, "const: XBAK_OFF+XBAK_SIZE==0x1000000");
    CHECK(XLOG_OFF == 0x820000u, "const: XLOG_OFF==0x820000");

    /* --- CRC --- */
    uint32_t c = xlog_crc32(0u, "123456789", 9);
    CHECK(c == 0xCBF43926u, "crc: 123456789 == 0xCBF43926");
    uint32_t c2 = xlog_crc32(0u, "1234", 4);
    c2 = xlog_crc32(c2, "56789", 5);
    CHECK(c2 == 0xCBF43926u, "crc: два куска == 0xCBF43926");

    /* --- Просмотр: всё 0xFF --- */
    reset_model(0xFF);
    xlog_scan_t s = xlog_scan(model_rd, NULL, (uint32_t)(MODEL_SECTORS * XLOG_SECTOR), g_buf);
    CHECK(s.sectors == 8u, "scan: all-FF sectors==8");
    CHECK(s.blank == 8u, "scan: all-FF blank==8");
    CHECK(s.first_nonblank == 0xFFFFFFFFu, "scan: all-FF first_nonblank==0xFFFFFFFF");
    CHECK(s.err == 0, "scan: all-FF err==0");

    /* --- Один байт 0x00 в последнем байте --- */
    reset_model(0xFF);
    g_model[sizeof(g_model) - 1] = 0x00;
    s = xlog_scan(model_rd, NULL, (uint32_t)(MODEL_SECTORS * XLOG_SECTOR), g_buf);
    CHECK(s.blank == 7u, "scan: last-byte blank==7");
    CHECK(s.first_nonblank == 7u * XLOG_SECTOR, "scan: last-byte first_nonblank==7*4096");

    /* --- Один байт в самом первом --- */
    reset_model(0xFF);
    g_model[0] = 0x00;
    s = xlog_scan(model_rd, NULL, (uint32_t)(MODEL_SECTORS * XLOG_SECTOR), g_buf);
    CHECK(s.first_nonblank == 0u, "scan: first-byte first_nonblank==0");

    /* --- Ошибка на 4-м секторе (индекс 3) --- */
    reset_model(0xFF);
    g_fail_at = 3;
    s = xlog_scan(model_rd, NULL, (uint32_t)(MODEL_SECTORS * XLOG_SECTOR), g_buf);
    CHECK(s.err == 0x102, "scan: err==0x102");
    CHECK(s.sectors == 3u, "scan: sectors==3");

    if (fails) {
        printf("\nTOTAL FAILS: %d\n", fails);
    } else {
        printf("\nALL PASSED\n");
    }
    return fails ? 1 : 0;
}
