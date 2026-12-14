#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* --- Константы областей --- */
#define XLOG_OFF     0x820000u
#define XLOG_SIZE    0x400000u
#define XLOG_SUBTYPE 0x40
#define XBAK_OFF     0xC20000u
#define XBAK_SIZE    0x3E0000u
#define XBAK_SUBTYPE 0x41
#define XLOG_SECTOR  4096u

/* --- Открытие области --- */
typedef struct {
    const void *(*find)(void *ctx, const char *label);
    int (*reg)(void *ctx, uint32_t off, uint32_t size, const char *label, int subtype, const void **out);
    void *ctx;
} xlog_part_ops_t;

static inline int xlog_part_open(const xlog_part_ops_t *ops, const char *label, uint32_t off, uint32_t size,
                                 int subtype, const void **out) {
    const void *found = ops->find(ops->ctx, label);
    if (found != NULL) {
        *out = found;
        return 0;
    }
    const void *reg_out = NULL;
    int rc = ops->reg(ops->ctx, off, size, label, subtype, &reg_out);
    if (rc != 0) {
        *out = NULL;
        return rc;
    }
    if (reg_out == NULL) {
        *out = NULL;
        return -1;
    }
    *out = reg_out;
    return 0;
}

/* --- Просмотр области (только чтение) --- */
typedef int (*xlog_read_fn)(void *ctx, uint32_t off, void *buf, size_t n);

typedef struct {
    uint32_t sectors;
    uint32_t blank;
    uint32_t first_nonblank;
    uint32_t crc32;
    int err;
} xlog_scan_t;

/* CRC-32 IEEE, полином 0xEDB88320; вызывающий передаёт 0 для начала, результат — для продолжения */
static inline uint32_t xlog_crc32(uint32_t crc, const void *p, size_t n) {
    crc ^= 0xFFFFFFFFu;
    const uint8_t *buf = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Все байты равны 0xFF */
static inline bool xlog_blank(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0xFFu) return false;
    }
    return true;
}

/* Последовательное чтение по секторам; size кратен XLOG_SECTOR */
static inline xlog_scan_t xlog_scan(xlog_read_fn rd, void *ctx, uint32_t size, uint8_t *buf) {
    xlog_scan_t s;
    s.sectors = 0u;
    s.blank = 0u;
    s.first_nonblank = 0xFFFFFFFFu;
    s.crc32 = 0u;
    s.err = 0;
    uint32_t total = size / XLOG_SECTOR;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t off = i * XLOG_SECTOR;
        int rc = rd(ctx, off, buf, (size_t)XLOG_SECTOR);
        if (rc != 0) {
            s.err = rc;
            break;
        }
        s.sectors++;
        s.crc32 = xlog_crc32(s.crc32, buf, (size_t)XLOG_SECTOR);
        if (xlog_blank(buf, (size_t)XLOG_SECTOR)) {
            s.blank++;
        } else {
            if (s.first_nonblank == 0xFFFFFFFFu) {
                s.first_nonblank = off;
            }
        }
    }
    return s;
}
