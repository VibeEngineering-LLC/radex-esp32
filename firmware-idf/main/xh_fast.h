#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include "dev_clock.h"

/* ── xhf_q100 ─────────────────────────────────────────────────────────────── */
static inline bool xhf_q100(float x, uint32_t *q)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));

    /* NaN, Inf, or |x| >= 131072 → reject */
    if ((bits & 0x7FFFFFFFu) >= 0x48000000u)
        return false;

    uint32_t exp  = (bits >> 23) & 0xFFu;
    uint32_t mant = bits & 0x7FFFFFu;

    if (exp != 0u) {
        mant |= 0x800000u;
    } else {
        exp = 1u;
    }

    /* |x| = mant * 2^(exp - 150);  we need |x|*100 = (mant*100) >> (150-exp) */
    uint32_t shift = 150u - exp;          /* always in [7, 149] here */
    uint64_t p     = (uint64_t)mant * 100u;

    if (shift > 40u) {
        *q = 0u;
        return true;
    }

    uint64_t whole = p >> shift;
    uint64_t mask  = (1ULL << shift) - 1ULL;
    uint64_t rem   = p & mask;
    uint64_t half  = 1ULL << (shift - 1u);

    if (rem == half)
        return false;                     /* exact tie → caller's slow path */

    *q = (uint32_t)(whole + (rem > half ? 1u : 0u));
    return true;
}

/* ── xhf_r2 ────────────────────────────────────────────────────────────────── */
static inline bool xhf_r2(float x, float *out)
{
    uint32_t q;
    if (!xhf_q100(x, &q))
        return false;
    *out = copysignf((float)q / 100.0f, x);
    return true;
}

/* ── xhf_u64 helper ────────────────────────────────────────────────────────── */
static inline char *xhf_u64(char *p, uint64_t v)
{
    if (v < 0x100000000ULL) {
        uint32_t u = (uint32_t)v;
        char tmp[10];
        int i = 0;
        do {
            tmp[i++] = (char)('0' + u % 10u);
            u /= 10u;
        } while (u != 0u);
        while (i > 0)
            *p++ = tmp[--i];
        return p;
    }
    char tmp[20];
    int i = 0;
    do {
        tmp[i++] = (char)('0' + (int)(v % 10ULL));
        v /= 10ULL;
    } while (v != 0ULL);
    while (i > 0)
        *p++ = tmp[--i];
    return p;
}

/* ── xhf_row ───────────────────────────────────────────────────────────────── */
static inline int xhf_row(char *b, size_t n, uint32_t ts,
                          float oa, float avg, int t10,
                          unsigned rh, bool has_dev, int64_t dev, char tag)
{
    if (n < 112u)
        return 0;

    uint32_t qoa, qavg;
    if (!xhf_q100(oa,  &qoa))  return 0;
    if (!xhf_q100(avg, &qavg)) return 0;

    uint32_t bits_oa, bits_avg;
    memcpy(&bits_oa,  &oa,  4);
    memcpy(&bits_avg, &avg, 4);
    bool neg_oa  = (bits_oa  & 0x80000000u) != 0u;
    bool neg_avg = (bits_avg & 0x80000000u) != 0u;

    char *p = b;

    /* %u  ts */
    p = xhf_u64(p, (uint64_t)ts);
    *p++ = ',';

    /* %.2f  oa */
    if (neg_oa) *p++ = '-';
    uint32_t ip = qoa / 100u, fp = qoa % 100u;
    p = xhf_u64(p, (uint64_t)ip);
    *p++ = '.';
    *p++ = (char)('0' + fp / 10u);
    *p++ = (char)('0' + fp % 10u);
    *p++ = ',';

    /* %.2f  avg */
    if (neg_avg) *p++ = '-';
    ip = qavg / 100u;
    fp = qavg % 100u;
    p = xhf_u64(p, (uint64_t)ip);
    *p++ = '.';
    *p++ = (char)('0' + fp / 10u);
    *p++ = (char)('0' + fp % 10u);
    *p++ = ',';

    /* %.1f  t10/10 */
    if (t10 < 0) {
        *p++ = '-';
        uint32_t u = (uint32_t)(~(uint32_t)(uint32_t)t10) + 1u;
        p = xhf_u64(p, (uint64_t)(u / 10u));
        *p++ = '.';
        *p++ = (char)('0' + u % 10u);
    } else {
        uint32_t u = (uint32_t)t10;
        p = xhf_u64(p, (uint64_t)(u / 10u));
        *p++ = '.';
        *p++ = (char)('0' + u % 10u);
    }
    *p++ = ',';

    /* %u  rh */
    p = xhf_u64(p, (uint64_t)rh);
    *p++ = ',';

    /* literal 1 */
    *p++ = '1';
    *p++ = ',';

    /* %s  devtext */
    if (has_dev) {
        if (dev < 0) {
            *p++ = '-';
            p = xhf_u64(p, 0ULL - (uint64_t)dev);
        } else {
            p = xhf_u64(p, (uint64_t)dev);
        }
    }
    *p++ = ',';

    /* %c  tag */
    *p++ = tag;
    *p++ = '\n';

    /* NUL */
    *p = '\0';

    return (int)(p - b);   /* без завершающего NUL: p стоит на нём */
}

/* ── Time cache ────────────────────────────────────────────────────────────── */
typedef struct {
    int64_t  off;
    uint32_t day;
    uint8_t  st;          /* 0=empty  1=offset stable  2=offset varies */
} xhf_day_t;

static inline int64_t xhf_dev_epoch(xhf_day_t *c, uint32_t s2000)
{
    uint32_t day = s2000 / 86400u;

    if (c->st == 0u || c->day != day) {
        uint32_t a0 = day * 86400u;
        uint32_t a1 = a0 + 86399u;
        int64_t  o0 = radex_s2000_epoch(a0) - (int64_t)a0;
        int64_t  o1 = radex_s2000_epoch(a1) - (int64_t)a1;
        c->day = day;
        c->off = o0;
        c->st  = (uint8_t)((o0 == o1) ? 1u : 2u);
    }

    if (c->st == 1u)
        return (int64_t)s2000 + c->off;

    return radex_s2000_epoch(s2000);
}
