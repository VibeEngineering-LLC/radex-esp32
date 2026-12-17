#pragma once
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "xh.h"
#include "radon_stats.h"

/* Округление до 2 знаков после точки (эмуляция %.2f без текста) */
static inline float xh_r2(float x)
{
    float y;
    if (xhf_r2(x, &y)) return y;   /* целочисленно: double на ESP32-S3 программный, ~10 мкс на значение */
    if (!isfinite(x) || fabsf(x) >= 131072.0f)
        return x;
    double s = (double)x * 100.0;
    double q = rint(s);
    /* точный тай — даём libc самой решить */
    if (fabs(s - q) == 0.5) {
        char b[32];
        snprintf(b, sizeof b, "%.2f", (double)x);
        return strtof(b, NULL);
    }
    return (float)(q / 100.0);
}

/* Преобразование внутреннего ряда в radon_row_t */
static inline void xhc_to_row(const xh_row_t *x, radon_row_t *o)
{
    memset(o, 0, sizeof *o);
    o->ts        = (time_t)x->ts;
    o->radon     = xh_r2(x->oa);
    o->radon_avg = xh_r2(x->avg);
    o->temp      = (x->t10 == XLOG_T10_NONE) ? NAN : (float)x->t10 / 10.0f;
    o->hum       = (x->rh  == XLOG_RH_NONE)  ? NAN : (float)x->rh;
    o->w         = 1;
    /* dev и src остаются нулевыми — внутренние читатели их не используют,
       а dev стоил бы mktime */
}

/* Следующая строка курсора в диапазоне [from, to]; NULL если конец */
static inline const xh_row_t *xhs_row(xhs_t *s, const xhc_t *c, uint32_t gen)
{
    if (!s->pos_ok || s->gen != gen) {
        s->gen    = gen;
        s->pos_ok = 1;
        uint32_t lo;
        if (s->from < 0)
            lo = 0;
        else if (s->from > (int64_t)UINT32_MAX)
            lo = UINT32_MAX;
        else
            lo = (uint32_t)s->from;
        s->i = s->any ? xhc_ub(c, s->last_ts) : xhc_lb(c, lo);
    }
    while (s->i < c->n) {
        const xh_row_t *x = &c->r[s->i];
        if ((int64_t)x->ts > s->to)
            return NULL;
        if ((int64_t)x->ts < s->from) {
            s->i++;
            continue;
        }
        s->i++;
        s->last_ts = x->ts;
        s->any     = 1;
        return x;
    }
    return NULL;
}

/* Открытие курсора: from <= ts <= to; false + errno при ошибке */
static inline bool xh_it_open(const char *path, int64_t from, int64_t to, xhs_t *it)
{
    if (path == NULL)
        path = "/data/radon.csv";

    int64_t lo = INT64_MIN, hi = INT64_MAX;

    if (strcmp(path, "/data/radon.csv") != 0) {
        long long st = 0;
        int64_t end = 0;
        if (!(sscanf(path, "/data/test_%lld.csv", &st) == 1
              && st > 0
              && xh_test_find((int64_t)st, &end))) {
            errno = ENOENT;
            return false;
        }
        lo = (int64_t)st;
        hi = end > 0 ? end : INT64_MAX;
    }

    if (!xh_ready()) {
        errno = ENOMEM;
        return false;
    }

    if (from > lo) lo = from;
    if (to < hi)   hi = to;

    xhs_init(it, lo, hi);
    return true;
}

/* it — xhs_t*; false — строки кончились */
bool xh_it_next(void *it, radon_row_t *out);
