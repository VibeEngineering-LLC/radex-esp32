#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "xh_core.h"

static int fails = 0;

#define CHECK(cond, msg) do { \
    if (cond) { printf("ok: %s\n", msg); } \
    else { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
} while (0)

static int dump(xhc_t *c, int64_t from, int64_t to, char *out, size_t cap)
{
    xhs_t s;
    xhs_init(&s, from, to);
    size_t total = 0;
    char buf[2048];
    int len;
    while ((len = xhs_next(&s, c, 1, buf, sizeof(buf))) > 0) {
        if (total + (size_t)len >= cap) break;
        memcpy(out + total, buf, (size_t)len);
        total += (size_t)len;
    }
    out[total] = '\0';
    return (int)total;
}

int main(void)
{
    setenv("TZ", "UTC0", 1);
    tzset();

    /* ---- Case 1: Exact bytes on battle-like rows ---- */
    {
        xhc_t c = {0};   /* rc9: поле pend */
        c.r = (xh_row_t *)calloc(16, sizeof(xh_row_t));
        c.n = 0;
        c.cap = 16;

        xh_row_t ra = {1765700600u, 1765700600u - 946684800u + 3u,
                       276.4f, 280.1f, 214, 46, 'a'};
        xh_row_t rb = {1765700000u, 1765700000u - 946684800u + 3u,
                       297.3f, 276.4f, 215, 45, 'a'};
        xh_row_t rc = {1700003600u, 0u,
                       12.0f, 11.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'i'};

        xhc_insert(&c, &ra);
        xhc_insert(&c, &rb);
        xhc_insert(&c, &rc);

        char out[4096];
        dump(&c, INT64_MIN, INT64_MAX, out, sizeof(out));

        const char *expected =
            RADON_CSV_HEADER_TXT
            "1700003600,12.00,11.00,nan,nan,1,,i\n"
            "1765700000,297.30,276.40,21.5,45,1,1765700003,a\n"
            "1765700600,276.40,280.10,21.4,46,1,1765700603,a\n";

        CHECK(strcmp(out, expected) == 0, "case1 exact bytes");

        int has_high = 0;
        for (int i = 0; out[i] != '\0'; i++) {
            if ((unsigned char)out[i] >= 0x80u) { has_high = 1; break; }
        }
        CHECK(!has_high, "case1 no bytes >= 0x80");

        free(c.r);
    }

    /* ---- Case 2: Window filtering ---- */
    {
        xhc_t c = {0};   /* rc9: поле pend */
        c.r = (xh_row_t *)calloc(16, sizeof(xh_row_t));
        c.n = 0;
        c.cap = 16;

        xh_row_t ra = {1765700600u, 1765700600u - 946684800u + 3u,
                       276.4f, 280.1f, 214, 46, 'a'};
        xh_row_t rb = {1765700000u, 1765700000u - 946684800u + 3u,
                       297.3f, 276.4f, 215, 45, 'a'};
        xh_row_t rc = {1700003600u, 0u,
                       12.0f, 11.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'i'};

        xhc_insert(&c, &ra);
        xhc_insert(&c, &rb);
        xhc_insert(&c, &rc);

        char out[4096];

        dump(&c, 1765700000, 1765700000, out, sizeof(out));
        const char *exp_b =
            RADON_CSV_HEADER_TXT
            "1765700000,297.30,276.40,21.5,45,1,1765700003,a\n";
        CHECK(strcmp(out, exp_b) == 0, "case2 window [1765700000,1765700000] only B");

        dump(&c, 1765700001, 1765700599, out, sizeof(out));
        CHECK(strcmp(out, RADON_CSV_HEADER_TXT) == 0, "case2 window empty header only");

        dump(&c, 1765700000, 1765700600, out, sizeof(out));
        int nl = 0;
        for (int i = 0; out[i] != '\0'; i++)
            if (out[i] == '\n') nl++;
        CHECK(nl == 3, "case2 window [..000,..600] three newlines");

        free(c.r);
    }

    /* ---- Case 3: Generation change in the middle ---- */
    {
        xhc_t c = {0};   /* rc9: поле pend */
        c.r = (xh_row_t *)calloc(64, sizeof(xh_row_t));
        c.n = 0;
        c.cap = 64;

        for (int k = 0; k < 20; k++) {
            uint32_t ts = 1765000000u + 600u * (uint32_t)k;
            xh_row_t row = {ts, ts - 946684800u,
                            0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
            xhc_insert(&c, &row);
        }

        xhs_t s;
        xhs_init(&s, INT64_MIN, INT64_MAX);
        char buf[2048];
        int len;

        long long ts_arr[64];
        int ts_cnt = 0;

        /* header */
        len = xhs_next(&s, &c, 1, buf, sizeof(buf));
        CHECK(len > 0, "case3 header returned");

        /* 10 data lines gen 1 */
        for (int i = 0; i < 10; i++) {
            len = xhs_next(&s, &c, 1, buf, sizeof(buf));
            if (len <= 0) break;
            ts_arr[ts_cnt++] = strtoll(buf, NULL, 10);
        }
        CHECK(ts_cnt == 10, "case3 first 10 lines with gen 1");

        /* mutations */
        uint32_t ts_before = 1765000000u + 600u * 3u + 1u;
        uint32_t ts_after  = 1765000000u + 600u * 25u;
        uint32_t ts_rm     = 1765000000u + 600u * 15u;

        xh_row_t nb = {ts_before, ts_before - 946684800u,
                       0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
        xh_row_t na = {ts_after,  ts_after  - 946684800u,
                       0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};

        xhc_insert(&c, &nb);
        xhc_insert(&c, &na);
        xhc_remove(&c, 'a', ts_rm, ts_rm - 946684800u);

        /* continue gen 2 */
        while ((len = xhs_next(&s, &c, 2, buf, sizeof(buf))) > 0) {
            ts_arr[ts_cnt++] = strtoll(buf, NULL, 10);
        }

        CHECK(ts_cnt == 20, "case3 total 20 data lines (10+9+1)");

        int inc = 1;
        for (int i = 1; i < ts_cnt; i++) {
            if (ts_arr[i] <= ts_arr[i - 1]) { inc = 0; break; }
        }
        CHECK(inc, "case3 strictly increasing ts");

        int ok10_14 = 1, ok16_19 = 1, ok_after = 0, not_15 = 1;
        long long e15 = 1765000000LL + 600LL * 15LL;
        for (int i = 0; i < ts_cnt; i++) {
            long long t = ts_arr[i];
            if (t >= 1765000000LL + 600LL * 10LL && t <= 1765000000LL + 600LL * 14LL) { /* placeholder */ }
            if (t == e15) not_15 = 0;
        }
        for (int k = 10; k <= 14; k++) {
            long long ev = 1765000000LL + 600LL * (long long)k;
            int f = 0;
            for (int i = 0; i < ts_cnt; i++) if (ts_arr[i] == ev) { f = 1; break; }
            if (!f) ok10_14 = 0;
        }
        for (int k = 16; k <= 19; k++) {
            long long ev = 1765000000LL + 600LL * (long long)k;
            int f = 0;
            for (int i = 0; i < ts_cnt; i++) if (ts_arr[i] == ev) { f = 1; break; }
            if (!f) ok16_19 = 0;
        }
        long long ev_a = 1765000000LL + 600LL * 25LL;
        for (int i = 0; i < ts_cnt; i++) if (ts_arr[i] == ev_a) { ok_after = 1; break; }

        CHECK(ok10_14, "case3 contains k=10..14");
        CHECK(ok16_19, "case3 contains k=16..19");
        CHECK(ok_after, "case3 contains new row ts 1765000000+600*25");
        CHECK(not_15, "case3 does NOT contain k=15");

        free(c.r);
    }

    /* ---- Case 4: xhc_insert keeps order / eviction ---- */
    {
        xhc_t c = {0};   /* rc9: поле pend */
        c.r = (xh_row_t *)calloc(8, sizeof(xh_row_t));
        c.n = 0;
        c.cap = 8;

        xh_row_t r5 = {5, 5, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
        xh_row_t r3 = {3, 3, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
        xh_row_t r9 = {9, 9, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};

        xhc_insert(&c, &r5);
        xhc_insert(&c, &r3);
        xhc_insert(&c, &r9);
        xhc_insert(&c, &r3);

        CHECK(c.n == 4 && c.r[0].ts == 3 && c.r[1].ts == 3 &&
              c.r[2].ts == 5 && c.r[3].ts == 9,
              "case4 insert 5,3,9,3 gives sorted 3,3,5,9");

        /* full copy cap 4 */
        xhc_t c2;
        c2.r = (xh_row_t *)calloc(4, sizeof(xh_row_t));
        c2.n = 0;
        c2.cap = 4;

        xhc_insert(&c2, &r3);
        xhc_insert(&c2, &r5);
        xhc_insert(&c2, &r9);
        xhc_insert(&c2, &r3);

        xh_row_t r1 = {1, 1, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
        xh_row_t r7 = {7, 7, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};

        int ret1 = xhc_insert(&c2, &r1);
        CHECK(ret1 == -1 && c2.n == 4, "case4 full insert ts=1 returns -1, n stays 4");

        int ret7 = xhc_insert(&c2, &r7);
        CHECK(ret7 == 0 && c2.n == 4 &&
              c2.r[0].ts == 3 && c2.r[1].ts == 5 && c2.r[2].ts == 7 && c2.r[3].ts == 9,
              "case4 insert ts=7 evicts min, order 3,5,7,9");

        free(c.r);
        free(c2.r);
    }

    /* ---- Case 5: xhc_remove ---- */
    {
        xhc_t c = {0};   /* rc9: поле pend */
        c.r = (xh_row_t *)calloc(8, sizeof(xh_row_t));
        c.n = 0;
        c.cap = 8;

        xh_row_t r5 = {5, 5, 0.0f, 0.0f, (int16_t)XLOG_T10_NONE, (uint8_t)XLOG_RH_NONE, 'a'};
        xhc_insert(&c, &r5);
        uint32_t n_before = c.n;

        int ret = xhc_remove(&c, 'a', 5, 5);
        CHECK(ret == 1 && c.n == n_before - 1, "case5 remove('a',5,5) returns 1, n decreases");

        int ret2 = xhc_remove(&c, 'a', 5, 5);
        CHECK(ret2 == 0, "case5 second remove returns 0");

        free(c.r);
    }

    printf("test_xh_stream: %d fail(s)\n", fails);
    return fails;
}
