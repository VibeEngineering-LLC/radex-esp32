#define main previous_main
#include "rc15_fix.c"
#undef main
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

static char a[1 << 20], b[1 << 20];

static double dabs(double x) {
    return x < 0.0 ? -x : x;
}

static int range_points(const char *s) {
    const char *p = strstr(s, "],\"n\":");
    if (!p) return -1;
    p += sizeof("],\"n\":") - 1;
    return atoi(p);
}

static int run_checked(const char *q, char *dst, size_t cap) {
    int n = run_range(q, 1, dst);
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)(cap - 1);
    dst[n] = 0;
    return n;
}

int main(void) {
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc((size_t)XLOG_CAP, sizeof(xh_row_t));
    fails = 0;

    xh_clear();
    calls = 0;
    fail_at = 2;
    radon_stats_import_begin();
    radon_stats_import_line("1700100000,100,100,22,40,1");
    radon_stats_import_line("1700100600,200,200,22,40,1");
    radon_stats_import_line("1700101200,300,300,22,40,1");
    int64_t f = 0, l = 0;
    int k = xh_imp_commit(&f, &l);
    CHECK(k == 1, "находка 7: частичный импорт должен принять одну строку");
    CHECK(s_c.n == 1, "находка 7: после частичного импорта в копии должна быть одна строка");
    CHECK(f == (int64_t)1700100000, "находка 7: first частичного импорта должен быть 1700100000");
    CHECK(s_c.n > 0 && l == (int64_t)s_c.r[s_c.n - 1].ts, "находка 7: last должен соответствовать последней принятой строке");
#ifdef XH_HAS_PARTIAL
    uint32_t want = 0;
    bool p = xh_imp_partial(&want);
    CHECK(p, "находка 7: xh_imp_partial должен вернуть true после частичного импорта");
    CHECK(want == 3, "находка 7: xh_imp_partial должен сообщить число 3");
#endif

    xh_clear();
    calls = 0;
    fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("1700100000,100,100,22,40,1");
    radon_stats_import_line("1700100600,200,200,22,40,1");
    radon_stats_import_line("1700101200,300,300,22,40,1");
    int64_t f2 = 0, l2 = 0;
    int k2 = xh_imp_commit(&f2, &l2);
    CHECK(k2 == 3, "находка 7: полный импорт должен принять три строки");
    CHECK(l2 == (int64_t)1700101200, "находка 7: last полного импорта должен быть 1700101200");
#ifdef XH_HAS_PARTIAL
    want = 0;
    CHECK(!xh_imp_partial(&want), "находка 7: после полного импорта xh_imp_partial должен вернуть false");
#endif

    xh_clear();
    calls = 0;
    fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("1700100000,100,100,22,40,9");
    radon_stats_import_line("1700100600,300,300,22,40,1");
    f = 0;
    l = 0;
    k = xh_imp_commit(&f, &l);
    CHECK(k == 1, "находка 8: строка с весом больше 1 должна быть отклонена");
#ifdef XH_HAS_PARTIAL
    uint32_t rej = radon_stats_import_rejected();
    CHECK(rej == 1, "находка 8: счётчик отклонённых строк должен быть равен 1");
#endif
    s_agg_ok = false;
    const hist_agg_t *g = rs_agg_get(0, 0);
    CHECK(g->w[HA_ALL].points == 1, "находка 8: агрегат должен содержать одну точку");
    double m2 = g->w[HA_ALL].points ? (double)g->w[HA_ALL].sum / (double)g->w[HA_ALL].points : 0.0;
    CHECK(g->w[HA_ALL].points > 0 && dabs(m2 - 300.0) <= 1e-9, "находка 8: среднее должно быть равно 300");

    xh_clear();
    calls = 0;
    fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("2147483648,123,123,22,40,1");
    f = 0;
    l = 0;
    k = xh_imp_commit(&f, &l);
    CHECK(k == (int)s_c.n, "находка 8: число добавленных строк должно совпадать с размером копии");
    CHECK(k == 0, "находка 8: метка 2147483648 должна быть отклонена");

    xh_clear();
    calls = 0;
    fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("2147483647,123,123,22,40,1");
    f = 0;
    l = 0;
    k = xh_imp_commit(&f, &l);
    CHECK(k == 1, "находка 8: метка 2147483647 должна быть принята");
    CHECK(s_c.n == 1, "находка 8: после принятой метки в копии должна быть одна строка");

    xh_clear();
    s_c.n = 2;
    s_c.r[0] = (xh_row_t){.ts = (time_t)(1700100000LL + 2LL * 86400), .src = 'a', .t2000 = 800000000 + 2 * 86400, .oa = 289, .avg = 289, .t10 = 215, .rh = 45};
    s_c.r[1] = (xh_row_t){.ts = (time_t)(1700100000LL + 61LL * 86400), .src = 'a', .t2000 = 800000000 + 61 * 86400, .oa = 289, .avg = 289, .t10 = 215, .rh = 45};
    bool ok = radon_stats_assess_start_set("1700100000");
    CHECK(ok, "находка 9: radon_stats_assess_start_set должен вернуть true");
    s_agg_ok = false;
    memset(a, 0, sizeof(a));
    radon_stats_json(a, sizeof(a), 200.0f, 0.30f, false);
    const char *pa = strstr(a, "\"assess\"");
    int d1 = -1;
    double uvj = 0.0;
    bool uvj_ok = false;
    if (pa) {
        const char *pd = strstr(pa, "\"days\":");
        if (pd) d1 = atoi(pd + sizeof("\"days\":") - 1);
        const char *pu = strstr(pa, "\"uv\":");
        if (pu) {
            uvj = atof(pu + sizeof("\"uv\":") - 1);
            uvj_ok = true;
        }
    }
    CHECK(d1 == 59, "находка 9: days в JSON должен быть равен 59");
    radon_assess_t o;
    memset(&o, 0, sizeof(o));
    radon_stats_assess_range((time_t)1700100000, (time_t)0, 200.0f, 0.30f, false, &o);
    CHECK(o.days == 59, "находка 9: days в radon_stats_assess_range должен быть равен 59");
    CHECK(uvj_ok && dabs(uvj - (double)o.uv) <= 0.005, "находка 9: uv в JSON должен совпадать с результатом assess_range");

    const int n10 = 129540;
    xh_clear();
    for (int i = 0; i < n10; ++i) {
        s_c.r[i] = (xh_row_t){.ts = (time_t)(1700100000LL + 600LL * i), .src = 'a', .t2000 = 800000000 + 600 * i, .oa = 289, .avg = 289, .t10 = 215, .rh = 45};
    }
    s_c.n = n10;
    s_agg_ok = false;
    g = rs_agg_get(0, 0);
    double m10 = g->w[HA_ALL].points ? (double)g->w[HA_ALL].sum / (double)g->w[HA_ALL].points : 0.0;
    CHECK(g->w[HA_ALL].points > 0 && dabs(m10 - 289.0) <= 1e-9, "находка 10: точное среднее суммы должно быть равно 289");
    memset(&o, 0, sizeof(o));
    radon_stats_assess_range((time_t)0, (time_t)0, 200.0f, 0.30f, false, &o);
    CHECK(dabs((double)o.c - 289.0) <= 1e-4, "находка 10: o.c должен быть равен 289.0");

    xh_clear();
    for (int i = 0; i < 600; ++i) {
        int val = (i % 2) ? 300 : 100;
        s_c.r[i] = (xh_row_t){.ts = (time_t)(1700100000LL + 600LL * i), .src = 'a', .t2000 = 800000000 + 600 * i, .oa = val, .avg = 289, .t10 = 215, .rh = 45};
    }
    s_c.n = 600;
    s_agg_ok = false;
    run_checked("max=300", b, sizeof(b));
    int k6 = range_points(b);
    CHECK(k6 > 0 && k6 <= 300, "находка 11: число точек при прореживании не должно превышать 300");
    CHECK(strstr(b, "\"t\":1700459400") != NULL, "находка 11: в ответе должна присутствовать последняя точка");
    CHECK(strstr(b, "\"mean\":200.00") != NULL, "находка 11: mean должен быть посчитан по всем строкам и равен 200.00");

    const int ns[3] = {99, 10000, 129540};
    const int mxs[3] = {1, 300, 1000};
    for (int j = 0; j < 3; ++j) {
        int n = ns[j];
        xh_clear();
        for (int i = 0; i < n; ++i) {
            s_c.r[i] = (xh_row_t){.ts = (time_t)(1700100000LL + 600LL * i), .src = 'a', .t2000 = 800000000 + 600 * i, .oa = 289, .avg = 289, .t10 = 215, .rh = 45};
        }
        s_c.n = n;
        s_agg_ok = false;
        int64_t last_ts = 1700100000LL + 600LL * (n - 1);
        char needle[64];
        snprintf(needle, sizeof(needle), "\"t\":%lld", (long long)last_ts);
        for (int q = 0; q < 3; ++q) {
            int mx = mxs[q];
            char query[32];
            snprintf(query, sizeof(query), "max=%d", mx);
            run_checked(query, b, sizeof(b));
            int kk = range_points(b);
            int lim = mx < 50 ? 50 : mx;
            char msg[256];
            snprintf(msg, sizeof(msg), "находка 11: n=%d max=%d, число точек %d вне предела %d", n, mx, kk, lim);
            CHECK(kk > 0 && kk <= lim, msg);
            snprintf(msg, sizeof(msg), "находка 11: n=%d max=%d, отсутствует последняя точка t=%lld", n, mx, (long long)last_ts);
            CHECK(strstr(b, needle) != NULL, msg);
        }
    }

    printf("test_rc15_calc: %d fail(s)\n", fails);
    return fails;
}