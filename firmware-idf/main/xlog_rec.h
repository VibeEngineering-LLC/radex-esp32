#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include "xlog_part.h"

/* ====== Константы ====== */
#define XLOG_REC        32u
#define XLOG_CELLS      128u
#define XLOG_NSECT      1024u
#define XLOG_RING_FIRST 4u
#define XLOG_RING_N     1020u
#define XLOG_RING_LAST  (XLOG_RING_FIRST + XLOG_RING_N - 1u)
#define XLOG_CAP        (XLOG_RING_N * (XLOG_CELLS - 1u))
#define XLOG_META_LEN   64u
#define XLOG_META_A     0u
#define XLOG_META_B     8192u
#define XLOG_T_LIVE     0xA1u
#define XLOG_T_HDR      0xAEu
#define XLOG_F_TS_OK    0x01u
#define XLOG_F_DEV_OK   0x02u
#define XLOG_HDR_MAGIC  0x43535852u
#define XLOG_T10_NONE   (-32768)
#define XLOG_RH_NONE    0xFFu

enum { XR_EMPTY = 0, XR_TORN = 1, XR_LIVE = 2, XR_HDR = 3, XR_SKIP = 4, XR_ARCH = 5, XR_IMP = 6 };

/* ====== Little-endian helpers ====== */
static inline void xlog_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void xlog_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t xlog_get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t xlog_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void xlog_putf(uint8_t *p, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    xlog_put32(p, bits);
}

static inline float xlog_getf(const uint8_t *p)
{
    uint32_t bits = xlog_get32(p);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

/* ====== CRC ячейки ====== */
static inline void xlog_seal(uint8_t r[32])
{
    xlog_put32(r + 28, xlog_crc32(0u, r, 28u));
}

static inline bool xlog_crc_ok(const uint8_t r[32])
{
    return xlog_get32(r + 28) == xlog_crc32(0u, r, 28u);
}

/* ====== Классификация ячейки ====== */
static inline int xlog_classify(const uint8_t r[32])
{
    if (xlog_blank(r, 32u)) return XR_EMPTY;
    if (!xlog_crc_ok(r))    return XR_TORN;
    if ((r[0] >> 4) != 0xA) return XR_TORN;
    if (r[0] == XLOG_T_LIVE) return XR_LIVE;
    if (r[0] == XLOG_T_HDR)  return XR_HDR;
    if (r[0] == 0xA2u)       return XR_ARCH;   /* Э2 */
    if (r[0] == 0xA3u)       return XR_IMP;
    return XR_SKIP;
}

/* ====== Преобразования значений ====== */
static inline int16_t xlog_t10(float t)
{
    if (isnan(t) || t < -60.0f || t > 90.0f) return (int16_t)XLOG_T10_NONE;
    return (int16_t)lroundf(t * 10.0f);
}

static inline uint8_t xlog_rh(float h)
{
    if (isnan(h) || h < 0.0f || h > 100.0f) return XLOG_RH_NONE;
    return (uint8_t)lroundf(h);
}

/* ====== LIVE-запись ====== */
typedef struct {
    uint8_t  flags;
    char     tsrc;
    uint8_t  rh;
    uint32_t ts;
    uint32_t up;
    float    radon;
    float    avg;
    uint32_t dev;
    int16_t  t10;
    uint16_t boot;
} xlog_live_t;

static inline void xlog_live_pack(uint8_t r[32], int ts_valid, int64_t ts,
                                  char tsrc, uint32_t up, float radon,
                                  float avg, int64_t dev, float temp,
                                  float hum, uint16_t boot)
{
    uint8_t flags = 0u;
    uint32_t ts_f = 0u;
    uint32_t dev_f = 0u;

    memset(r, 0, 32u);
    r[0] = (uint8_t)XLOG_T_LIVE;

    if (ts_valid && ts > 0 && ts <= (int64_t)0xFFFFFFFFu) {
        flags |= (uint8_t)XLOG_F_TS_OK;
        ts_f = (uint32_t)ts;
        r[2] = (uint8_t)tsrc;
    } else {
        r[2] = 'p';
    }

    if (dev > 0 && dev <= (int64_t)0xFFFFFFFFu) {
        flags |= (uint8_t)XLOG_F_DEV_OK;
        dev_f = (uint32_t)dev;
    }

    r[1] = flags;
    r[3] = xlog_rh(hum);
    xlog_put32(r + 4,  ts_f);
    xlog_put32(r + 8,  up);
    xlog_putf (r + 12, radon);
    xlog_putf (r + 16, avg);
    xlog_put32(r + 20, dev_f);
    xlog_put16(r + 24, (uint16_t)xlog_t10(temp));
    xlog_put16(r + 26, boot);
    xlog_seal(r);
}

static inline bool xlog_live_unpack(const uint8_t r[32], xlog_live_t *o)
{
    if (xlog_classify(r) != XR_LIVE) return false;
    o->flags  = r[1];
    o->tsrc   = (char)r[2];
    o->rh     = r[3];
    o->ts     = xlog_get32(r + 4);
    o->up     = xlog_get32(r + 8);
    o->radon  = xlog_getf(r + 12);
    o->avg    = xlog_getf(r + 16);
    o->dev    = xlog_get32(r + 20);
    o->t10    = (int16_t)xlog_get16(r + 24);
    o->boot   = xlog_get16(r + 26);
    return true;
}

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#ifndef XLOG_FMT
#if defined(CONFIG_RADEX_VARIANT_USB) && CONFIG_RADEX_VARIANT_USB
#define XLOG_FMT 2u
#else
#define XLOG_FMT 1u
#endif
#endif
#define XLOG_T_ARCH 0xA2u
#define XLOG_T_IMP  0xA3u
#define XLOG_A_BAD  0x01u

/* --- 2. record-type predicate --- */
static inline int xlog_is_rec(int c)
{
    return (c == (int)XR_LIVE || c == (int)XR_SKIP ||
            c == (int)XR_ARCH || c == (int)XR_IMP) ? 1 : 0;
}

/* --- 3. ARCH record --- */
typedef struct {
    uint8_t  flags;   /* bit0 XLOG_A_BAD */
    uint8_t  sess;
    uint8_t  dflags;
    uint8_t  rh;      /* 0xFF = none */
    uint16_t idx;
    uint16_t gidx;
    uint32_t t2000;
    uint32_t ts;
    float    oa;
    float    avg;
    int16_t  t10;     /* -32768 = none */
} xlog_arch_t;

static inline int16_t xlog_t10_dev(int32_t raw)
{
    if (raw >= -600 && raw <= 900)
        return (int16_t)raw;
    return (int16_t)XLOG_T10_NONE;
}

static inline uint8_t xlog_rh_dev(uint32_t raw)
{
    if (raw <= 100u)
        return (uint8_t)raw;
    return (uint8_t)XLOG_RH_NONE;
}

static inline void xlog_arch_pack(uint8_t r[32], const xlog_arch_t *a)
{
    memset(r, 0, 32);
    r[0]  = (uint8_t)XLOG_T_ARCH;
    r[1]  = a->flags & 0x01u;
    r[2]  = a->sess;
    r[3]  = a->dflags;
    xlog_put16(r + 4,  a->idx);
    xlog_put16(r + 6,  a->gidx);
    xlog_put32(r + 8,  a->t2000);
    xlog_put32(r + 12, a->ts);
    xlog_putf(r + 16,  a->oa);
    xlog_putf(r + 20,  a->avg);
    xlog_put16(r + 24, (uint16_t)a->t10);
    r[26] = a->rh;
    r[27] = 0xFFu;
    xlog_seal(r);
}

static inline bool xlog_arch_unpack(const uint8_t r[32], xlog_arch_t *o)
{
    if (xlog_classify(r) != (int)XR_ARCH)
        return false;
    o->flags  = r[1] & 0x01u;
    o->sess   = r[2];
    o->dflags = r[3];
    o->idx    = xlog_get16(r + 4);
    o->gidx   = xlog_get16(r + 6);
    o->t2000  = xlog_get32(r + 8);
    o->ts     = xlog_get32(r + 12);
    o->oa     = xlog_getf(r + 16);
    o->avg    = xlog_getf(r + 20);
    o->t10    = (int16_t)xlog_get16(r + 24);
    o->rh     = r[26];
    return true;
}

/* --- 4. IMP record --- */
typedef struct {
    int32_t  ts;
    float    radon;
    float    avg;
    int16_t  t10;     /* -32768 = none */
    uint8_t  rh;      /* 0xFF = none */
    uint32_t batch;
} xlog_imp_t;

static inline void xlog_imp_pack(uint8_t r[32], const xlog_imp_t *a)
{
    memset(r, 0, 32);
    r[0]  = (uint8_t)XLOG_T_IMP;
    r[1]  = 0u;
    r[2]  = 0xFFu;
    r[3]  = 0xFFu;
    xlog_put32(r + 4,  (uint32_t)a->ts);
    xlog_putf(r + 8,   a->radon);
    xlog_putf(r + 12,  a->avg);
    xlog_put16(r + 16, (uint16_t)a->t10);
    r[18] = a->rh;
    r[19] = 0xFFu;
    xlog_put32(r + 20, a->batch);
    r[24] = 0xFFu;
    r[25] = 0xFFu;
    r[26] = 0xFFu;
    r[27] = 0xFFu;
    xlog_seal(r);
}

static inline bool xlog_imp_unpack(const uint8_t r[32], xlog_imp_t *o)
{
    if (xlog_classify(r) != (int)XR_IMP)
        return false;
    o->ts     = (int32_t)xlog_get32(r + 4);
    o->radon  = xlog_getf(r + 8);
    o->avg    = xlog_getf(r + 12);
    o->t10    = (int16_t)xlog_get16(r + 16);
    o->rh     = r[18];
    o->batch  = xlog_get32(r + 20);
    return true;
}

/* --- 5. metadata format query --- */
static inline uint16_t xlog_meta_fmt(const uint8_t m[64])
{
    if (memcmp(m, "RXLGMETA", 8u) == 0 &&
        xlog_get32(m + 60) == xlog_crc32(0u, m, 60u))
        return xlog_get16(m + 8);
    return 0u;
}
/* ====== Заголовок сектора ====== */
static inline void xlog_hdr_pack(uint8_t r[32], uint32_t seq, uint16_t boot)
{
    memset(r, 0xFF, 32u);
    r[0] = (uint8_t)XLOG_T_HDR;
    r[1] = 1u;
    r[2] = 0xFFu;
    r[3] = 0xFFu;
    xlog_put32(r + 4,  XLOG_HDR_MAGIC);
    xlog_put32(r + 8,  seq);
    xlog_put16(r + 12, boot);
    /* 14..27 уже 0xFF от memset */
    xlog_seal(r);
}

static inline bool xlog_hdr_ok(const uint8_t r[32], uint32_t *seq, uint16_t *boot)
{
    if (!xlog_crc_ok(r))          return false;
    if (r[0] != (uint8_t)XLOG_T_HDR) return false;
    if (r[1] != 1u)               return false;
    if (xlog_get32(r + 4) != XLOG_HDR_MAGIC) return false;
    uint32_t s = xlog_get32(r + 8);
    if (s == 0u)                  return false;
    if (seq)  *seq  = s;
    if (boot) *boot = xlog_get16(r + 12);
    return true;
}

/* ====== Суперблок (64 байта) ====== */
static inline void xlog_meta_pack(uint8_t m[64], uint32_t gen, uint16_t created_boot)
{
    memset(m, 0xFF, 64u);
    /* [0..7] "RXLGMETA" */
    m[0] = 'R'; m[1] = 'X'; m[2] = 'L'; m[3] = 'G';
    m[4] = 'M'; m[5] = 'E'; m[6] = 'T'; m[7] = 'A';
    xlog_put16(m + 8,  XLOG_FMT);      /* fmt: 1 BLE, 2 USB (Э2.2) */
    xlog_put16(m + 10, 64u);           /* hdr_len */
    xlog_put32(m + 12, gen);           /* gen */
    xlog_put32(m + 16, 0x400000u);     /* region_size */
    xlog_put16(m + 20, 4096u);         /* sector */
    xlog_put16(m + 22, 32u);           /* rec */
    xlog_put16(m + 24, 4u);            /* ring_first */
    xlog_put16(m + 26, 1020u);         /* ring_n */
    xlog_put32(m + 28, 0u);            /* payload_len */
    xlog_put32(m + 32, 0xFFFFFFFFu);   /* payload_crc */
    xlog_put16(m + 36, created_boot);
    /* 38..59 — 0xFF от memset */
    xlog_put32(m + 60, xlog_crc32(0u, m, 60u));
}

static inline bool xlog_meta_ok(const uint8_t m[64])
{
    if (memcmp(m, "RXLGMETA", 8u) != 0) return false;
    if (xlog_get32(m + 60) != xlog_crc32(0u, m, 60u)) return false;
    if (xlog_get16(m + 8)  != XLOG_FMT) return false;
    if (xlog_get16(m + 10) != 64u)    return false;
    if (xlog_get32(m + 16) != 0x400000u) return false;
    if (xlog_get16(m + 20) != 4096u)  return false;
    if (xlog_get16(m + 22) != 32u)    return false;
    if (xlog_get16(m + 24) != 4u)     return false;
    if (xlog_get16(m + 26) != 1020u)  return false;
    return true;
}
