#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "xlog_sync.h"

#ifndef XSYNC_HDR_FIX
static int xsync_hdr_fix(int rc, const radex_arch_hdr_t *h, radex_arch_info_t *info) { (void)h; (void)info; return rc; }
#endif
#ifndef XSYNC_OPEN_POLICY
#define XSYNC_OPEN_USE 0
#define XSYNC_OPEN_FORMAT 1
#define XSYNC_OPEN_RETRY 2
static int xsync_open_policy(int ok, int foreign) { (void)foreign; return ok ? XSYNC_OPEN_USE : XSYNC_OPEN_FORMAT; }
#endif

/* ---- device model ---- */
static radex_arch_pt_t D[XSYNC_RING];
static uint32_t dn;
static uint16_t didx;
static uint32_t dclk = 818000000u;
static int64_t off = 946684800LL;
static int partial;

static void dev_reset(void) { dn = 0; didx = 0; }

static void dev_add(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        radex_arch_pt_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.t = dclk;
        rec.oa = 10.0f + (float)(dn % 997u) * 0.5f;
        rec.avg = rec.oa + 1.0f;
        rec.t10 = 215;
        rec.rh = 45;
        rec.idx = ++didx;
        rec.sess = 1;
        D[dn % XSYNC_RING] = rec;
        dn++;
        dclk += 600u;
    }
}

/* ---- callbacks ---- */
static int cb_header(void *u, uint16_t *last, uint32_t *total, int64_t *o) {
    (void)u;
    if (dn == 0) {
        *last = 0;
        *total = 0;
    } else {
        *last = (uint16_t)((dn - 1u) % XSYNC_RING);
        *total = partial ? (uint32_t)*last + 1u : (dn < XSYNC_RING ? dn : XSYNC_RING);
    }
    *o = off;
    return 0;
}

static int cb_read(void *u, uint32_t want, radex_arch_pt_t *pts, uint32_t *got) {
    (void)u;
    uint32_t avail = dn < XSYNC_RING ? dn : XSYNC_RING;
    if (want > avail) return -1;
    for (uint32_t i = 0; i < want; i++)
        pts[i] = D[(dn - 1u - i) % XSYNC_RING];
    *got = want;
    return 0;
}

/* ---- journal ---- */
static uint8_t J[60000][32];
static uint32_t jn;

static int cb_append(void *u, const uint8_t rec[32]) {
    (void)u;
    memcpy(J[jn], rec, 32);
    jn++;
    return 0;
}

static int cb_iter(void *u, int (*cb)(void *, const uint8_t [32]), void *cbu) {
    (void)u;
    for (uint32_t i = 0; i < jn; i++) {
        int r = cb(cbu, J[i]);
        if (r != 0) return r;
    }
    return 0;
}

/* ---- sync helper ---- */
static int do_sync(xsync_anchor_t *anchor, xsync_res_t *res) {
    static radex_arch_pt_t pts[XSYNC_RING];
    static xsync_key_t keys[XSYNC_RING];
    xsync_io_t io;
    memset(&io, 0, sizeof(io));
    io.header = cb_header;
    io.read   = cb_read;
    io.append = cb_append;
    io.iter   = cb_iter;
    io.u      = NULL;
    io.pts    = pts;
    io.keys   = keys;
    io.poll_s = 600;
    int64_t now = off + (int64_t)dclk + 60;
    return xsync_run(&io, anchor, now, res);
}

/* ---- good() ---- */
static int good(uint32_t t) {
    int count = 0;
    for (uint32_t i = 0; i < jn; i++) {
        xlog_arch_t a;
        if (xlog_arch_unpack(J[i], &a)) {
            if (a.t2000 == t && !(a.flags & XLOG_A_BAD))
                count++;
        }
    }
    return count;
}

/* ---- CHECK ---- */
static int g_fails = 0;
#define CHECK(c, m) do { if (c) { printf("ok: %s\n", m); } else { printf("FAIL: %s (line %d)\n", m, __LINE__); g_fails++; } } while (0)

/* ---- test 1: clock_back (В2) ---- */
static void test_clock_back(void) {
    jn = 0; dev_reset(); dclk = 818000000u; off = 946684800LL; partial = 0;
    xsync_anchor_t anchor; memset(&anchor, 0, sizeof(anchor));
    xsync_res_t res;

    dev_add(10);
    CHECK(do_sync(&anchor, &res) == 0, "clock_back: initial sync");

    uint32_t t0 = dclk;
    dev_add(5);

    dclk -= 2592000u;
    off += 2592000;
    dev_add(3);
    CHECK(do_sync(&anchor, &res) == 0, "clock_back: sync after 30-day back");

    dclk += 2592000u;
    off -= 2592000;
    dev_add(1);
    CHECK(do_sync(&anchor, &res) == 0, "clock_back: sync after correction");

    int all_five = 1;
    for (int k = 0; k <= 4; k++) {
        uint32_t t = t0 + 600u * (uint32_t)k;
        if (good(t) != 1) all_five = 0;
    }
    CHECK(all_five, "5 записей до перевода часов вернулись");

    int first10 = 0;
    for (int i = 0; i < 10; i++) {
        if (good(818000000u + 600u * (uint32_t)i) == 1) first10++;
    }
    CHECK(first10 == 10, "clock_back: all 10 initial records in journal");
}

/* ---- test 2: wrap_partial (В3) ---- */
static void test_wrap_partial(void) {
    jn = 0; dev_reset(); dclk = 818000000u; off = 946684800LL; partial = 0;
    xsync_anchor_t anchor; memset(&anchor, 0, sizeof(anchor));
    xsync_res_t res;

    dev_add(9971);
    CHECK(do_sync(&anchor, &res) == 0, "wrap_partial: first sync at 9971");

    partial = 1;
    dev_add(5041);
    CHECK(do_sync(&anchor, &res) == 0, "wrap_partial: sync after wrap");

    int cnt = 0;
    for (uint32_t j = 9971; j <= 15011; j++) {
        uint32_t t = 818000000u + 600u * j;
        if (good(t) == 1) cnt++;
    }
    CHECK(cnt == 5041, "wrap_partial: all 5041 post-wrap records present");
}

/* ---- test 3: reset_fallback (В3) ---- */
static void test_reset_fallback(void) {
    jn = 0; dev_reset(); dclk = 818000000u; off = 946684800LL; partial = 0;
    xsync_anchor_t anchor; memset(&anchor, 0, sizeof(anchor));
    xsync_res_t res;

    dev_add(9971);
    do_sync(&anchor, &res);

    dev_reset();
    dev_add(100);
    int r = do_sync(&anchor, &res);
    CHECK(r == 0, "reset_fallback: sync after full reset");

    int cnt = 0;
    for (int i = 0; i < 100; i++) {
        if (good(818000000u + 600u * (uint32_t)i) == 1) cnt++;
    }
    CHECK(cnt == 100, "reset_fallback: all 100 new records in journal");
}

/* ---- test 4: hdr_fix ---- */
static void test_hdr_fix(void) {
    radex_arch_hdr_t h;
    radex_arch_info_t in;
    memset(&h, 0, sizeof(h));
    memset(&in, 0, sizeof(in));

    h.n_sess = 26;
    h.chain_ok = false;
    h.last_gidx = 100;
    for (int i = 0; i < 26; i++) h.sess[i].count = 10;

    CHECK(xsync_hdr_fix(RADEX_ARCH_ERR_HEADER, &h, &in) == RADEX_ARCH_OK && in.total == 10000,
          "hdr_fix: bad chain + sum>ring -> OK, total=ring");

    h.chain_ok = true;
    memset(&in, 0, sizeof(in));
    CHECK(xsync_hdr_fix(RADEX_ARCH_ERR_HEADER, &h, &in) == RADEX_ARCH_ERR_HEADER,
          "hdr_fix: chain_ok true -> stays ERR_HEADER");

    h.chain_ok = false;
    for (int i = 0; i < 26; i++) h.sess[i].count = 1;
    memset(&in, 0, sizeof(in));
    CHECK(xsync_hdr_fix(RADEX_ARCH_ERR_HEADER, &h, &in) == RADEX_ARCH_ERR_HEADER,
          "hdr_fix: sum<=ring/100 -> stays ERR_HEADER");
}

/* ---- test 5: open_policy (В4) ---- */
static void test_open_policy(void) {
    CHECK(xsync_open_policy(0, 0) != XSYNC_OPEN_FORMAT,
          "ошибка открытия не стирает");
    CHECK(xsync_open_policy(0, 1) == XSYNC_OPEN_FORMAT,
          "open_policy: ok=0,foreign=1 -> FORMAT");
    CHECK(xsync_open_policy(1, 0) == XSYNC_OPEN_USE,
          "open_policy: ok=1 -> USE");

    /* source check */
    FILE *f = fopen("main/xlog.c", "rb");
    CHECK(f != NULL, "main/xlog.c exists");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *buf = (char *)malloc((size_t)sz + 1);
        CHECK(buf != NULL, "xlog.c buffer alloc");
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, f);
            (void)rd;
            buf[sz] = '\0';
            CHECK(strstr(buf, "xsync_open_policy(") != NULL,
                  "xlog.c calls xsync_open_policy");
            CHECK(strstr(buf, "XS_FOREIGN || s_ring.state == XS_ERROR") == NULL,
                  "xlog.c has no old XS_FOREIGN pattern");
            free(buf);
        }
        fclose(f);
    }
}

#ifndef XSYNC_ANCHOR_BOOT
static void xsync_anchor_load(xsync_anchor_t *a, const xlog_arch_t *r) {
    xsync_anchor_from(a, r);
}
#endif

static void reboot(xsync_anchor_t *a) {
    memset(a, 0, sizeof *a);
    for (uint32_t i = 0; i < jn; i++) {
        xlog_arch_t z;
        if (xlog_arch_unpack(J[i], &z))
            xsync_anchor_load(a, &z);
    }
}

static uint32_t dups(void) {
    uint32_t d = 0;
    for (uint32_t i = 0; i < jn; i++) {
        xlog_arch_t a;
        if (!xlog_arch_unpack(J[i], &a))
            continue;
        for (uint32_t j = 0; j < i; j++) {
            xlog_arch_t b;
            if (!xlog_arch_unpack(J[j], &b))
                continue;
            if (a.t2000 == b.t2000 &&
                a.idx == b.idx &&
                a.sess == b.sess &&
                (((a.flags & XLOG_A_BAD) != 0) ==
                 ((b.flags & XLOG_A_BAD) != 0))) {
                d++;
                break;
            }
        }
    }
    return d;
}

static void start(xsync_anchor_t *a) {
    jn = 0;
    dev_reset();
    dclk = 818000000u;
    off = 946684800LL;
    partial = 0;
    memset(a, 0, sizeof *a);
}

static void test_reboot_no_dup(void) {
    xsync_anchor_t a;
    xsync_res_t r;
    start(&a);

    dev_add(10);
    do_sync(&a, &r);
    dev_add(5);
    dclk -= 2592000u;
    off += 2592000;
    dev_add(3);
    do_sync(&a, &r);
    dclk += 2592000u;
    off -= 2592000;
    do_sync(&a, &r);

    uint32_t n = jn;
    do_sync(&a, &r);
    CHECK(jn == n, "reboot: repeat sync without new data adds nothing");

    reboot(&a);
    do_sync(&a, &r);
    CHECK(jn == n, "reboot: after clock correction and reboot nothing is added");
    CHECK(dups() == 0, "reboot: no duplicate records");

    reboot(&a);
    do_sync(&a, &r);
    CHECK(jn == n, "reboot: second reboot adds nothing");

    dev_add(2);
    do_sync(&a, &r);
    CHECK(jn == n + 2u && r.written == 2u,
          "reboot: two new measurements are added once");
}

static int af_at = -1;
static int af_store;

static int cb_append_f(void *u, const uint8_t rec[32]) {
    if (af_at == 0) {
        af_at = -1;
        if (af_store)
            cb_append(u, rec);
        return -1;
    }
    if (af_at > 0)
        af_at--;
    return cb_append(u, rec);
}

static int do_sync_f(xsync_anchor_t *anchor, xsync_res_t *res) {
    static radex_arch_pt_t pts[XSYNC_RING];
    static xsync_key_t keys[XSYNC_RING];
    xsync_io_t io;
    memset(&io, 0, sizeof(io));
    io.header = cb_header;
    io.read   = cb_read;
    io.append = cb_append_f;
    io.iter   = cb_iter;
    io.u      = NULL;
    io.pts    = pts;
    io.keys   = keys;
    io.poll_s = 600;
    int64_t now = off + (int64_t)dclk + 60;
    return xsync_run(&io, anchor, now, res);
}

static void test_append_fail(void) {
    xsync_anchor_t a;
    xsync_res_t r;
    int bad = 0;

    for (int store = 0; store <= 1; store++) {
        for (int at = 0; at <= 6; at++) {
            start(&a);
            dev_add(10);
            do_sync(&a, &r);
            dev_add(7);
            af_at = at;
            af_store = store;
            int rc = do_sync_f(&a, &r);
            if (rc != -4)
                bad++;
            do_sync(&a, &r);
            if (jn != 17u || dups() != 0u)
                bad++;
        }
    }
    CHECK(bad == 0,
          "append_fail: failed write during incremental sync -> every record stored once");

    int bad2 = 0;
    for (int store = 0; store <= 1; store++) {
        for (int at = 0; at <= 6; at++) {
            start(&a);
            dev_add(20);
            do_sync(&a, &r);

            uint32_t w = 0;
            for (uint32_t i = 0; i < jn; i++) {
                if (i == 3u || i == 5u || i == 7u || i == 9u ||
                    i == 11u || i == 13u || i == 15u)
                    continue;
                if (w != i)
                    memmove(J[w], J[i], 32);
                w++;
            }
            jn = w;

            a.have = 0;
            af_at = at;
            af_store = store;
            do_sync_f(&a, &r);
            do_sync(&a, &r);
            if (jn != 20u || dups() != 0u)
                bad2++;
        }
    }
    CHECK(bad2 == 0,
          "append_fail: failed write during rescan -> every record stored once");
}

static void test_equal_values(void) {
    xsync_anchor_t a;
    xsync_res_t r;
    start(&a);

    dev_add(10000);
    for (uint32_t i = 0; i < 10000u; i++)
        D[i].oa = D[i].avg = 289.0f;
    do_sync(&a, &r);
    CHECK(jn == 10000u, "equal: 10000 equal readings are 10000 records");

    reboot(&a);
    do_sync(&a, &r);
    CHECK(jn == 10000u, "equal: reboot adds nothing");

    dev_add(1);
    D[0].oa = D[0].avg = 289.0f;
    do_sync(&a, &r);
    CHECK(jn == 10001u, "equal: one new equal reading is added");
}
/* ---- main ---- */
int main(void) {
    test_clock_back();
    test_wrap_partial();
    test_reset_fallback();
    test_hdr_fix();
    test_open_policy();
    test_reboot_no_dup();   /* rc15 */
    test_append_fail();
    test_equal_values();
    printf("e2_sync: %d fails\n", g_fails);
    return g_fails ? 1 : 0;
}
