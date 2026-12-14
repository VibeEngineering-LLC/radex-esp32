#include "hist_merge.h"
#include "radex_archive.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("ok: %s\n", (msg)); } \
    else { printf("FAIL: %s (line %d)\n", (msg), __LINE__); g_failures++; } \
} while (0)

/* ── Модель кольцевого прибора ── */
typedef struct {
    uint16_t counts[26];
    uint16_t n_sess;
    uint32_t total_written;
    uint16_t cursor;
    int      grow_after_pages;
    int      pages_served;
    int      grown;
    int      corrupt_at;
    int      stream_pos;
    int      skew_count;
    int      skew_last;
    int      exhausted;
} dev_t;

/* вычисляет last_g для каждой сессии (oi=0 — старейшая) */
static void dev_sess_last_g(const dev_t *d, uint16_t *out, uint16_t n)
{
    uint32_t cum = 0;
    for (uint16_t i = 0; i < n; i++) {
        cum += d->counts[d->n_sess - 1 - i];
        out[i] = (uint16_t)((cum - 1u) % RADEX_ARCH_RING);
    }
}

/* определяет oldest-индекс сессии, содержащей запись g */
static uint16_t dev_find_sess(const dev_t *d, uint32_t g)
{
    uint32_t cum = 0;
    for (uint16_t i = 0; i < d->n_sess; i++) {
        uint32_t cnt = d->counts[d->n_sess - 1 - i];
        if (g < cum + cnt) return i;
        cum += cnt;
    }
    return (uint16_t)(d->n_sess - 1u);
}

static bool io_header(void *ctx, radex_arch_hdr_t *h)
{
    dev_t *d = (dev_t *)ctx;
    uint32_t total = 0;
    for (uint16_t i = 0; i < d->n_sess; i++) total += d->counts[i];
    // skew_count в last_gidx не входит: портится только count новейшей сессии

    h->n_sess = d->n_sess;
    h->cur_session = (d->n_sess > 0) ? (uint16_t)(d->n_sess - 1u) : 0;
    h->chain_ok = true;
    if (d->skew_last >= 0)
        h->last_gidx = (uint16_t)d->skew_last;
    else
        h->last_gidx = (uint16_t)((total - 1u) % RADEX_ARCH_RING);
    h->hdr_b3 = 0;

    uint16_t lg[26];
    dev_sess_last_g(d, lg, d->n_sess);

    for (uint16_t si = 0; si < d->n_sess; si++) {
        uint16_t oi = (uint16_t)(d->n_sess - 1u - si);
        h->sess[si].count = d->counts[si];
        if (d->skew_count != 0 && si == 0)
            h->sess[si].count = (uint16_t)(d->counts[0] + d->skew_count);
        h->sess[si].end_s2000 = 800000000u + (uint32_t)lg[oi] * 600u;
        if (oi == 0) {
            h->sess[si].prev_session = 0xFFFF;
            h->sess[si].prev_gidx   = 0xFFFF;
        } else {
            h->sess[si].prev_session = (uint16_t)(oi - 1u);
            h->sess[si].prev_gidx   = lg[(uint16_t)(oi - 1u)];
        }
    }
    return true;
}

static bool io_seek(void *ctx, uint16_t gidx)
{
    dev_t *d = (dev_t *)ctx;
    d->cursor = gidx;
    d->stream_pos = 0;
    d->exhausted = 0;
    return true;
}

static int io_page(void *ctx, radex_arch_rec_t *out, int max)
{
    dev_t *d = (dev_t *)ctx;
    if (d->exhausted) return 0;

    uint32_t total   = d->total_written;
    uint32_t start_g = (total > RADEX_ARCH_RING) ? (total - RADEX_ARCH_RING) : 0u;
    int n = 0;
    uint16_t pos = d->cursor;

    while (n < max) {
        uint32_t g;
        if (total >= RADEX_ARCH_RING) {
            g = pos;
            if (g < start_g) g += RADEX_ARCH_RING;
        } else {
            if (pos >= total) return n;
            g = pos;
        }

        uint16_t oi = dev_find_sess(d, g);
        uint32_t sess_start = 0;
        for (uint16_t i = 0; i < oi; i++)
            sess_start += d->counts[d->n_sess - 1 - i];
        uint16_t idx = (uint16_t)(g - sess_start + 1u);

        out[n].raw0       = oi;
        out[n].idx        = idx;
        out[n].time_s2000 = 800000000u + g * 600u;
        out[n].oa         = (float)(g % 500u);
        out[n].avg        = out[n].oa;
        out[n].t_x10      = 200u;
        out[n].rh         = 40u;
        out[n].flags      = 0;

        if (d->corrupt_at >= 0 && d->stream_pos == d->corrupt_at)
            out[n].idx = (uint16_t)(out[n].idx + 5u);
        d->stream_pos++;
        n++;

        if (pos == 0) {
            if (total < RADEX_ARCH_RING) {
                d->exhausted = 1;
                break;
            }
            pos = (uint16_t)(RADEX_ARCH_RING - 1u);
        } else {
            pos = (uint16_t)(pos - 1u);
        }
    }

    d->cursor = pos;
    d->pages_served++;
    if (d->grow_after_pages > 0 && d->pages_served >= d->grow_after_pages && !d->grown) {
        d->grown = 1;
        d->total_written++;
        d->counts[0]++;
    }
    return n;
}

static bool io_cancel(void *ctx) { (void)ctx; return false; }
static void io_progress(void *ctx, uint32_t r, uint32_t w) { (void)ctx; (void)r; (void)w; }

static radex_arch_io_t make_io(void *ctx)
{
    radex_arch_io_t io;
    (void)ctx;
    io.header   = io_header;
    io.seek     = io_seek;
    io.page     = io_page;
    io.cancel   = io_cancel;
    io.progress = io_progress;
    return io;
}

/* ── Памятный файловый приёмник для hist_merge ── */
typedef struct { char *buf; size_t len; size_t cap; } mem_fs_t;

static bool mfs_write(void *ctx, const char *d, size_t n)
{
    mem_fs_t *m = (mem_fs_t *)ctx;
    if (m->len + n >= m->cap) {
        m->cap = (m->cap ? m->cap : 4096) * 2;
        while (m->len + n >= m->cap) m->cap *= 2;
        m->buf = (char *)realloc(m->buf, m->cap);
    }
    memcpy(m->buf + m->len, d, n);
    m->len += n;
    m->buf[m->len] = '\0';
    return true;
}
static bool mfs_finish(void *ctx, uint64_t bytes)
{
    mem_fs_t *m = (mem_fs_t *)ctx;
    return (uint64_t)m->len == bytes;
}
static void  mfs_abort(void *ctx)   { (void)ctx; }
static bool  mfs_replace(void *ctx) { (void)ctx; return true; }

/* ищет "\n<ts>," в буфере */
static int buf_has_ts(const char *buf, size_t len, long long ts)
{
    char pat[64];
    int plen = snprintf(pat, sizeof pat, "\n%lld,", ts);
    if (plen < 0 || (size_t)plen > len) return 0;
    const unsigned char *p = (const unsigned char *)buf;
    const unsigned char *pat_p = (const unsigned char *)pat;
    for (size_t i = 0; i + (size_t)plen <= len; i++) {
        if (memcmp(p + i, pat_p, (size_t)plen) == 0) return 1;
    }
    return 0;
}

/* ── main ── */
int main(void)
{
    radex_arch_hdr_t hdr;
    radex_arch_info_t info;
    radex_arch_pt_t *dst;
    radex_arch_io_t io;

    /* ═══ Случай 1: боевые числа, заголовок ═══ */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 11722u + 8u + 714u + 264u; /* 12708 */
        d.corrupt_at = -1; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        io = make_io(&d);
        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_OK, "с1: rc OK");
        CHECK(hdr.last_gidx == 2707u, "с1: last_gidx==2707");
        CHECK(info.total == 10000u, "с1: total==10000");
        CHECK(info.ring == 1, "с1: ring true");
    }

    /* ═══ Случай 2: read_all боевых ═══ */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 12708u;
        d.corrupt_at = -1; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 10000u);
        io = make_io(&d);

        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_OK, "с2: header OK");

        rc = radex_arch_read_all(&io, &d, &hdr, dst, 10000u, 10000u, &info);
        CHECK(rc == RADEX_ARCH_OK, "с2: rc OK");
        CHECK(info.read == 10000u, "с2: read==10000");

        /* dst[0].t — время g=12707 */
        uint32_t t_first  = 800000000u + 12707u * 600u;
        /* dst[9999].t — время g=2708 */
        uint32_t t_last   = 800000000u + 2708u  * 600u;
        CHECK(dst[0].t == t_first, "с2: dst[0].t == time(g=12707)");
        CHECK(dst[9999].t == t_last, "с2: dst[9999].t == time(g=2708)");
        free(dst);
    }

    /* ═══ Случай 3: не перезаписано ═══ */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 264;
        d.n_sess = 1;
        d.total_written = 264u;
        d.corrupt_at = -1; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 264u);
        io = make_io(&d);

        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_OK, "с3: rc OK");
        CHECK(info.total == 264u, "с3: total==264");
        CHECK(info.ring == 0, "с3: ring false");

        rc = radex_arch_read_all(&io, &d, &hdr, dst, 264u, 264u, &info);
        CHECK(rc == RADEX_ARCH_OK, "с3: read rc OK");
        CHECK(info.read == 264u, "с3: read==264");
        free(dst);
    }

    /* ═══ Случай 4: отказы ═══ */
    /* 4a: skew_count=1 → ERR_HEADER */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 12708u;
        d.skew_count = 1; d.skew_last = -1;
        d.corrupt_at = -1; d.grow_after_pages = 0;

        io = make_io(&d);
        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_ERR_HEADER, "с4a: ERR_HEADER (count+1)");
    }
    /* 4b: counts {100}, skew_last=98 → ERR_HEADER */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 100;
        d.n_sess = 1;
        d.total_written = 100u;
        d.skew_last = 98; d.skew_count = 0;
        d.corrupt_at = -1; d.grow_after_pages = 0;

        io = make_io(&d);
        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_ERR_HEADER, "с4b: ERR_HEADER (last_gidx=98)");
    }

    /* ═══ Случай 5: частично уцелевшая старая сессия ═══ */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 9500; d.counts[1] = 714; d.counts[2] = 264;
        d.n_sess = 3;
        d.total_written = 9500u + 714u + 264u; /* 10478 */
        d.corrupt_at = -1; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 10000u);
        io = make_io(&d);

        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_OK, "с5: rc OK");
        CHECK(info.total == 10000u, "с5: total==10000");

        rc = radex_arch_read_all(&io, &d, &hdr, dst, 10000u, 10000u, &info);
        CHECK(rc == RADEX_ARCH_OK, "с5: read rc OK");
        CHECK(info.read == 10000u, "с5: read==10000");
        free(dst);
    }

    /* ═══ Случай 6: дописано во время чтения ═══ */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 12708u;
        d.grow_after_pages = 100;
        d.corrupt_at = -1; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 10000u);
        io = make_io(&d);

        int rc = radex_arch_header(&io, &d, &hdr, &info);
        CHECK(rc == RADEX_ARCH_OK, "с6: header rc OK");
        CHECK(info.ring == 1, "с6: ring true");

        rc = radex_arch_read_all(&io, &d, &hdr, dst, 10000u, 10000u, &info);
        CHECK(rc == RADEX_ARCH_OK, "с6: чтение rc OK");
        CHECK(info.read >= 9999u && info.read < 10000u, "с6: 9999<=read<10000");

        rc = radex_arch_replace_check(dst, info.read, &info, 10000u);
        CHECK(rc == RADEX_ARCH_ERR_PARTIAL, "с6: replace_check ERR_PARTIAL");
        free(dst);
    }

    /* ═══ Случай 7: порча в середине / у края ═══ */
    /* 7a: corrupt_at=5000 */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 12708u;
        d.corrupt_at = 5000; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 10000u);
        io = make_io(&d);
        radex_arch_header(&io, &d, &hdr, &info);

        int rc = radex_arch_read_all(&io, &d, &hdr, dst, 10000u, 10000u, &info);
        CHECK(rc == RADEX_ARCH_ERR_SEQ, "с7a: ERR_SEQ (corrupt 5000)");
        free(dst);
    }
    /* 7b: corrupt_at=9990 */
    {
        dev_t d;
        memset(&d, 0, sizeof d);
        d.counts[0] = 11722; d.counts[1] = 8; d.counts[2] = 714; d.counts[3] = 264;
        d.n_sess = 4;
        d.total_written = 12708u;
        d.corrupt_at = 9990; d.grow_after_pages = 0; d.skew_count = 0; d.skew_last = -1;

        dst = (radex_arch_pt_t *)malloc(sizeof(radex_arch_pt_t) * 10000u);
        io = make_io(&d);
        radex_arch_header(&io, &d, &hdr, &info);

        int rc = radex_arch_read_all(&io, &d, &hdr, dst, 10000u, 10000u, &info);
        CHECK(rc == RADEX_ARCH_ERR_SEQ, "с7b: ERR_SEQ (corrupt 9990)");
        free(dst);
    }

    /* ═══ Случай 8: замена не удаляет старые точки ═══ */
    {
        long long base = 1700000000LL;

        /* история: 5 строк */
        char txt[1024];
        int tl = snprintf(txt, sizeof txt,
            RADON_CSV_HEADER_TXT
            "%lld,%.2f,%.2f,%.1f,%.0f,%u\n"
            "%lld,%.2f,%.2f,%.1f,%.0f,%u\n"
            "%lld,%.2f,%.2f,%.1f,%.0f,%u\n"
            "%lld,%.2f,%.2f,%.1f,%.0f,%u\n"
            "%lld,%.2f,%.2f,%.1f,%.0f,%u\n",
            base - 3000, 111.0, 111.0, 25.0, 50.0, 1u,
            base - 2400, 111.0, 111.0, 25.0, 50.0, 1u,
            base - 1800, 111.0, 111.0, 25.0, 50.0, 1u,
            base - 1200, 111.0, 111.0, 25.0, 50.0, 1u,
            base + 60,   111.0, 111.0, 25.0, 50.0, 1u);

        /* архивные строки */
        radon_arch_row_t rows[10];
        for (int i = 0; i < 10; i++) {
            rows[i].ts = base + (long long)i * 600;
            rows[i].radon = 10.0f + (float)i;
            rows[i].radon_avg = rows[i].radon;
            rows[i].temp = 25.0f;
            rows[i].hum = 50.0f;
        }

        uint32_t k = radex_arch_ring_trim(rows, 10u, 660);
        CHECK(k == 2u, "с8: ring_trim==2");

        uint32_t nn_wrk = 10u - k;
        radon_arch_row_t *wrk = (radon_arch_row_t *)malloc(sizeof(radon_arch_row_t) * nn_wrk);
        memcpy(wrk, rows + k, sizeof(radon_arch_row_t) * nn_wrk);

        /* fs-контекст */
        mem_fs_t mem;
        memset(&mem, 0, sizeof mem);

        hist_fs_t fs;
        fs.write    = mfs_write;
        fs.finish   = mfs_finish;
        fs.abort    = mfs_abort;
        fs.replace  = mfs_replace;
        fs.cancel   = NULL;

        hist_replace_t rep = {660, false};
        hist_recon_t rc;
        memset(&rc, 0, sizeof rc);
        rc.rep = &rep;

        hist_stat_t st;
        memset(&st, 0, sizeof st);

        uint32_t idx_cap = 64;
        hist_line_t *idx = (hist_line_t *)malloc(sizeof(hist_line_t) * idx_cap);

        int hrc = hist_merge_commit_ex(txt, (size_t)tl, idx, idx_cap,
                                       wrk, nn_wrk, &rc, &fs, &mem, &st);
        CHECK(hrc == HIST_OK, "с8: hist_merge OK");

        /* проверка присутствия ts */
        CHECK(buf_has_ts(mem.buf, mem.len, base - 3000), "с8: есть base-3000");
        CHECK(buf_has_ts(mem.buf, mem.len, base - 2400), "с8: есть base-2400");
        CHECK(buf_has_ts(mem.buf, mem.len, base - 1800), "с8: есть base-1800");
        CHECK(buf_has_ts(mem.buf, mem.len, base - 1200), "с8: есть base-1200");
        CHECK(buf_has_ts(mem.buf, mem.len, base + 60),   "с8: есть base+60");
        CHECK(buf_has_ts(mem.buf, mem.len, base + 1800), "с8: есть base+1800");

        free(idx);
        free(wrk);
        free(mem.buf);
    }

    /* ═══ Случай 9: ring_trim крайние случаи ═══ */
    {
        CHECK(radex_arch_ring_trim(NULL, 0u, 660) == 0u, "с9: nn=0 → 0");
        CHECK(radex_arch_ring_trim(NULL, 5u, 0) == 0u, "с9: lag=0 → 0");

        radon_arch_row_t r1;
        memset(&r1, 0, sizeof r1);
        r1.ts = 1000;
        CHECK(radex_arch_ring_trim(&r1, 1u, 660) == 0u, "с9: nn=1 → 0");

        radon_arch_row_t r3[3];
        r3[0].ts = 1000;
        r3[1].ts = 1010;
        r3[2].ts = 1020;
        CHECK(radex_arch_ring_trim(r3, 3u, 660) == 2u, "с9: 3×10s → 2");
    }

    /* с10: radex_arch_replace_span */
{
    radex_arch_info_t info;
    memset(&info, 0, sizeof(info));
    info.read = 10000;

    info.ring = true;
    CHECK(radex_arch_replace_span(&info, 9500) == 9500, "с10: кольцо, старые сессии не входят");
    CHECK(radex_arch_replace_span(&info, 11722) == 10000, "с10: сессия длиннее памяти");

    info.ring = false;
    CHECK(radex_arch_replace_span(&info, 9500) == 10000, "с10: без кольца — всё прочитанное");
}
    if (g_failures) {
        printf("Всего отказов: %d\n", g_failures);
        return 1;
    }
    printf("Все тесты пройдены.\n");
    return 0;
}
