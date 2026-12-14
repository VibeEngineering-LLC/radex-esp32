#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "xlog_sync.h"

#define XSYNC_RING 10000u
#define JCAP 200000u

/* ================= Device model ================= */
static radex_arch_pt_t D[XSYNC_RING];
static uint32_t dev_written;
static uint8_t  dev_sess;
static uint16_t dev_idx;
static uint32_t dev_t2000 = 818000000u;
static int      noclock;

static void dev_add(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        radex_arch_pt_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.t      = dev_t2000;
        rec.oa     = 10.0f + (float)(dev_written % 997u) * 0.5f;
        rec.avg    = rec.oa + 1.0f;
        rec.t10    = 215;
        rec.rh     = 45;
        rec.skip   = 0;
        rec.idx    = ++dev_idx;
        rec.sess   = dev_sess;
        rec.dflags = 0;
        D[dev_written % XSYNC_RING] = rec;
        dev_written++;
        dev_t2000 += 600u;
    }
}

static void dev_reset(void) {
    dev_written = 0;
    dev_idx     = 0;
    dev_sess    = 1;
    dev_t2000 += 86400u;
}

/* ================= Journal model ================= */
static uint8_t  J[JCAP][32];
static uint32_t jn;
static int      fail_at;

/* ================= IO callbacks ================= */
static int cb_header(void *u, uint16_t *last_gidx, uint32_t *total, int64_t *offset) {
    (void)u;
    if (noclock) return 1;
    if (dev_written == 0) {
        *last_gidx = 0;
        *total     = 0;
    } else {
        *last_gidx = (uint16_t)((dev_written - 1u) % XSYNC_RING);
        *total     = dev_written < XSYNC_RING ? dev_written : XSYNC_RING;
    }
    *offset = 946684800LL;
    return 0;
}

static int cb_read(void *u, uint32_t want, radex_arch_pt_t *pts, uint32_t *got) {
    (void)u;
    uint32_t total = dev_written < XSYNC_RING ? dev_written : XSYNC_RING;
    if (want > total) return -1;
    for (uint32_t i = 0; i < want; i++)
        pts[i] = D[(dev_written - 1u - i) % XSYNC_RING];
    *got = want;
    return 0;
}

static int cb_append(void *u, const uint8_t rec[32]) {
    (void)u;
    if ((int)jn == fail_at) {
        fail_at = -1;
        return -1;
    }
    memcpy(J[jn], rec, 32);
    jn++;
    return 0;
}

static int cb_iter(void *u, int (*cb)(void *c, const uint8_t rec[32]), void *c) {
    (void)u;
    for (uint32_t i = 0; i < jn; i++) {
        int r = cb(c, J[i]);
        if (r != 0) return r;
    }
    return 0;
}

/* ================= Test helpers ================= */
static int fails;

#define CHECK(c, m) do { \
    if (c) printf("ok: %s\n", m); \
    else { printf("FAIL: %s (line %d)\n", m, __LINE__); fails++; } \
} while(0)

static int sync(xsync_anchor_t *anchor, xsync_res_t *res) {
    static radex_arch_pt_t pts[XSYNC_RING];
    static xsync_key_t    keys[XSYNC_RING];
    xsync_io_t io;
    memset(&io, 0, sizeof(io));
    io.header  = cb_header;
    io.read    = cb_read;
    io.append  = cb_append;
    io.iter    = cb_iter;
    io.u       = NULL;
    io.pts     = pts;
    io.keys    = keys;
    io.poll_s  = 600;
    int64_t now = 946684800LL + (int64_t)dev_t2000 + 60;
    return xsync_run(&io, anchor, now, res);
}

static int has_t(uint32_t t2000) {
    for (uint32_t i = 0; i < jn; i++) {
        xlog_arch_t a;
        if (xlog_arch_unpack(J[i], &a)) {
            if (a.t2000 == t2000) return 1;
        }
    }
    return 0;
}

struct kkey { uint32_t t2000; uint8_t sess; uint16_t idx; };

static int cmp_kkey(const void *a, const void *b) {
    const struct kkey *ka = (const struct kkey *)a;
    const struct kkey *kb = (const struct kkey *)b;
    if (ka->t2000 != kb->t2000) return ka->t2000 > kb->t2000 ? 1 : -1;
    if (ka->sess  != kb->sess)  return ka->sess  > kb->sess  ? 1 : -1;
    if (ka->idx   != kb->idx)   return ka->idx   > kb->idx   ? 1 : -1;
    return 0;
}

static void check_journal(const char *msg) {
    if (jn == 0) { CHECK(1, msg); return; }
    struct kkey *kk   = (struct kkey *)malloc(jn * sizeof(struct kkey));
    xlog_arch_t *recs = (xlog_arch_t *)malloc(jn * sizeof(xlog_arch_t));
    int valid = 0;
    for (uint32_t i = 0; i < jn; i++) {
        xlog_arch_t a;
        if (xlog_arch_unpack(J[i], &a)) {
            recs[valid] = a;
            kk[valid].t2000 = a.t2000;
            kk[valid].sess  = a.sess;
            kk[valid].idx   = a.idx;
            valid++;
        }
    }
    /* (a) no duplicate (t2000, sess, idx) */
    qsort(kk, (size_t)valid, sizeof(struct kkey), cmp_kkey);
    int dups = 0;
    for (int i = 1; i < valid; i++) {
        if (kk[i].t2000 == kk[i-1].t2000 &&
            kk[i].sess  == kk[i-1].sess  &&
            kk[i].idx   == kk[i-1].idx) {
            dups = 1; break;
        }
    }
    CHECK(!dups, msg);

    /* (b) every device-ring record present in journal */
    uint32_t total = dev_written < XSYNC_RING ? dev_written : XSYNC_RING;
    int all_in = 1;
    for (uint32_t i = 0; i < total && all_in; i++) {
        uint32_t pos = (dev_written - 1u - i) % XSYNC_RING;
        radex_arch_pt_t *pt = &D[pos];
        int found = 0;
        for (int j = 0; j < valid; j++) {
            if (recs[j].t2000 == pt->t && recs[j].sess == pt->sess && recs[j].idx == pt->idx) {
                found = 1; break;
            }
        }
        if (!found) all_in = 0;
    }
    CHECK(all_in, msg);

    free(kk);
    free(recs);
}

static void fresh_state(void) {
    memset(D, 0, sizeof(D));
    dev_written = 0;
    dev_idx     = 0;
    dev_sess    = 1;
    dev_t2000   = 818000000u;
    memset(J, 0, sizeof(J));
    jn      = 0;
    fail_at = -1;
    noclock = 0;
}

/* ================= main ================= */
int main(void) {
    fails = 0;

    /* ---- Case 1: initial full sync (ring wrap) ---- */
    fresh_state();
    dev_add(12708);
    {
        uint16_t lg; uint32_t tot; int64_t off;
        cb_header(NULL, &lg, &tot, &off);
        CHECK(lg == 2707, "case1: last_gidx == 2707");
    }
    {
        xsync_anchor_t anc; xsync_res_t res;
        memset(&anc, 0, sizeof(anc));
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case1: rc == 0");
        CHECK(res.written == 10000, "case1: written == 10000");
        CHECK(res.rescan == 1, "case1: rescan == 1");
        check_journal("case1: journal");
        xlog_arch_t a0;
        int ok = xlog_arch_unpack(J[0], &a0) && a0.t2000 == 818000000u + 600u * 2708u;
        CHECK(ok, "case1: first J t2000");
    }

    /* ---- Case 2: deltas 1..6 ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        /* recover anchor from case 1: redo full sync to get a valid anchor */
        fresh_state();
        dev_add(12708);
        memset(&anc, 0, sizeof(anc));
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);

        for (int k = 1; k <= 6; k++) {
            dev_add((uint32_t)k);
            memset(&res, 0, sizeof(res));
            int rc = sync(&anc, &res);
            char msg[128];
            snprintf(msg, sizeof(msg), "case2 k=%d: rc==0 written==%d rescan==0", k, k);
            CHECK(rc == 0 && res.written == (uint32_t)k && res.rescan == 0, msg);
            char jmsg[128];
            snprintf(jmsg, sizeof(jmsg), "case2 k=%d: journal", k);
            check_journal(jmsg);
        }
    }

    /* ---- Case 3: delta 0 ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        dev_add(12708);
        memset(&anc, 0, sizeof(anc));
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        dev_add(1);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        uint32_t jn0 = jn;
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case3: rc == 0");
        CHECK(res.written == 0, "case3: written == 0");
        CHECK(res.rescan == 0, "case3: rescan == 0");
        CHECK(jn == jn0, "case3: jn unchanged");
    }

    /* ---- Case 4: ring wrap 9999 -> 0 ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(9998);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        dev_add(5);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case4: rc == 0");
        CHECK(res.written == 5, "case4: written == 5");
        CHECK(res.rescan == 0, "case4: rescan == 0");
        check_journal("case4: journal");
    }

    /* ---- Case 5: device reset ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(300);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        uint32_t jn0 = jn;
        xlog_arch_t a0;
        xlog_arch_unpack(J[0], &a0);
        uint32_t first_t = a0.t2000;
        dev_reset();
        dev_add(50);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case5: rc == 0");
        CHECK(res.written == 50, "case5: written == 50");
        CHECK(res.rescan == 1, "case5: rescan == 1");
        CHECK(has_t(first_t), "case5: old record kept");
        check_journal("case5: journal");
        (void)jn0;
    }

    /* ---- Case 6: forgot old records ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(10000);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        dev_add(4000);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case6: rc == 0");
        CHECK(res.written == 4000, "case6: written == 4000");
        CHECK(jn == 14000, "case6: jn == 14000");
        CHECK(has_t(818000000u), "case6: oldest kept on board");
    }

    /* ---- Case 7: board off longer than ring ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(1000);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        dev_add(15000);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case7: rc == 0");
        CHECK(res.rescan == 1, "case7: rescan == 1");
        CHECK(res.written == 10000, "case7: written == 10000");
        CHECK(jn == 11000, "case7: jn == 11000");
        CHECK(!has_t(818000000u + 600u * 1000u), "case7: hole at rec 1001");
        CHECK(!has_t(818000000u + 600u * 4999u), "case7: hole at rec 5000");
        CHECK(has_t(818000000u), "case7: first record present");
        CHECK(has_t(818000000u + 600u * 999u), "case7: 1000th record present");
        check_journal("case7: journal");
    }

    /* ---- Case 8: re-read does not duplicate ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(500);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        memset(&anc, 0, sizeof(anc));
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case8: rc == 0");
        CHECK(res.written == 0, "case8: written == 0");
        CHECK(res.dup == 500, "case8: dup == 500");
        CHECK(res.rescan == 1, "case8: rescan == 1");
        CHECK(jn == 500, "case8: jn == 500");
    }

    /* ---- Case 9: torn batch ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(100);
        fail_at = 37;
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == -4, "case9: rc == -4");
        CHECK(jn == 37, "case9: jn == 37");
        memset(&res, 0, sizeof(res));
        rc = sync(&anc, &res);
        CHECK(rc == 0, "case9: retry rc == 0");
        CHECK(jn == 100, "case9: jn == 100");
        check_journal("case9: journal");
    }

    /* ---- Case 10: noclock ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        noclock = 1;
        dev_add(10);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 1, "case10: rc == 1");
        CHECK(jn == 0, "case10: jn == 0");
        noclock = 0;
    }

    /* ---- Case 11: device replaced ---- */
    {
        xsync_anchor_t anc; xsync_res_t res;
        fresh_state();
        memset(&anc, 0, sizeof(anc));
        dev_add(200);
        memset(&res, 0, sizeof(res));
        sync(&anc, &res);
        dev_reset();
        dev_add(205);
        memset(&res, 0, sizeof(res));
        int rc = sync(&anc, &res);
        CHECK(rc == 0, "case11: rc == 0");
        CHECK(res.rescan == 1, "case11: rescan == 1");
        CHECK(res.written == 205, "case11: written == 205");
        CHECK(jn == 405, "case11: jn == 405");
        check_journal("case11: journal");
    }

    printf("test_xlog_sync: %d fail(s)\n", fails);
    return fails;
}
