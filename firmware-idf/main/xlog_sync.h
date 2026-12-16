#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include "xlog_rec.h"
#include "radex_archive.h"
#define XSYNC_RING 10000u

/* ── types ─────────────────────────────────────────────────────────────── */

typedef struct {
    int      have;
    uint8_t  sess;
    uint16_t idx;
    uint16_t gidx;
    uint32_t t2000;
    uint32_t oa_bits;
    uint32_t avg_bits;
    int64_t  off;       /* В2: поправка часов у записи якоря, ts - t2000 */
    int      check;     /* rc15: точки после якоря могут уже лежать в журнале — сверить перед записью */
} xsync_anchor_t;

typedef struct {
    uint32_t t2000;
    uint32_t oa_bits;
    uint16_t idx;
    uint8_t  sess;
    uint8_t  dup;
    uint32_t pos;
} xsync_key_t;

typedef struct {
    int  (*header)(void *u, uint16_t *last_gidx, uint32_t *total, int64_t *offset);
    int  (*read)  (void *u, uint32_t want, radex_arch_pt_t *pts, uint32_t *got);
    int  (*append)(void *u, const uint8_t rec[32]);
    int  (*iter)  (void *u, int (*cb)(void *c, const uint8_t rec[32]), void *c);
    void *u;
    radex_arch_pt_t *pts;   /* capacity XSYNC_RING */
    xsync_key_t     *keys;  /* capacity XSYNC_RING */
    int poll_s;
} xsync_io_t;

typedef struct {
    uint32_t total, read, written, dup;
    int rescan;
} xsync_res_t;

/* ── helpers ───────────────────────────────────────────────────────────── */

/* float → raw bits */
static inline uint32_t xsync_fbits(float f)
{
    uint32_t b;
    memcpy(&b, &f, sizeof b);
    return b;
}

/* populate anchor from a packed archive record */
static inline void xsync_anchor_from(xsync_anchor_t *a, const xlog_arch_t *r)
{
    a->have    = 1;
    a->sess    = r->sess;
    a->idx     = r->idx;
    a->gidx    = r->gidx;
    a->t2000   = r->t2000;
    a->oa_bits = xsync_fbits(r->oa);
    a->avg_bits= xsync_fbits(r->avg);
    a->off     = (int64_t)r->ts - (int64_t)r->t2000;
}

/* rc15: якорь при старте — последняя по порядку записи ARCH; после перевода часов она может быть старше других */
#define XSYNC_ANCHOR_BOOT 1
static inline void xsync_anchor_load(xsync_anchor_t *a, const xlog_arch_t *r)
{
    xsync_anchor_from(a, r);
    a->check = 1;
}
/* does anchor match a raw archive point? */
static inline bool xsync_anchor_eq(const xsync_anchor_t *a, const radex_arch_pt_t *p)
{
    return a->have
        && a->sess     == p->sess
        && a->idx      == p->idx
        && a->t2000    == p->t
        && a->oa_bits  == xsync_fbits(p->oa)
        && a->avg_bits == xsync_fbits(p->avg);
}

/* qsort comparator: t2000, oa_bits, idx, sess (no subtraction) */
static inline int xsync_key_cmp(const void *x, const void *y)
{
    const xsync_key_t *a = (const xsync_key_t *)x;
    const xsync_key_t *b = (const xsync_key_t *)y;
    if (a->t2000   < b->t2000)   return -1;
    if (a->t2000   > b->t2000)   return  1;
    if (a->oa_bits < b->oa_bits) return -1;
    if (a->oa_bits > b->oa_bits) return  1;
    if (a->idx     < b->idx)     return -1;
    if (a->idx     > b->idx)     return  1;
    if (a->sess    < b->sess)    return -1;
    if (a->sess    > b->sess)    return  1;
    return 0;
}

/* build a packed archive record from a raw point + ring position */
static inline void xsync_arch_from_pt(xlog_arch_t *a, const radex_arch_pt_t *p,
                                      uint16_t gidx, int64_t offset)
{
    a->flags  = (p->skip == 1 || p->skip == 3) ? XLOG_A_BAD : 0;
    a->sess   = p->sess;
    a->dflags = p->dflags;
    a->idx    = p->idx;
    a->gidx   = gidx;
    a->t2000  = p->t;
    a->ts     = (uint32_t)((int64_t)p->t + offset);
    a->oa     = p->oa;
    a->avg    = p->avg;
    a->t10    = xlog_t10_dev((int32_t)p->t10);
    a->rh     = xlog_rh_dev((uint32_t)p->rh);
}

/* ── duplicate-detection callback ──────────────────────────────────────── */

struct xsync_dupctx {
    xsync_key_t *keys;
    uint32_t     n;
};

static inline int xsync_dup_cb(void *c, const uint8_t rec[32])
{
    struct xsync_dupctx *ctx = (struct xsync_dupctx *)c;
    xlog_arch_t a;
    xsync_key_t k;

    if (!xlog_arch_unpack(rec, &a))
        return 0;          /* not an ARCH record */

    k.t2000   = a.t2000;
    k.oa_bits = xsync_fbits(a.oa);
    k.idx     = a.idx;
    k.sess    = a.sess;

    /* binary search: first position where cmp >= 0 */
    uint32_t lo = 0, hi = ctx->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (xsync_key_cmp(&ctx->keys[mid], &k) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    /* mark this key and every contiguous equal successor: 1 — годная запись журнала, 2 — только негодная (В2) */
    uint8_t mark = (a.flags & XLOG_A_BAD) ? 2 : 1;
    while (lo < ctx->n && xsync_key_cmp(&ctx->keys[lo], &k) == 0) {
        if (ctx->keys[lo].dup != 1)
            ctx->keys[lo].dup = mark;
        lo++;
    }
    return 0;
}

#define XSYNC_HDR_FIX 1
/* В3: больше 26 сеансов (цепочка неполна), сумма перечисленных больше сквозного индекса — кольцо прибора перезаписано,
   записей в нём 10000. Общий с Bluetooth radex_archive.c отвечает на это ошибкой заголовка; синхронизация её снимает. */
static inline int xsync_hdr_fix(int rc, const radex_arch_hdr_t *h, radex_arch_info_t *info)
{
    if (rc != RADEX_ARCH_ERR_HEADER || h->chain_ok || h->n_sess == 0)
        return rc;
    uint32_t sum = 0;
    for (uint8_t i = 0; i < h->n_sess; i++)
        sum += h->sess[i].count;
    if (sum <= (uint32_t)h->last_gidx + 1u)
        return rc;
    info->total = XSYNC_RING;
    info->ring  = true;
    return RADEX_ARCH_OK;
}

#define XSYNC_OPEN_POLICY 1
#define XSYNC_OPEN_USE    0
#define XSYNC_OPEN_FORMAT 1
#define XSYNC_OPEN_RETRY  2
/* В4: журнал USB стирается только чужой (другой формат или не журнал): это переход между вариантами прошивки, то есть
   действие пользователя. Ошибка чтения при открытии журнал не стирает — открытие повторяется. */
static inline int xsync_open_policy(int ok, int foreign)
{
    if (ok) return XSYNC_OPEN_USE;
    if (foreign) return XSYNC_OPEN_FORMAT;
    return XSYNC_OPEN_RETRY;
}

static inline int xsync_read_n(const xsync_io_t *io, uint32_t want, xsync_res_t *res)
{
    uint32_t got = 0;
    int rc = io->read(io->u, want, io->pts, &got);
    if (rc != 0 || got != want)
        return -2;
    res->read = got;
    return 0;
}

/* отметка точек, уже лежащих в журнале: pts[0..n-1].skip = 255; -3 — журнал не прочитан */
static inline int xsync_mark_dups(const xsync_io_t *io, uint32_t n, xsync_res_t *res)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        io->keys[i].t2000   = io->pts[i].t;
        io->keys[i].oa_bits = xsync_fbits(io->pts[i].oa);
        io->keys[i].idx     = io->pts[i].idx;
        io->keys[i].sess    = io->pts[i].sess;
        io->keys[i].dup     = 0;
        io->keys[i].pos     = i;
    }
    qsort(io->keys, n, sizeof(io->keys[0]), xsync_key_cmp);

    struct xsync_dupctx ctx = { io->keys, n };
    if (io->iter(io->u, xsync_dup_cb, &ctx) < 0)
        return -3;

    /* mark duplicates: годная копия в журнале — всегда; только негодная — если и сейчас запись негодная (В2) */
    for (i = 0; i < n; i++) {
        uint8_t sk = io->pts[io->keys[i].pos].skip;
        if (io->keys[i].dup == 1 || (io->keys[i].dup == 2 && (sk == 1 || sk == 3))) {
            io->pts[io->keys[i].pos].skip = 255;
            res->dup++;
        }
    }
    return 0;
}

/* ── main entry ────────────────────────────────────────────────────────── */

static inline int xsync_run(const xsync_io_t *io, xsync_anchor_t *anc,
                            int64_t now, xsync_res_t *res)
{
    uint16_t  last_gidx;
    uint32_t  total, i, want;
    int64_t   offset;
    int       rc, rescan;
    xlog_arch_t a;
    uint8_t   rec[32];

    memset(res, 0, sizeof *res);

    /* a. header */
    rc = io->header(io->u, &last_gidx, &total, &offset);
    if (rc != 0)
        return rc > 0 ? 1 : -1;
    if (total > XSYNC_RING)
        total = XSYNC_RING;
    if (total == 0)
        return 0;
    /* В3: сквозной индекс ушёл назад от якоря, а заголовок дал меньше 10000 — при неполной цепочке сеансов кольцо прибора
       могло перезаписаться: читаем как полное, при отказе чтения — сколько сказал заголовок (прибор сброшен) */
    uint32_t hdr_total = total;
    if (anc->have && anc->gidx > last_gidx && total < XSYNC_RING)
        total = XSYNC_RING;

    /* b. incremental or full rescan? В2: поправка часов сдвинулась больше чем на 600 с — пересверка */
    rescan = 1;
    want   = total;
    if (anc->have && offset - anc->off <= 600 && anc->off - offset <= 600) {
        uint32_t delta = (last_gidx + XSYNC_RING - anc->gidx) % XSYNC_RING;
        if (delta + 1 <= total) {
            want   = delta + 1;
            rescan = 0;
        }
    }

    /* c+d. read device archive (newest first), check the boundary record */
    rc = xsync_read_n(io, want, res);
    if (rc == 0 && !rescan && !xsync_anchor_eq(anc, &io->pts[want - 1])) {
        rescan = 1;
        want   = total;
        rc = xsync_read_n(io, want, res);
    }
    if (rc != 0 && total != hdr_total) {
        rescan = 1;
        total  = hdr_total;
        want   = total;
        rc = xsync_read_n(io, want, res);
    }
    if (rc != 0)
        return -2;
    res->total = total;
    /* e. quality / skip marking */
    {
        radex_arch_mark_t mk;
        radex_arch_mark(io->pts, want, offset, now,
                        NULL, NULL, 0, 180,
                        radex_arch_lag_s(io->pts, want, io->poll_s),
                        &mk);
    }

    /* g+h. write to journal */
    if (!rescan) {
        /* skip pts[want-1] (already in journal); write want-2 … 0 */
        /* rc15: якорь взят из журнала при старте или прошлая запись сорвалась — точки после якоря могли быть записаны раньше (пересверка после перевода часов
           ставит якорь на новейшую точку, а последней в журнал ложится более старая): сверка с журналом, без чтения всего прибора */
        if (anc->check && want > 1 && xsync_mark_dups(io, want - 1, res) != 0)
            return -3;
        for (i = want - 1; i > 0; i--) {
            uint32_t idx = i - 1;                       /* want-2 … 0 (pts[want-1] — якорь, уже в журнале) */
            if (io->pts[idx].skip == 255)
                continue;
            uint16_t g = (uint16_t)((last_gidx + XSYNC_RING - idx % XSYNC_RING) % XSYNC_RING);
            xsync_arch_from_pt(&a, &io->pts[idx], g, offset);
            xlog_arch_pack(rec, &a);
            if (io->append(io->u, rec) != 0) {
                /* rc15: исход записи неизвестен — следующая синхронизация сверит с журналом */
                anc->check = 1;
                return -4;
            }
            res->written++;
            xsync_anchor_from(anc, &a);
        }
    } else {
        /* full rescan with duplicate suppression */
        res->rescan = 1;
        if (xsync_mark_dups(io, want, res) != 0)
            return -3;

        /* write want-1 … 0, skipping dups */
        for (i = want; i > 0; i--) {
            uint32_t idx = i - 1;
            if (io->pts[idx].skip == 255)
                continue;
            uint16_t g = (uint16_t)((last_gidx + XSYNC_RING - idx % XSYNC_RING) % XSYNC_RING);
            xsync_arch_from_pt(&a, &io->pts[idx], g, offset);
            xlog_arch_pack(rec, &a);
            if (io->append(io->u, rec) != 0) {
                anc->check = 1;
                return -4;
            }
            res->written++;
            xsync_anchor_from(anc, &a);
        }
    }

    /* i. anchor = newest record even if it was a dup */
    if (rescan || anc->check) {
        xsync_arch_from_pt(&a, &io->pts[0], last_gidx, offset);
        xsync_anchor_from(anc, &a);
    }
    anc->check = 0;

    return 0;
}
