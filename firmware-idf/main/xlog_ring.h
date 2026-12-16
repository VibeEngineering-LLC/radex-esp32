#pragma once
#include "xlog_rec.h"
#include <string.h>

typedef struct {
    int (*read)(void *ctx, uint32_t off, void *buf, size_t n);
    int (*write)(void *ctx, uint32_t off, const void *buf, size_t n);
    int (*erase)(void *ctx, uint32_t off, size_t n);
    void *ctx;
} xlog_ops_t;

enum { XS_OFF = 0, XS_OK = 1, XS_FOREIGN = 2, XS_FULL = 3, XS_ERROR = 4 };
#ifndef XLOG_WRAP
#define XLOG_WRAP (XLOG_FMT == 2u)   /* Э2: USB — кольцо ходит по кругу, старейший сектор вытесняется */
#endif

typedef struct {
    const xlog_ops_t *ops;
    uint8_t *buf;
    int      state;
    int      head;
    uint32_t head_seq;
    uint32_t pos;
    uint32_t used_sect;
    uint16_t boot;
    uint16_t head_boot;
    int      created;
    int      meta_rebuilt;
    int      meta_fixed;
    uint32_t n;
    uint32_t records;
    uint32_t torn;
    uint32_t wr_fail;
    uint32_t hdr_bad;      /* sectors with records and a damaged header, taken into the chain at open (never erased) */
    void   (*evict)(void *u, const uint8_t *sec);   /* Э2: called with the oldest sector before it is erased (wrap) */
    void    *evict_u;
    uint32_t evicted;      /* Э2: sectors erased by wrap */
    int      other_fmt;    /* Э2: a superblock with valid CRC but another format was found -> XS_FOREIGN */
} xlog_ring_t;

/* ---------- helpers ---------- */

static inline int xlog_next_sect(int s)
{
    if (s < 0 || s == (int)XLOG_RING_LAST)
        return (int)XLOG_RING_FIRST;
    return s + 1;
}

static inline int xlog_prev_sect(int s)
{
    if (s == (int)XLOG_RING_FIRST)
        return (int)XLOG_RING_LAST;
    return s - 1;
}

static inline uint32_t xlog_sect_off(int s)
{
    return (uint32_t)s * XLOG_SECTOR;
}

static inline int xlog_sect_has_ours(const uint8_t *sec)
{
    if (xlog_hdr_ok(sec, NULL, NULL)) return 1;
    for (uint32_t i = 0; i < XLOG_CELLS; i++) {
        int c = xlog_classify(sec + i * XLOG_REC);
        if (xlog_is_rec(c)) return 1;
    }
    return 0;
}

static inline int xlog_sect_busy(const uint8_t *sec, uint32_t expect_seq)
{
    for (uint32_t i = 1; i < XLOG_CELLS; i++) {
        int c = xlog_classify(sec + i * XLOG_REC);
        if (xlog_is_rec(c)) return 1;
    }
    uint32_t s = 0;
    if (xlog_hdr_ok(sec, &s, NULL)) return s != expect_seq;
    int c0 = xlog_classify(sec);
    return xlog_is_rec(c0);
}

static inline int xlog_sect_has_recs(const xlog_ops_t *ops, int s)
{
    for (uint32_t i = 1; i < XLOG_CELLS; i++) {
        uint8_t c[32];
        if (ops->read(ops->ctx, xlog_sect_off(s) + i * XLOG_REC, c, 32) != 0)
            return -1;
        int cl = xlog_classify(c);
        if (xlog_is_rec(cl)) return 1;
        if (cl == XR_EMPTY) return 0;
    }
    return 0;
}

static inline int xlog_meta_write(xlog_ring_t *r, uint32_t off, uint32_t gen, uint16_t created_boot)
{
    if (r->ops->erase(r->ops->ctx, off, 8192) != 0) return -1;
    uint8_t m[64];
    xlog_meta_pack(m, gen, created_boot);
    if (r->ops->write(r->ops->ctx, off, m, 64) != 0) return -1;
    uint8_t rb[64];
    if (r->ops->read(r->ops->ctx, off, rb, 64) != 0) return -1;
    if (memcmp(m, rb, 64) != 0) return -1;
    return 0;
}

static inline int xlog_meta_copy(xlog_ring_t *r, uint32_t off, const uint8_t m[64])
{
    if (r->ops->erase(r->ops->ctx, off, 8192) != 0) return -1;
    if (r->ops->write(r->ops->ctx, off, m, 64) != 0) return -1;
    uint8_t rb[64];
    if (r->ops->read(r->ops->ctx, off, rb, 64) != 0) return -1;
    if (memcmp(m, rb, 64) != 0) return -1;
    return 0;
}

static inline int xlog_ring_chain(const xlog_ops_t *ops, int head, uint32_t head_seq, int *oldest)
{
    if (head < 0) {
        *oldest = -1;
        return 0;
    }
    int cur = head;
    uint32_t cur_seq = head_seq;
    int count = 1;
    while (count < (int)XLOG_RING_N && cur_seq > 1) {
        int p = xlog_prev_sect(cur);
        uint8_t h[32];
        if (ops->read(ops->ctx, xlog_sect_off(p), h, 32) != 0) {
            *oldest = head;
            return -1;
        }
        uint32_t s = 0;
        if (xlog_hdr_ok(h, &s, NULL)) {
            if (s == cur_seq - 1) { cur = p; cur_seq = s; count++; continue; }
            break;
        }
        int hr = xlog_sect_has_recs(ops, p);
        if (hr < 0) { *oldest = head; return -1; }
        int ok = 0;
        if (hr == 1 && cur_seq - 1 == 1)
            ok = 1;
        else if (hr == 1) {
            uint8_t h2[32];
            if (ops->read(ops->ctx, xlog_sect_off(xlog_prev_sect(p)), h2, 32) != 0) {
                *oldest = head;
                return -1;
            }
            uint32_t s2 = 0;
            if (xlog_hdr_ok(h2, &s2, NULL) && s2 == cur_seq - 2)
                ok = 1;
        }
        if (ok) { cur = p; cur_seq = cur_seq - 1; count++; continue; }
        break;
    }
    *oldest = cur;
    return count;
}
/* ---------- advance (defined before append) ---------- */

#if XLOG_WRAP
/* rc15: сектор стёрт целиком; чтение по ячейкам, буфер сектора не занимается */
static inline int xlog_sect_blank(const xlog_ops_t *ops, int s)
{
    for (uint32_t i = 0; i < XLOG_CELLS; i++) {
        uint8_t c[32];
        if (ops->read(ops->ctx, xlog_sect_off(s) + i * XLOG_REC, c, 32) != 0)
            return 0;
        if (!xlog_blank(c, 32u))
            return 0;
    }
    return 1;
}
#endif

static inline int xlog_ring_advance(xlog_ring_t *r)
{
    int wrap = 0;
    if (r->used_sect >= XLOG_RING_N) {
#if XLOG_WRAP
        wrap = 1;
#else
        r->state = XS_FULL;
        return -1;
#endif
    }
    const xlog_ops_t *ops = r->ops;
    int nx = xlog_next_sect(r->head);
    uint32_t seq = (r->head < 0) ? 1u : r->head_seq + 1u;

    if (ops->read(ops->ctx, xlog_sect_off(nx), r->buf, XLOG_SECTOR) != 0) {
        r->state = XS_ERROR;
        return -1;
    }
    int evict = wrap;
    if (!wrap) {
        if (xlog_sect_busy(r->buf, seq)) {   /* records or another seq: never erased (Э1.7 п.2) */
#if XLOG_WRAP
            /* rc15: в цепочке все сектора, кроме этого, — он старейший, его стирание при обороте прервано питанием; довести вытеснение.
               При более короткой цепочке содержимое неизвестно — не стирается. */
            if (r->used_sect == XLOG_RING_N - 1u) evict = 1;
            else
#endif
            {
            r->state = XS_FULL;
            return -1;
            }
        }
    }
    int grow = !wrap;

    int ok = 0;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (ops->erase(ops->ctx, xlog_sect_off(nx), XLOG_SECTOR) != 0)
            continue;
#if XLOG_WRAP
        /* r->buf хранит старое содержимое для r->evict */
        if (xlog_sect_blank(ops, nx)) ok = 1;
#else
        if (ops->read(ops->ctx, xlog_sect_off(nx), r->buf, XLOG_SECTOR) != 0)
            continue;
        if (xlog_blank(r->buf, XLOG_SECTOR))
            ok = 1;
#endif
    }
    if (!ok) {
        r->state = XS_ERROR;
        return -1;
    }
    /* rc15: строки копии убираются только после подтверждённого стирания: при отказе записи остаются и во флеше, и в копии */
    if (evict) { if (r->evict) r->evict(r->evict_u, r->buf); r->evicted++; }

    uint8_t h[32];
    xlog_hdr_pack(h, seq, r->boot);
    if (ops->write(ops->ctx, xlog_sect_off(nx), h, 32) != 0) {
        r->state = XS_ERROR;
        return -1;
    }
    uint8_t v[32];
    if (ops->read(ops->ctx, xlog_sect_off(nx), v, 32) != 0) {
        r->state = XS_ERROR;
        return -1;
    }
    if (memcmp(h, v, 32) != 0) {
        r->state = XS_ERROR;
        return -1;
    }

    r->head = nx;
    r->head_seq = seq;
    r->pos = 1;
    if (grow) r->used_sect++;
    r->head_boot = r->boot;
    return 0;
}
/* ---------- open ---------- */

static inline int xlog_ring_open(xlog_ring_t *r, const xlog_ops_t *ops, uint8_t *buf, uint16_t nvs_boot)
{
    memset(r, 0, sizeof *r);
    r->ops = ops;
    r->buf = buf;
    r->head = -1;
    r->state = XS_OFF;

    /* step 2: read both superblocks */
    uint8_t ma[64], mb[64];
    if (ops->read(ops->ctx, XLOG_META_A, ma, 64) != 0) {
        r->state = XS_ERROR;
        return XS_ERROR;
    }
    if (ops->read(ops->ctx, XLOG_META_B, mb, 64) != 0) {
        r->state = XS_ERROR;
        return XS_ERROR;
    }
    int va = (int)xlog_meta_ok(ma);
    int vb = (int)xlog_meta_ok(mb);

    /* Э2.2: journal of the other format (1 <-> 2) is "foreign": nothing is written into it */
    if (!va && !vb) {
        uint16_t fa = xlog_meta_fmt(ma), fb = xlog_meta_fmt(mb);
        if ((fa != 0u && fa != XLOG_FMT) || (fb != 0u && fb != XLOG_FMT)) {
            r->other_fmt = 1;
            r->state = XS_FOREIGN;
            return XS_FOREIGN;
        }
    }
    /* step 3: scan sector headers */
    int any_hdr = 0;
    uint32_t best_seq = 0;
    int best = -1;
    for (int s = (int)XLOG_RING_FIRST; s <= (int)XLOG_RING_LAST; s++) {
        uint8_t h[32];
        if (ops->read(ops->ctx, xlog_sect_off(s), h, 32) != 0) {
            r->state = XS_ERROR;
            return XS_ERROR;
        }
        uint32_t seq;
        if (xlog_hdr_ok(h, &seq, NULL)) {
            any_hdr = 1;
            if (seq > best_seq) {
                best_seq = seq;
                best = s;
            }
        }
    }
    if (any_hdr) {
        r->head = best;
        r->head_seq = best_seq;
    }

    /* step 4: both superblocks bad */
    if (!va && !vb) {
        int ours = any_hdr;
        int nonblank = any_hdr;
        if (!ours) {
            for (int s = (int)XLOG_RING_FIRST; s <= (int)XLOG_RING_LAST; s++) {
                if (ops->read(ops->ctx, xlog_sect_off(s), buf, XLOG_SECTOR) != 0) {
                    r->state = XS_ERROR;
                    return XS_ERROR;
                }
                if (!xlog_blank(buf, XLOG_SECTOR)) {
                    nonblank = 1;
                    if (xlog_sect_has_ours(buf)) {
                        ours = 1;
                        break;
                    }
                }
            }
        }
        if (ours) {
            if (xlog_meta_write(r, XLOG_META_A, 1, 0) != 0) {
                r->state = XS_ERROR;
                return XS_ERROR;
            }
            if (xlog_meta_write(r, XLOG_META_B, 1, 0) != 0) {
                r->state = XS_ERROR;
                return XS_ERROR;
            }
            r->meta_rebuilt = 1;
        } else if (!nonblank) {
            if (ops->erase(ops->ctx, 0, 4 * XLOG_SECTOR) != 0) {
                r->state = XS_ERROR;
                return XS_ERROR;
            }
            if (xlog_meta_write(r, XLOG_META_A, 1, 0) != 0) {
                r->state = XS_ERROR;
                return XS_ERROR;
            }
            if (xlog_meta_write(r, XLOG_META_B, 1, 0) != 0) {
                r->state = XS_ERROR;
                return XS_ERROR;
            }
            r->created = 1;
        } else {
            r->state = XS_FOREIGN;
            return XS_FOREIGN;
        }
    }
    else if (va && !vb) {
        if (xlog_meta_copy(r, XLOG_META_B, ma) == 0) r->meta_fixed = 1;
    } else if (!va && vb) {
        if (xlog_meta_copy(r, XLOG_META_A, mb) == 0) r->meta_fixed = 1;
    }

    /* step 5b: sectors that hold records but whose header is damaged belong to the chain; they are never erased */
    int hr;
    if (r->head < 0) {
        hr = xlog_sect_has_recs(ops, (int)XLOG_RING_FIRST);
        if (hr < 0) { r->state = XS_ERROR; return XS_ERROR; }
        if (hr == 1) { r->head = (int)XLOG_RING_FIRST; r->head_seq = 1; r->hdr_bad++; }
    }
    for (uint32_t g = 0; r->head >= 0 && g < XLOG_RING_N; g++) {
        int nx = xlog_next_sect(r->head);
        uint8_t h[32];
        if (ops->read(ops->ctx, xlog_sect_off(nx), h, 32) != 0) { r->state = XS_ERROR; return XS_ERROR; }
        if (xlog_hdr_ok(h, NULL, NULL)) break;
        hr = xlog_sect_has_recs(ops, nx);
        if (hr < 0) { r->state = XS_ERROR; return XS_ERROR; }
        if (hr != 1) break;
#if XLOG_WRAP
        /* rc15: в цепочке все сектора, кроме этого, — он старейший с прерванным стиранием, а не голова без заголовка */
        int o, k = xlog_ring_chain(ops, r->head, r->head_seq, &o);
        if (k < 0) { r->state = XS_ERROR; return XS_ERROR; }
        if (k >= (int)XLOG_RING_N - 1) break;
#endif
        r->head = nx; r->head_seq = r->head_seq + 1; r->hdr_bad++;
    }
    /* step 6: head sector -> pos, head_boot, used_sect */
    if (r->head >= 0) {
        if (ops->read(ops->ctx, xlog_sect_off(r->head), buf, XLOG_SECTOR) != 0) { r->state = XS_ERROR; return XS_ERROR; }
        uint16_t head_boot = 0;
        int hdr_good = xlog_hdr_ok(buf, NULL, &head_boot) ? 1 : 0;
        uint32_t last = 0;
        for (uint32_t i = 1; i < XLOG_CELLS; i++) {
            const uint8_t *cell = buf + i * XLOG_REC;
            int c = xlog_classify(cell);
            if (c != XR_EMPTY) last = i;
            if (c == XR_LIVE) { uint16_t b = xlog_get16(cell + 26); if (b > head_boot) head_boot = b; }
        }
        r->pos = hdr_good ? last + 1 : XLOG_CELLS;
        r->head_boot = head_boot;
        int oldest;
        int k = xlog_ring_chain(ops, r->head, r->head_seq, &oldest);
        if (k < 0) { r->state = XS_ERROR; return XS_ERROR; }
        r->used_sect = (uint32_t)k;
    } else {
        r->pos = XLOG_CELLS;
        r->used_sect = 0;
    }
    /* step 7: boot number */
    uint16_t m = (nvs_boot > r->head_boot) ? nvs_boot : r->head_boot;
    uint16_t b = (uint16_t)(m + 1u);
    if (b == 0)
        b = 1;
    r->boot = b;

    /* step 8 */
    r->state = XS_OK;
    return XS_OK;
}

/* ---------- append ---------- */

static inline int xlog_ring_append(xlog_ring_t *r, const uint8_t rec[32])
{
    if (r->state != XS_OK)
        return -1;
    const xlog_ops_t *ops = r->ops;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (r->head < 0 || r->pos >= XLOG_CELLS) {
            if (xlog_ring_advance(r) != 0) {
                r->wr_fail++;   /* the point is lost: counted (review М2) */
                return -1;
            }
        }
        uint32_t off = xlog_sect_off(r->head) + r->pos * XLOG_REC;
        r->pos++;

#if XLOG_WRAP
        uint8_t v[32];
        /* rc15: исход записи решает содержимое этой же ячейки, а не код возврата: запись могла лечь во флеш и при ошибке. Ячейка не читается —
           отказ без записи в следующую, иначе в журнале две одинаковые записи. */
        (void)ops->write(ops->ctx, off, rec, 32);
        {
            int rd_ok = 0;
            for (int i = 0; i < 3; i++) {
                if (ops->read(ops->ctx, off, v, 32) == 0) {
                    rd_ok = 1;
                    break;
                }
            }
            if (!rd_ok) {
                r->wr_fail++;
                r->state = XS_ERROR;
                return -1;
            }
        }
#else
        if (ops->write(ops->ctx, off, rec, 32) != 0) {
            r->torn++;
            continue;
        }
        uint8_t v[32];
        if (ops->read(ops->ctx, off, v, 32) != 0) {
            r->torn++;
            continue;
        }
#endif
        if (memcmp(v, rec, 32) == 0) {
            r->n++;
            r->records++;
            return 0;
        }
        r->torn++;
    }
    r->wr_fail++;
    r->state = XS_ERROR;
    return -1;
}
/* ---------- iterator ---------- */

static inline int xlog_ring_iter(const xlog_ops_t *ops, uint8_t *buf, int head, uint32_t head_seq, uint32_t pos, int (*cb)(void *u, const uint8_t rec[32]), void *u)
{
    if (head < 0)
        return 0;
    int oldest;
    int k = xlog_ring_chain(ops, head, head_seq, &oldest);
    if (k <= 0)
        return k;   /* -1: read error, the caller must not report a complete export */

    int count = 0;
    int s = oldest;
    for (int j = 0; j < k; j++) {
        if (ops->read(ops->ctx, xlog_sect_off(s), buf, XLOG_SECTOR) != 0)
            return -1;
        uint32_t lim = (s == head) ? pos : XLOG_CELLS;
        for (uint32_t i = 1; i < lim; i++) {
            const uint8_t *cell = buf + i * XLOG_REC;
            int cc = xlog_classify(cell);
            if (cc == XR_LIVE || cc == XR_ARCH || cc == XR_IMP) {   /* Э2: ARCH и IMP тоже */
                if (cb(u, cell) != 0)
                    return count;
                count++;
            }
        }
        s = xlog_next_sect(s);
    }
    return count;
}

/* ---------- count ---------- */

static inline int xlog_ring_count(xlog_ring_t *r)
{
    if (r->head < 0)
        return 0;
    const xlog_ops_t *ops = r->ops;
    int oldest;
    int k = xlog_ring_chain(ops, r->head, r->head_seq, &oldest);
    if (k <= 0)
        return k;

    uint32_t records = 0;
    uint32_t torn = 0;
    int s = oldest;
    for (int j = 0; j < k; j++) {
        if (ops->read(ops->ctx, xlog_sect_off(s), r->buf, XLOG_SECTOR) != 0)
            return -1;
        uint32_t lim = (s == r->head) ? r->pos : XLOG_CELLS;
        for (uint32_t i = 1; i < lim; i++) {
            int c = xlog_classify(r->buf + i * XLOG_REC);
            if (xlog_is_rec(c))
                records++;
            else if (c == XR_TORN)
                torn++;
        }
        s = xlog_next_sect(s);
    }
    r->records = records;
    r->torn = torn;
    return 0;
}

/* ---------- free cells ---------- */

static inline uint32_t xlog_ring_free(const xlog_ring_t *r)
{
    if (r->head < 0)
        return XLOG_CAP;
    return (XLOG_RING_N - r->used_sect) * (XLOG_CELLS - 1u) + (XLOG_CELLS - r->pos);
}
