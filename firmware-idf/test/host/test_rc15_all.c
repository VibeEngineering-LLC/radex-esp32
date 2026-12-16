#define main previous_main
#include "rc15_fix.c"
#undef main
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

static char b[1 << 20];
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

    static const struct {
        const char *name;
        int kind;
    } series[] = {
        {"alt", 0},
        {"spike", 1},
        {"trend", 2}
    };
    static const int sizes[] = {1000, 129540};
    static const int maxes[] = {100, 300};
    char msg[512];

    for (size_t si = 0; si < sizeof(series) / sizeof(series[0]); ++si) {
        const char *name = series[si].name;
        int kind = series[si].kind;

        for (size_t zi = 0; zi < sizeof(sizes) / sizeof(sizes[0]); ++zi) {
            int n = sizes[zi];
            char csv_path[256];

            xh_clear();

            for (int i = 0; i < n; ++i) {
                int oa;

                if (kind == 0) {
                    oa = (i % 2 == 0) ? 100 : 300;
                } else if (kind == 1) {
                    oa = 100;
                    if (i == n / 2) oa = 5000;
                    else if (i == n / 3) oa = 7;
                } else {
                    oa = 50 + (i % 4000) / 4;
                }

                s_c.r[i].ts = 1700100000u + 600u * (uint32_t)i;
                s_c.r[i].t2000 = 800000000u + 600u * (uint32_t)i;
                s_c.r[i].oa = (float)oa;
                s_c.r[i].avg = 289;
                s_c.r[i].src = 'a';
                s_c.r[i].t10 = (i % 7 == 0)
                    ? XLOG_T10_NONE
                    : (int16_t)(150 + i % 90);
                s_c.r[i].rh = (i % 5 == 0)
                    ? XLOG_RH_NONE
                    : (uint8_t)(30 + i % 50);
            }

            s_c.n = n;
            s_agg_ok = false;

            snprintf(csv_path, sizeof csv_path, "/tmp/all_%s_%d.csv", name, n);
            FILE *csv = fopen(csv_path, "w");
            if (!csv) {
                snprintf(msg, sizeof msg,
                         "не удалось открыть файл CSV для ряда %s, n=%d: %s",
                         name, n, csv_path);
                CHECK(false, msg);
                continue;
            }

            for (int i = 0; i < n; ++i) {
                int oa = (int)s_c.r[i].oa;
                fprintf(csv, "%u,%d,", (unsigned)s_c.r[i].ts, oa);

                if (s_c.r[i].t10 != XLOG_T10_NONE) {
                    fprintf(csv, "%d", (int)s_c.r[i].t10);
                }
                fputc(',', csv);

                if (s_c.r[i].rh != XLOG_RH_NONE) {
                    fprintf(csv, "%d", (int)s_c.r[i].rh);
                }
                fputc('\n', csv);
            }

            if (fclose(csv) != 0) {
                snprintf(msg, sizeof msg,
                         "ошибка закрытия файла CSV для ряда %s, n=%d",
                         name, n);
                CHECK(false, msg);
                continue;
            }

            for (size_t mi = 0; mi < sizeof(maxes) / sizeof(maxes[0]); ++mi) {
                int max = maxes[mi];
                char q[32];
                char json_path[256];
                char cmd[1024];

                snprintf(q, sizeof q, "max=%d", max);
                int got = run_checked(q, b, sizeof b);

                snprintf(json_path, sizeof json_path,
                         "/tmp/all_%s_%d_%d.json", name, n, max);
                FILE *json = fopen(json_path, "w");
                if (!json) {
                    snprintf(msg, sizeof msg,
                             "не удалось открыть файл JSON для ряда %s, n=%d, max=%d: %s",
                             name, n, max, json_path);
                    CHECK(false, msg);
                    continue;
                }

                if (got > 0) {
                    fwrite(b, 1, (size_t)got, json);
                }

                if (fclose(json) != 0) {
                    snprintf(msg, sizeof msg,
                             "ошибка закрытия файла JSON для ряда %s, n=%d, max=%d",
                             name, n, max);
                    CHECK(false, msg);
                    continue;
                }

                snprintf(cmd, sizeof cmd,
                         "python3 test/host/rc15_all_check.py /tmp/all_%s_%d.csv /tmp/all_%s_%d_%d.json",
                         name, n, name, n, max);

                int rc = system(cmd);
                snprintf(msg, sizeof msg,
                         "проверка не пройдена для ряда %s, n=%d, max=%d (rc=%d)",
                         name, n, max, rc);
                CHECK(rc == 0, msg);
            }
        }
    }

    printf("test_rc15_all: %d fail(s)\n", fails);
    return fails;
}