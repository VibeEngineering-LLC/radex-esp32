#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "xh_core.h"

static int fails = 0;

#define CHECK(cond, msg) do { \
    if (cond) { printf("ok: %s\n", msg); } \
    else { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
} while (0)

static xh_row_t R(uint32_t ts, char src) {
    xh_row_t r;
    memset(&r, 0, sizeof(r));
    r.ts = ts;
    r.t2000 = (src == 'a') ? ts - 946684800u : 0u;
    r.oa = 1.0f;
    r.avg = 1.0f;
    r.t10 = 200;
    r.rh = 40;
    r.src = src;
    return r;
}

static uint32_t commit(xhc_t *c, xh_row_t *batch, uint32_t n, uint32_t arch_min_ts) {
    uint32_t kept = xhc_imp_filter(batch, n, arch_min_ts, c);
    for (uint32_t i = 0; i < kept; i++)
        xhc_insert(c, &batch[i]);
    return kept;
}

int main(void) {
    /* --- Case 1: archive present, mixed batch --- */
    {
        xhc_t copy = {0};   /* rc9: поле pend */
        copy.r = (xh_row_t *)malloc(4096 * sizeof(xh_row_t));
        if (!copy.r) { printf("FAIL: malloc (line %d)\n", __LINE__); fails++; return 1; }
        copy.n = 0;
        copy.cap = 4096;

        for (uint32_t k = 0; k < 100u; k++)
            { xh_row_t rr = R(1765000000u + 600u * k, 'a'); xhc_insert(&copy, &rr); }

        xh_row_t batch[] = {
            R(1764990000u, 'i'),
            R(1764000000u, 'i'),
            R(1765000000u, 'i'),
            R(1765000600u, 'i'),
            R(1766000000u, 'i'),
            R(1764990000u, 'i'),
            R(1764500000u, 'i'),
        };
        uint32_t kept = commit(&copy, batch, 7u, 1765000000u);

        CHECK(kept == 3u, "case1: kept == 3");
        CHECK(copy.n == 103u, "case1: copy.n == 103");
        CHECK(xhc_has_ts(&copy, 1764000000u), "case1: has ts 1764000000");
        CHECK(xhc_has_ts(&copy, 1764500000u), "case1: has ts 1764500000");
        CHECK(xhc_has_ts(&copy, 1764990000u), "case1: has ts 1764990000");
        CHECK(!xhc_has_ts(&copy, 1766000000u), "case1: no ts 1766000000");

        int sorted = 1;
        for (uint32_t i = 0; i + 1u < copy.n; i++) {
            if (copy.r[i].ts > copy.r[i + 1u].ts) { sorted = 0; break; }
        }
        CHECK(sorted, "case1: copy is sorted");

        int src_ok = 1;
        uint32_t new_ts[3] = {1764000000u, 1764500000u, 1764990000u};
        for (int i = 0; i < 3; i++) {
            int found = 0;
            for (uint32_t j = 0; j < copy.n; j++) {
                if (copy.r[j].ts == new_ts[i]) {
                    if (copy.r[j].src != 'i') src_ok = 0;
                    found = 1;
                    break;
                }
            }
            if (!found) src_ok = 0;
        }
        CHECK(src_ok, "case1: new rows have src 'i'");

        free(copy.r);
    }

    /* --- Case 2: repeat import of same batch --- */
    {
        xhc_t copy = {0};   /* rc9: поле pend */
        copy.r = (xh_row_t *)malloc(4096 * sizeof(xh_row_t));
        if (!copy.r) { printf("FAIL: malloc (line %d)\n", __LINE__); fails++; return 1; }
        copy.n = 0;
        copy.cap = 4096;

        for (uint32_t k = 0; k < 100u; k++)
            { xh_row_t rr = R(1765000000u + 600u * k, 'a'); xhc_insert(&copy, &rr); }

        xh_row_t b1[] = {
            R(1764990000u, 'i'), R(1764000000u, 'i'), R(1765000000u, 'i'),
            R(1765000600u, 'i'), R(1766000000u, 'i'), R(1764990000u, 'i'),
            R(1764500000u, 'i'),
        };
        commit(&copy, b1, 7u, 1765000000u);

        xh_row_t b2[] = {
            R(1764990000u, 'i'), R(1764000000u, 'i'), R(1765000000u, 'i'),
            R(1765000600u, 'i'), R(1766000000u, 'i'), R(1764990000u, 'i'),
            R(1764500000u, 'i'),
        };
        uint32_t kept = commit(&copy, b2, 7u, 1765000000u);

        CHECK(kept == 0u, "case2: kept == 0");
        CHECK(copy.n == 103u, "case2: n stays 103");

        free(copy.r);
    }

    /* --- Case 3: partial previous import (power cut) --- */
    {
        xhc_t copy = {0};   /* rc9: поле pend */
        copy.r = (xh_row_t *)malloc(4096 * sizeof(xh_row_t));
        if (!copy.r) { printf("FAIL: malloc (line %d)\n", __LINE__); fails++; return 1; }
        copy.n = 0;
        copy.cap = 4096;

        for (uint32_t k = 0; k < 100u; k++)
            { xh_row_t rr = R(1765000000u + 600u * k, 'a'); xhc_insert(&copy, &rr); }
        { xh_row_t rr = R(1764000000u, 'i'); xhc_insert(&copy, &rr); }

        xh_row_t batch[] = {
            R(1764990000u, 'i'), R(1764000000u, 'i'), R(1765000000u, 'i'),
            R(1765000600u, 'i'), R(1766000000u, 'i'), R(1764990000u, 'i'),
            R(1764500000u, 'i'),
        };
        uint32_t kept = commit(&copy, batch, 7u, 1765000000u);

        CHECK(kept == 2u, "case3: kept == 2");
        CHECK(copy.n == 103u, "case3: n == 103");

        free(copy.r);
    }

    /* --- Case 4: no archive yet --- */
    {
        xhc_t copy = {0};   /* rc9: поле pend */
        copy.r = (xh_row_t *)malloc(16 * sizeof(xh_row_t));
        if (!copy.r) { printf("FAIL: malloc (line %d)\n", __LINE__); fails++; return 1; }
        copy.n = 0;
        copy.cap = 16;

        xh_row_t batch[] = {
            R(1700000000u, 'i'),
            R(1700000600u, 'i'),
            R(1700000600u, 'i'),
        };
        uint32_t kept = commit(&copy, batch, 3u, 0u);

        CHECK(kept == 2u, "case4: kept == 2");

        free(copy.r);
    }

    printf("test_xh_import: %d fail(s)\n", fails);
    return fails;
}
