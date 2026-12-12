#include <stdio.h>
#include <stdint.h>
typedef struct { uint32_t points; int64_t first_ts; int64_t last_ts; } hist_cnt_t;
#include "test_cnt_cache.h"
#define PK(...) (&(tcc_key_t[]){ mk_key(__VA_ARGS__) }[0])
#include <stdbool.h>

static int g_fails  = 0;
static int g_checks = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        g_checks++;                                                     \
        if (!(cond)) {                                                  \
            g_fails++;                                                  \
            printf("FAIL: %s (line %d)\n", #cond, __LINE__);            \
        }                                                               \
    } while (0)

static tcc_key_t mk_key(int64_t start, int64_t size, int64_t mtime, uint32_t gen)
{
    tcc_key_t k;
    k.start = start;
    k.size  = size;
    k.mtime = mtime;
    k.gen   = gen;
    return k;
}

static hist_cnt_t mk_val(uint32_t points, int64_t first_ts, int64_t last_ts)
{
    hist_cnt_t v;
    v.points   = points;
    v.first_ts = first_ts;
    v.last_ts  = last_ts;
    return v;
}

/* 1. пустой кэш */
void test_empty_cache(void)
{
    tcc_t c;
    tcc_clear(&c);
    hist_cnt_t out = { 0xDEAD, 0xBEEF, 0xCAFE };
    bool r = tcc_get(&c, PK(1, 100, 200, 1), &out);
    CHECK(r == false);
    CHECK(out.points   == 0xDEAD);
    CHECK(out.first_ts == 0xBEEF);
    CHECK(out.last_ts  == 0xCAFE);
}

/* 2. попадание после put */
void test_hit_after_put(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k = mk_key(1000, 512, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);
    tcc_put(&c, &k, &v);

    hist_cnt_t out = { 0, 0, 0 };
    bool r = tcc_get(&c, &k, &out);
    CHECK(r == true);
    CHECK(out.points   == 42);
    CHECK(out.first_ts == 100);
    CHECK(out.last_ts  == 200);
}

/* 3. промах при изменении только start */
void test_miss_start_change(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k = mk_key(1000, 512, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);
    tcc_put(&c, &k, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(1001, 512, 9999, 7), &out) == false);
}

/* 4. промах при изменении только size */
void test_miss_size_change(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k = mk_key(1000, 512, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);
    tcc_put(&c, &k, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(1000, 513, 9999, 7), &out) == false);
}

/* 5. промах при изменении только mtime */
void test_miss_mtime_change(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k = mk_key(1000, 512, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);
    tcc_put(&c, &k, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(1000, 512, 10000, 7), &out) == false);
}

/* 6. промах при изменении только gen */
void test_miss_gen_change(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k = mk_key(1000, 512, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);
    tcc_put(&c, &k, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(1000, 512, 9999, 8), &out) == false);
}

/* 7. *out не меняется при промахе */
void test_out_unchanged_on_miss(void)
{
    tcc_t c;
    tcc_clear(&c);
    hist_cnt_t out = { 0x1234, 0x5678, 0x9ABC };
    bool r = tcc_get(&c, PK(9999, 1, 1, 1), &out);
    CHECK(r == false);
    CHECK(out.points   == 0x1234);
    CHECK(out.first_ts == 0x5678);
    CHECK(out.last_ts  == 0x9ABC);
}

/* 8. size < 0 не кладётся и не находится */
void test_size_negative(void)
{
    tcc_t c;
    tcc_clear(&c);
    tcc_key_t  k_neg = mk_key(1000, -1, 9999, 7);
    hist_cnt_t v = mk_val(42, 100, 200);

    tcc_put(&c, &k_neg, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, &k_neg, &out) == false);
}

/* 9. повторный put того же start с новым size */
void test_repeated_start(void)
{
    tcc_t c;
    tcc_clear(&c);

    tcc_key_t  k_old = mk_key(1000,  512, 9999, 7);
    tcc_key_t  k_new = mk_key(1000, 1024, 9999, 7);
    hist_cnt_t v     = mk_val(42, 100, 200);

    tcc_put(&c, &k_old, &v);
    tcc_put(&c, &k_new, &v);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, &k_old, &out) == false);
    CHECK(tcc_get(&c, &k_new, &out) == true);
    CHECK(out.points == 42);

    /* ещё 15 разных start должны поместиться без вытеснения */
    for (int i = 1; i <= 15; i++) {
        tcc_key_t  k  = mk_key(2000 + i, 100, 1, (uint32_t)i);
        hist_cnt_t vv = mk_val((uint32_t)i, (int64_t)i, (int64_t)(i * 2));
        tcc_put(&c, &k, &vv);
    }

    for (int i = 1; i <= 15; i++) {
        tcc_key_t  k  = mk_key(2000 + i, 100, 1, (uint32_t)i);
        hist_cnt_t o  = { 0, 0, 0 };
        CHECK(tcc_get(&c, &k, &o) == true);
        CHECK(o.points == (uint32_t)i);
    }

    /* новый ключ всё ещё на месте */
    hist_cnt_t o2 = { 0, 0, 0 };
    CHECK(tcc_get(&c, &k_new, &o2) == true);
    CHECK(o2.points == 42);
}

/* 10. 17 разных start: вытеснен только самый первый */
void test_17_evicts_first(void)
{
    tcc_t c;
    tcc_clear(&c);

    for (int i = 0; i < 17; i++) {
        tcc_key_t  k = mk_key((int64_t)i, 100, 1, (uint32_t)i);
        hist_cnt_t v = mk_val((uint32_t)i, 10, 20);
        tcc_put(&c, &k, &v);
    }

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(0, 100, 1, 0), &out) == false);

    for (int i = 1; i <= 16; i++) {
        CHECK(tcc_get(&c, PK((int64_t)i, 100, 1, (uint32_t)i), &out) == true);
    }
}

/* 11. 18-й вытесняет второй */
void test_18th_evicts_second(void)
{
    tcc_t c;
    tcc_clear(&c);

    for (int i = 0; i < 17; i++) {
        tcc_key_t  k = mk_key((int64_t)i, 100, 1, (uint32_t)i);
        hist_cnt_t v = mk_val((uint32_t)i, 10, 20);
        tcc_put(&c, &k, &v);
    }

    tcc_key_t  k17 = mk_key(17, 100, 1, 17);
    hist_cnt_t v17 = mk_val(17, 10, 20);
    tcc_put(&c, &k17, &v17);

    hist_cnt_t out = { 0, 0, 0 };
    CHECK(tcc_get(&c, PK(0, 100, 1, 0), &out) == false);
    CHECK(tcc_get(&c, PK(1, 100, 1, 1), &out) == false);

    for (int i = 2; i <= 17; i++) {
        CHECK(tcc_get(&c, PK((int64_t)i, 100, 1, (uint32_t)i), &out) == true);
    }
}

/* 12. tcc_clear очищает */
void test_clear(void)
{
    tcc_t c;
    tcc_clear(&c);

    for (int i = 0; i < 5; i++) {
        tcc_key_t  k = mk_key(100 + (int64_t)i, 50, 1, (uint32_t)i);
        hist_cnt_t v = mk_val((uint32_t)i, 5, 10);
        tcc_put(&c, &k, &v);
    }

    tcc_clear(&c);

    hist_cnt_t out = { 0, 0, 0 };
    for (int i = 0; i < 5; i++) {
        CHECK(tcc_get(&c, PK(100 + (int64_t)i, 50, 1, (uint32_t)i), &out) == false);
    }
}

int main(void)
{
    test_empty_cache();
    test_hit_after_put();
    test_miss_start_change();
    test_miss_size_change();
    test_miss_mtime_change();
    test_miss_gen_change();
    test_out_unchanged_on_miss();
    test_size_negative();
    test_repeated_start();
    test_17_evicts_first();
    test_18th_evicts_second();
    test_clear();

    printf("checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails > 0 ? 1 : 0;
}
