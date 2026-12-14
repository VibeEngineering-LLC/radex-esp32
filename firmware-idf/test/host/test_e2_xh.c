#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "xh_core.h"

#ifndef XHC_BULK
static int xhc_bulk_add(xhc_t *c, const xh_row_t *r) { return xhc_insert(c, r); }
static uint32_t xhc_bulk_end(xhc_t *c) { (void)c; return 0; }
#endif

static xh_row_t mk(uint32_t ts, char src, uint32_t t2000) {
    xh_row_t r;
    memset(&r, 0, sizeof(r));
    r.ts = ts;
    r.t2000 = t2000;
    r.oa = 5.0f;
    r.avg = 5.0f;
    r.t10 = XLOG_T10_NONE;
    r.rh = XLOG_RH_NONE;
    r.src = src;
    return r;
}

static xh_row_t B[130000];

static int fails = 0;

#define CHECK(cond, msg) do { \
    if (cond) printf("ok: %s\n", (msg)); \
    else { printf("FAIL: %s (line %d)\n", (msg), __LINE__); fails++; } \
} while (0)

static int sorted(const xhc_t *c) {
    for (uint32_t i = 0; i + 1 < c->n; i++)
        if (c->r[i].ts > c->r[i + 1].ts) return 0;
    return 1;
}

static void init_c(xhc_t *c) {
    memset(c, 0, sizeof(*c));
    c->r = B;
    c->cap = 130000;
}

/* Test 1: import_then_arch (В5) */
static void test1(void) {
    xhc_t c;
    init_c(&c);
    uint32_t T = 1765000000u;

    for (int k = 0; k < 100; k++) {
        xh_row_t row = mk(T + 600u * (uint32_t)k, 'i', 0);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    for (int k = 0; k < 100; k++) {
        xh_row_t row = mk(T + 5u + 600u * (uint32_t)k, 'a', 100000u + (uint32_t)k);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    CHECK(c.n == 100, "импорт до синхронизации не удваивает");

    int all_a = 1;
    for (uint32_t i = 0; i < c.n; i++) {
        if (c.r[i].src != 'a') { all_a = 0; break; }
    }
    CHECK(all_a, "все строки архивные");

    CHECK(sorted(&c), "отсортировано");
}

/* Test 2: import_older_kept */
static void test2(void) {
    xhc_t c;
    init_c(&c);
    uint32_t T = 1765000000u;

    for (int k = 0; k < 50; k++) {
        xh_row_t row = mk(T + 600u * (uint32_t)k, 'i', 0);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    for (int k = 0; k < 50; k++) {
        xh_row_t row = mk(T + 600u * (100u + (uint32_t)k), 'a', 0);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    CHECK(c.n == 100, "старый импорт сохраняется");
    CHECK(sorted(&c), "отсортировано");
}

/* Test 3: speed (В6) */
static void test3(void) {
    xhc_t c;
    init_c(&c);
    uint32_t T = 1765000000u;

    for (int k = 0; k < 20000; k++) {
        xh_row_t row = mk(T + 1000000u + 600u * (uint32_t)k, 'a', 0);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    clock_t t0 = clock();
    for (int k = 0; k < 100000; k++) {
        xh_row_t row = mk(T - 1000000u + 5u * (uint32_t)k, 'i', 0);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);
    clock_t t1 = clock();

    double elapsed = (double)(t1 - t0) / (double)CLOCKS_PER_SEC;
    printf("  elapsed: %.4f s\n", elapsed);

    CHECK(c.n == 120000, "120000 строк после импорта");
    CHECK(sorted(&c), "отсортировано");
    /* rc8 (вставка по одной): ~0.46 с на хосте; rc9 (пакет, одна сортировка): ~0.01 с */
    CHECK(elapsed < 0.1, "импорт 100000 старых строк быстрее 0.1 с");
}

/* Test 4: evict (В6 compaction) */
static void test4(void) {
    xhc_t c;
    init_c(&c);
    uint32_t T = 1765000000u;

    for (int k = 0; k < 300; k++) {
        xh_row_t row = mk(T + 600u * (uint32_t)k, 'a', (uint32_t)k);
        xhc_bulk_add(&c, &row);
    }
    xhc_bulk_end(&c);

    uint8_t sec[XLOG_SECTOR];
    memset(sec, 0, sizeof(sec));

    uint32_t E = 0;
    for (uint32_t i = 1; i < XLOG_CELLS; i++) {
        uint32_t k = i - 1;
        if (k < 300u && (k % 2u == 0u)) {
            xlog_arch_t a;
            memset(&a, 0, sizeof(a));
            a.flags = 0;
            a.ts = T + 600u * k;
            a.t2000 = k;
            a.oa = 5.0f;
            a.avg = 5.0f;
            a.t10 = XLOG_T10_NONE;
            a.rh = XLOG_RH_NONE;
            xlog_arch_pack(sec + i * XLOG_REC, &a);
            E++;
        }
    }

    uint32_t r = xhc_evict_sector(&c, sec);
    CHECK(r == E, "evict вернул число записей");
    CHECK(c.n == 300u - E, "осталось 300-E строк");
    CHECK(sorted(&c), "отсортировано");

    int no_even = 1;
    for (uint32_t i = 0; i < c.n; i++) {
        if (c.r[i].t2000 < XLOG_CELLS - 1u && (c.r[i].t2000 % 2u == 0u)) {
            no_even = 0;
            break;
        }
    }
    CHECK(no_even, "нет чётных t2000 < CELLS-1");

    int has_1 = 0;
    for (uint32_t i = 0; i < c.n; i++) {
        if (c.r[i].t2000 == 1u) { has_1 = 1; break; }
    }
    CHECK(has_1, "t2000==1 на месте");
}

int main(void) {
    test1();
    test2();
    test3();
    test4();
    printf("e2_xh: %d fails\n", fails);
    return fails ? 1 : 0;
}
