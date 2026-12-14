#define _POSIX_C_SOURCE 200809L
#define XLOG_FMT 2u
#define XLOG_WRAP 1
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "xlog_ring.h"
#include "xh_core.h"

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", (msg), __LINE__); fails++; } \
    else { printf("ok: %s\n", (msg)); } \
} while(0)

#define FL_SIZE 0x400000u
static uint8_t fl[FL_SIZE];
static int erase_count = 0;

static int m_read(void *ctx, uint32_t off, void *buf, size_t n) {
    (void)ctx;
    if (off + n > FL_SIZE) return -1;
    memcpy(buf, fl + off, n);
    return 0;
}

static int m_write(void *ctx, uint32_t off, const void *src, size_t n) {
    (void)ctx;
    const uint8_t *buf = src;
    for (size_t i = 0; i < n; i++)
        fl[off + i] &= buf[i];
    return 0;
}

static int m_erase(void *ctx, uint32_t off, size_t n) {
    (void)ctx;
    memset(fl + off, 0xFF, n);
    erase_count++;
    return 0;
}

static const xlog_ops_t OPS = { m_read, m_write, m_erase, NULL };
static uint8_t sb[4096];

static int evicted_rows = 0;

static void ev(void *u, const uint8_t *sec) {
    evicted_rows += (int)xhc_evict_sector((xhc_t *)u, sec);
}

static void rec_k(int k, uint8_t out[32]) {
    xlog_arch_t a;
    memset(&a, 0, sizeof(a));
    a.flags  = 0;
    a.sess   = 1;
    a.dflags = 0;
    a.rh     = 40;
    a.idx    = (uint16_t)(k + 1);
    a.gidx   = (uint16_t)(k % 10000);
    a.t2000  = 818000000u + 600u * (uint32_t)k;
    a.ts     = 1764684800u + 600u * (uint32_t)k;
    a.oa     = 10.0f + (float)(k % 100);
    a.avg    = a.oa + 1.0f;
    a.t10    = 200;
    xlog_arch_pack(out, &a);
}

static uint32_t it_count = 0;
static uint32_t it_first = 0;
static uint32_t it_last  = 0;

static int iter_cb(void *u, const uint8_t rec[32]) {
    (void)u;
    xlog_arch_t a;
    if (!xlog_arch_unpack(rec, &a)) return 0;
    it_count++;
    if (it_count == 1) it_first = a.ts;
    it_last = a.ts;
    return 0;
}

int main(void) {
    memset(fl, 0xFF, FL_SIZE);

    const int N = XLOG_CAP + 300;

    xhc_t C = {0};   /* rc9: поле pend */
    C.r   = (xh_row_t *)malloc((size_t)(XLOG_CAP + 1000) * sizeof(xh_row_t));
    C.n   = 0;
    C.cap = XLOG_CAP + 1000;

    xlog_ring_t R;
    int rc = xlog_ring_open(&R, &OPS, sb, 1);
    CHECK(rc == XS_OK, "ring open ok");
    R.evict   = ev;
    R.evict_u = &C;

    int app_fails = 0;
    for (int k = 0; k < N; k++) {
        uint8_t rec[32];
        rec_k(k, rec);
        if (xlog_ring_append(&R, rec) != 0) app_fails++;
        if (xhc_load_rec(&C, rec) != 0)     app_fails++;
    }
    CHECK(app_fails == 0, "all appends ok");

    CHECK(R.state == XS_OK, "ring state ok");
    CHECK(R.evicted == 3, "evicted == 3");
    CHECK(evicted_rows == 3 * 127, "evicted_rows == 381");
    CHECK(C.n == (uint32_t)(N - 3 * 127), "C.n == N - 381");

    uint32_t ts_381  = 1764684800u + 600u * 381u;
    uint32_t ts_last = 1764684800u + 600u * (uint32_t)(N - 1);
    CHECK(C.r[0].ts == ts_381, "first row ts");
    CHECK(C.r[C.n - 1].ts == ts_last, "last row ts");

    xlog_ring_t R2;
    rc = xlog_ring_open(&R2, &OPS, sb, 0);
    CHECK(rc == XS_OK, "ring reopen ok");

    it_count = 0;
    it_first = 0;
    it_last  = 0;
    rc = xlog_ring_iter(&OPS, sb, R2.head, R2.head_seq, R2.pos, iter_cb, NULL);
    CHECK(rc == (int)C.n, "iter returns record count");
    CHECK(it_count == C.n, "iter count matches C.n");
    CHECK(it_first == ts_381, "iter first ts");
    CHECK(it_last == ts_last, "iter last ts");

    free(C.r);
    printf("test_xh_wrap: %d fail(s)\n", fails);
    return fails;
}
