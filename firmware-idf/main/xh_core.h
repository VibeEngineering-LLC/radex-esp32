#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "xlog_rec.h"
#include "hist_merge.h"
#include "dev_clock.h"
#include "xh_fast.h"

typedef struct {
    uint32_t ts;      /* @0 unix time */
    uint32_t t2000;   /* @4 device clock, 0 for imported rows */
    float    oa;      /* @8 */
    float    avg;     /* @12 */
    int16_t  t10;     /* @16 temperature x10, XLOG_T10_NONE = none */
    uint8_t  rh;      /* @18 humidity %, XLOG_RH_NONE = none */
    char     src;     /* @19 'a' archive, 'i' import */
} xh_row_t;
typedef char xh_row_size_check[(sizeof(xh_row_t) == 20) ? 1 : -1];
typedef struct { xh_row_t *r; uint32_t n; uint32_t cap; uint32_t pend; } xhc_t;   /* pend — В6: строки пакета за n */
typedef struct { int64_t from, to; uint32_t gen; uint32_t i; uint32_t last_ts; uint8_t hdr, any, pos_ok; xhf_day_t day; } xhs_t;

/* ---- binary search ---- */

static inline uint32_t xhc_lb(const xhc_t *c, uint32_t ts) {
    uint32_t lo = 0, hi = c->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->r[mid].ts < ts) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline uint32_t xhc_ub(const xhc_t *c, uint32_t ts) {
    uint32_t lo = 0, hi = c->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->r[mid].ts <= ts) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* ---- insert / remove ---- */

static inline int xhc_insert(xhc_t *c, const xh_row_t *row) {
    if (c->n == c->cap) {
        if (c->cap == 0 || row->ts < c->r[0].ts) return -1;
        /* evict oldest */
        memmove(&c->r[0], &c->r[1], (c->n - 1) * sizeof(xh_row_t));
        c->n--;
    }
    uint32_t pos = xhc_ub(c, row->ts);
    memmove(&c->r[pos + 1], &c->r[pos], (c->n - pos) * sizeof(xh_row_t));
    c->r[pos] = *row;
    c->n++;
    return 0;
}

static inline int xhc_remove(xhc_t *c, char src, uint32_t ts, uint32_t t2000) {
    uint32_t lo = xhc_lb(c, ts), hi = xhc_ub(c, ts);
    for (uint32_t i = lo; i < hi; i++) {
        if (c->r[i].src == src && c->r[i].t2000 == t2000) {
            memmove(&c->r[i], &c->r[i + 1], (c->n - i - 1) * sizeof(xh_row_t));
            c->n--;
            return 1;
        }
    }
    return 0;
}

static inline bool xhc_has_ts(const xhc_t *c, uint32_t ts) {
    uint32_t p = xhc_lb(c, ts);
    return p < c->n && c->r[p].ts == ts;
}

/* ---- record decode ---- */

static inline bool xhc_row_from_rec(const uint8_t rec[32], xh_row_t *o) {
    xlog_arch_t a;
    if (xlog_arch_unpack(rec, &a) && (a.flags & XLOG_A_BAD) == 0) {
        o->ts = a.ts;
        o->t2000 = a.t2000;
        o->oa = a.oa;
        o->avg = a.avg;
        o->t10 = a.t10;
        o->rh = a.rh;
        o->src = 'a';
        return true;
    }
    xlog_imp_t m;
    if (xlog_imp_unpack(rec, &m) && m.ts > 0) {
        o->ts = (uint32_t)m.ts;
        o->t2000 = 0;
        o->oa = m.radon;
        o->avg = m.avg;
        o->t10 = m.t10;
        o->rh = m.rh;
        o->src = 'i';
        return true;
    }
    return false;
}

static inline int xhc_load_rec(xhc_t *c, const uint8_t rec[32]) {
    xh_row_t row;
    if (!xhc_row_from_rec(rec, &row)) return 1;
    return xhc_insert(c, &row);
}

/* порядок копии: время, затем источник ('a' раньше 'i'), затем часы прибора */
static inline int xh_row_key_cmp(const void *pa, const void *pb) {
    const xh_row_t *a = (const xh_row_t *)pa;
    const xh_row_t *b = (const xh_row_t *)pb;
    if (a->ts != b->ts) return a->ts < b->ts ? -1 : 1;
    if (a->src != b->src) return a->src < b->src ? -1 : 1;
    if (a->t2000 != b->t2000) return a->t2000 < b->t2000 ? -1 : 1;
    return 0;
}

/* В6: строки стираемого сектора убираются одним проходом сжатия, а не сдвигом всей копии на каждую */
static inline uint32_t xhc_evict_sector(xhc_t *c, const uint8_t *sec) {
    static xh_row_t set[XLOG_CELLS];
    uint32_t ns = 0;
    for (uint32_t i = 1; i < XLOG_CELLS; i++) {
        if (xhc_row_from_rec(sec + i * XLOG_REC, &set[ns])) ns++;
    }
    if (ns == 0) return 0;
    qsort(set, ns, sizeof set[0], xh_row_key_cmp);
    uint32_t w = 0;
    for (uint32_t i = 0; i < c->n; i++) {
        const xh_row_t *x = &c->r[i];
        if (x->ts >= set[0].ts && x->ts <= set[ns - 1].ts &&
            bsearch(x, set, ns, sizeof set[0], xh_row_key_cmp) != NULL) continue;
        c->r[w++] = *x;
    }
    uint32_t removed = c->n - w;
    if (removed > 0 && c->pend > 0)
        memmove(&c->r[w], &c->r[c->n], (size_t)c->pend * sizeof(xh_row_t));
    c->n = w;
    return removed;
}

#define XHC_BULK 1
#define XHC_IMP_GAP 300u   /* с: строка импорта ближе к старейшей записи прибора — то же измерение */
/* В5: строка импорта с меткой позже (старейшая запись прибора в копии − XHC_IMP_GAP) не показывается — за этот период
   источник прибор (то же правило, что при импорте, xhc_imp_filter). Один проход; возврат — убрано строк. */
static inline uint32_t xhc_imp_shadow(xhc_t *c) {
    uint32_t i = 0;
    while (i < c->n && c->r[i].src != 'a') i++;
    if (i == c->n) return 0;
    uint32_t amin = c->r[i].ts, w = 0;
    for (i = 0; i < c->n; i++) {
        if (c->r[i].src == 'i' && (uint64_t)c->r[i].ts + XHC_IMP_GAP >= amin) continue;
        c->r[w++] = c->r[i];
    }
    uint32_t removed = c->n - w;
    c->n = w;
    return removed;
}

/* В6: пакет — строки дописываются за видимой частью (n не растёт, читатели их не видят), xhc_bulk_end упорядочивает
   один раз: хвост пакета, и всю копию — только если хвост не продолжает её. Возврат — добавлено строк. */
static inline uint32_t xhc_bulk_end(xhc_t *c) {
    if (c->pend == 0) return 0;
    uint32_t n0 = c->n, add = c->pend;
    qsort(&c->r[n0], add, sizeof(xh_row_t), xh_row_key_cmp);
    c->n = n0 + add;
    c->pend = 0;
    if (n0 > 0 && xh_row_key_cmp(&c->r[n0 - 1], &c->r[n0]) > 0)
        qsort(c->r, c->n, sizeof(xh_row_t), xh_row_key_cmp);
    xhc_imp_shadow(c);
    return add;
}

/* копия полна — пакет закрывается, строка идёт обычной вставкой с вытеснением старейшей */
static inline int xhc_bulk_add(xhc_t *c, const xh_row_t *row) {
    if (c->n + c->pend >= c->cap) {
        xhc_bulk_end(c);
        return xhc_insert(c, row);
    }
    c->r[c->n + c->pend] = *row;
    c->pend++;
    return 0;
}

static inline int xhc_bulk_rec(xhc_t *c, const uint8_t rec[32]) {
    xh_row_t row;
    if (!xhc_row_from_rec(rec, &row)) return 1;
    return xhc_bulk_add(c, &row);
}
/* ---- formatting ---- */

static inline int xhc_fmt(char *b, size_t n, const xh_row_t *x) {
    float temp = (x->t10 == XLOG_T10_NONE) ? NAN : (float)x->t10 / 10.0f;
    float hum  = (x->rh  == XLOG_RH_NONE)  ? NAN : (float)x->rh;
    radon_arch_row_t a;
    a.ts = (int64_t)x->ts;
    a.radon = x->oa;
    a.radon_avg = x->avg;
    a.temp = temp;
    a.hum = hum;
    hist_tail_t tl;
    tl.has_dev = (x->src == 'a');
    tl.skew = (int64_t)x->ts - (x->src == 'a' ? radex_s2000_epoch(x->t2000) : 0);
    tl.tag = (x->src == 'a') ? "a" : "i";
    return hist_row_fmt(b, n, &a, 1u, &tl);
}

/* та же строка без printf и без mktime на строку; что не берёт быстрый путь — прежним xhc_fmt */
static inline int xhc_fmt_c(xhf_day_t *c, char *b, size_t n, const xh_row_t *x) {
    bool dev = (x->src == 'a');
    if ((dev || x->src == 'i') && x->t10 != XLOG_T10_NONE && x->rh != XLOG_RH_NONE) {
        int len = xhf_row(b, n, x->ts, x->oa, x->avg, x->t10, x->rh, dev, dev ? xhf_dev_epoch(c, x->t2000) : 0, x->src);
        if (len > 0) return len;
    }
    return xhc_fmt(b, n, x);
}

/* ---- CSV stream cursor ---- */

static inline void xhs_init(xhs_t *s, int64_t from, int64_t to) {
    memset(s, 0, sizeof(*s));
    s->from = from;
    s->to = to;
}

static inline int xhs_next(xhs_t *s, const xhc_t *c, uint32_t gen, char *b, size_t n) {
    /* first call: emit header */
    if (!s->hdr) {
        s->hdr = 1;
        size_t hl = strlen(RADON_CSV_HEADER_TXT);
        if (n > hl) memcpy(b, RADON_CSV_HEADER_TXT, hl + 1);
        else if (n > 0) b[0] = '\0';
        return (int)hl;
    }
    /* (re)initialise position on generation change */
    if (!s->pos_ok || s->gen != gen) {
        s->gen = gen;
        s->pos_ok = 1;
        uint32_t lo;
        if (s->from < 0) lo = 0;
        else if (s->from > (int64_t)UINT32_MAX) lo = UINT32_MAX;
        else lo = (uint32_t)s->from;
        s->i = s->any ? xhc_ub(c, s->last_ts) : xhc_lb(c, lo);
    }
    /* advance to next valid row */
    for (;;) {
        if (s->i >= c->n) return 0;
        const xh_row_t *x = &c->r[s->i];
        if ((int64_t)x->ts > s->to) return 0;
        if ((int64_t)x->ts < s->from) { s->i++; continue; }
        s->i++;
        s->last_ts = x->ts;
        s->any = 1;
        int len = xhc_fmt_c(&s->day, b, n, x);
        if (len <= 0 || (size_t)len >= n) continue; /* skip malformed */
        return len;
    }
}

/* ---- import filter ---- */

static inline int xh_row_cmp(const void *pa, const void *pb) {
    const xh_row_t *a = (const xh_row_t *)pa;
    const xh_row_t *b = (const xh_row_t *)pb;
    if (a->ts < b->ts) return -1;
    if (a->ts > b->ts) return 1;
    return 0;
}

static inline uint32_t xhc_imp_filter(xh_row_t *rows, uint32_t n,
                                      uint32_t arch_min_ts, const xhc_t *copy) {
    qsort(rows, n, sizeof(xh_row_t), xh_row_cmp);
    uint32_t kept = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (arch_min_ts != 0 && (uint64_t)rows[k].ts + XHC_IMP_GAP >= arch_min_ts) continue;
        if (xhc_has_ts(copy, rows[k].ts)) continue;
        if (kept > 0 && rows[k].ts == rows[kept - 1].ts) continue;
        rows[kept] = rows[k];
        kept++;
    }
    return kept;
}
