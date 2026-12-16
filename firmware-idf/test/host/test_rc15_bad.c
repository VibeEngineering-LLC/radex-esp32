#define main previous_main
#include "rc15_fix.c"
#undef main
#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
static char a[1 << 20], b[1 << 20];

int main(void)
{
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));

    xh_clear();
    calls = 0;
    fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("1700100000,200,200,22,40,0");
    radon_stats_import_line("1700100600,inf,200,22,40,1");
    radon_stats_import_line("1700101200,210,210,22,40,1");
    int rows = -7;
    (void)radon_stats_import_commit_as_test(&rows);
    CHECK(rows == 2, "из трёх строк принято две: вес 0 читается как 1, inf отклонён");
    CHECK(radon_stats_import_rejected() == 1u,
          "строка с inf посчитана отклонённой");

    xh_clear();
    for (int i = 0; i < 20; ++i) {
        s_c.r[i].ts = 1700100000u + 600u * (unsigned)i;
        s_c.r[i].t2000 = 800000000u + 600u * (unsigned)i;
        s_c.r[i].oa = 100.0f;
        s_c.r[i].avg = 100.0f;
        s_c.r[i].t10 = 215;
        s_c.r[i].rh = 45;
        s_c.r[i].src = 'a';
    }
    s_c.r[7].oa = INFINITY;
    s_c.r[9].avg = INFINITY;
    s_c.n = 20;
    s_agg_ok = false;
    int n = run_range("max=100", 1, b);
    b[n] = 0;
    CHECK(strstr(b, "inf") == NULL && strstr(b, "nan") == NULL,
          "ответ history/range без inf/nan");
    memset(a, 0, sizeof(a));
    (void)radon_stats_json(a, sizeof(a), 200.0f, 0.30f, false);
    CHECK(strstr(a, "inf") == NULL && strstr(a, "nan") == NULL,
          "/api/stats без inf/nan");

    xh_clear();
    for (int i = 0; i < 20; ++i) {
        s_c.r[i].ts = 1700100000u + 600u * (unsigned)i;
        s_c.r[i].t2000 = 800000000u + 600u * (unsigned)i;
        s_c.r[i].oa = 100.0f;
        s_c.r[i].avg = 100.0f;
        s_c.r[i].t10 = 215;
        s_c.r[i].rh = 45;
        s_c.r[i].src = 'a';
    }
    s_c.r[3].oa = NAN;
    s_c.r[4].oa = -5.0f;
    s_c.r[5].oa = 300.0f;
    s_c.n = 20;
    s_agg_ok = false;
    n = run_range("max=100", 1, b);
    b[n] = 0;
    memset(a, 0, sizeof(a));
    (void)radon_stats_json(a, sizeof(a), 200.0f, 0.30f, false);

    const char *pm = strstr(b, "\"mean\":");
    const char *pall = strstr(a, "\"all\":{\"mean\":");
    double x = 0.0, y = 0.0;
    if (pm != NULL)
        x = atof(pm + (sizeof("\"mean\":") - 1));
    if (pall != NULL)
        y = atof(pall + (sizeof("\"all\":{\"mean\":") - 1));
    CHECK(pm != NULL && pall != NULL && fabs(x - y) <= 0.06,
          "среднее в range и в stats по одному набору строк");

    printf("test_rc15_bad: %d fail(s)\n", fails);
    return fails;
}