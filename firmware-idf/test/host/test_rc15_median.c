#define main previous_main
#include "rc15_fix.c"
#undef main
#include <stdlib.h>
#include <math.h>
static char b[1 << 20];
#include <stdio.h>
#include <string.h>

int main(void)
{
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));

    for (int i = 0; i < 1000; ++i) {
        xh_row_t *row = &s_c.r[i];
        uint32_t ts = 1700100000u + 600u * (uint32_t)i;
        if (i >= 500)
            ts += 15u * 86400u;

        row->ts = ts;
        row->t2000 = ts - 946684800u;
        row->oa = 100.0f;
        row->avg = 100.0f;
        row->t10 = (i % 2 == 0) ? 215 : XLOG_T10_NONE;
        row->rh = (i % 3 == 0) ? 45 : XLOG_RH_NONE;
        row->src = 'a';
    }

    s_c.n = 1000;
    s_agg_ok = false;

    int n = run_range("max=100", 1, b);
    b[n] = 0;
    printf("%.400s\n", b);

    CHECK(strstr(b, "\"med\":600,") != NULL, "радон: медиана шага 10 мин при дыре 15 суток");
    CHECK(strstr(b, "\"medc\":1200,") != NULL, "температура через строку: медиана 20 мин");
    CHECK(strstr(b, "\"medh\":1800,") != NULL, "влажность раз в три строки: медиана 30 мин");

    printf("test_rc15_median: %d fail(s)\n", fails);
    return fails;
}