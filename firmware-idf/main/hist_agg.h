// однопроходный агрегат истории для /api/stats — чистая логика без ESP-IDF, хост-тест test/host/test_hist_agg.c.
// На v1.14.1 каждый /api/stats читал radon.csv ШЕСТЬ раз: четыре периода (radon_stats_period_locked), «всё время» и оценка
// (radon_stats_assess_src_locked). На эталонной плате (10 904 строки, 20,8 сут работы) ответ шёл 10,6 с — дольше, чем читатели
// ждут мьютекс истории (5 с): /api/stats отвечал 500, и страница оставалась в «—». Здесь каждая строка подаётся один раз во все
// окна; формулы — те же, что в прежних проходах (сумма во float в том же порядке строк, поэтому числа совпадают бит в бит).
// Кэш (hist_agg_fresh): агрегат пересчитывается, только когда сменился файл (поколение, размер), границы замера или агрегату
// не меньше HIST_AGG_MAX_AGE_S секунд (окна периодов отсчитаны от момента подсчёта и за это время сдвигаются не больше чем
// на HIST_AGG_MAX_AGE_S).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include "radon_stats.h"     // radon_period_t
#include "journal_calib.h"   // radex_time_valid

#define HIST_AGG_MAX_AGE_S 300

enum { HA_D1 = 0, HA_D7, HA_D30, HA_D365, HA_ALL, HA_TEST, HA_NWIN };

typedef struct {
    int64_t  from, to;      // строка берётся, если (from == 0 || ts >= from) && (to == 0 || ts <= to)
    double   sum;           // сумма radon * вес (double: float терял разряды на 10^5 строк)
    uint32_t points;        // сумма весов (измерений)
    uint32_t rows;          // строк
    int64_t  min_ts, max_ts;
} hist_agg_win_t;

typedef struct {
    hist_agg_win_t w[HA_NWIN];
    int64_t now;            // момент, от которого отсчитаны окна периодов
    int64_t first_ts;       // первая годная метка в порядке файла (0 — нет): «эффективное начало» замера без отметки
} hist_agg_t;

typedef struct {
    uint32_t gen;           // поколение файла истории (radon_stats_generation)
    int64_t  size;          // размер radon.csv, байт
    int64_t  t_from, t_to;  // границы идущего замера (отметки старта и конца, 0 — нет)
    int64_t  at;            // когда посчитан (с)
} hist_agg_key_t;

static const uint32_t HIST_AGG_BACK[4] = { 24u * 3600u, 7u * 24u * 3600u, 30u * 24u * 3600u, 365u * 24u * 3600u };

static inline void hist_agg_init(hist_agg_t *a, int64_t now, int64_t t_from, int64_t t_to)
{
    memset(a, 0, sizeof(*a));
    a->now = now;
    for (int i = 0; i < 4; i++) a->w[i].from = now - (int64_t)HIST_AGG_BACK[i];
    a->w[HA_TEST].from = t_from;
    a->w[HA_TEST].to = t_to;
}

// Одна строка истории — во все окна. Строки с негодной меткой (относительные, до синхронизации часов) не считаются нигде.
static inline void hist_agg_row(hist_agg_t *a, int64_t ts, float radon, uint32_t w)
{
    if (!radex_time_valid((time_t)ts)) return;
    if (a->first_ts == 0) a->first_ts = ts;
    for (int i = 0; i < HA_NWIN; i++) {
        hist_agg_win_t *x = &a->w[i];
        if (x->from != 0 && ts < x->from) continue;
        if (x->to != 0 && ts > x->to) continue;
        if (x->points == 0 || ts < x->min_ts) x->min_ts = ts;
        if (x->points == 0 || ts > x->max_ts) x->max_ts = ts;
        x->sum += (double)radon * (double)w;
        x->points += w;
        x->rows++;
    }
}

// Период d1..d365 (i = HA_D1..HA_D365): формулы radon_stats_period_locked.
static inline void hist_agg_period(const hist_agg_t *a, int i, radon_period_t *out)
{
    const hist_agg_win_t *x = &a->w[i];
    uint32_t back = HIST_AGG_BACK[i];
    if (x->points == 0) {
        out->mean = 0.0f;
        out->points = 0;
        out->coverage = 0.0f;
        out->span_sec = 0;
        out->valid = false;
        return;
    }
    out->mean = (float)(x->sum / (double)x->points);
    out->points = x->points;
    out->span_sec = (uint32_t)(x->max_ts - x->min_ts);
    uint32_t span = (uint32_t)(x->max_ts - x->min_ts);
    uint32_t step = x->rows > 1 ? span / (x->rows - 1) : 0;
    out->coverage = back ? (float)(span + step) / (float)back : 0.0f;
    if (out->coverage > 1.0f) out->coverage = 1.0f;
    out->valid = x->points >= 3 && out->coverage >= 0.8;
}

// «Всё время»: формулы radon_stats_json_locked — доля покрытия всегда 1.
static inline void hist_agg_all(const hist_agg_t *a, radon_period_t *out)
{
    const hist_agg_win_t *x = &a->w[HA_ALL];
    if (x->points > 0) {
        out->mean = (float)(x->sum / (double)x->points);
        out->points = x->points;
        out->span_sec = (uint32_t)(x->max_ts - x->min_ts);
        out->coverage = 1.0f;
        out->valid = x->points >= 3;
    } else {
        out->mean = 0.0f;
        out->points = 0;
        out->span_sec = 0;
        out->coverage = 0.0f;
        out->valid = false;
    }
}

// Строка списка замеров /api/tests: подсчёт по файлу замера (points — сумма весов, как в агрегате).
typedef struct { uint32_t points; int64_t first_ts, last_ts; } hist_cnt_t;

static inline void hist_cnt_row(hist_cnt_t *c, int64_t ts, uint32_t w)
{
    if (c->points == 0 || ts < c->first_ts) c->first_ts = ts;
    if (c->points == 0 || ts > c->last_ts) c->last_ts = ts;
    c->points += w;
}

// Число измерений и длительность строки списка замеров (issue #3). У ИДУЩЕГО замера — окно HA_TEST агрегата истории, того
// же, по которому считается заключение (/api/stats): файл неявного замера (без отметки старта) — снимок «Сохранить замер»,
// после него точки в файл не дописываются (rs_wr_test_item пишет только при явной отметке), и числа файла застывали.
// Архивные и завершённые замеры (active = false) и случай без агрегата (a = NULL) — по своему файлу.
static inline void hist_agg_test_counts(const hist_agg_t *a, bool active, const hist_cnt_t *file, uint32_t *points,
                                        uint32_t *span)
{
    if (active && a) {
        const hist_agg_win_t *x = &a->w[HA_TEST];
        *points = x->points;
        *span = x->points > 0 ? (uint32_t)(x->max_ts - x->min_ts) : 0;
        return;
    }
    *points = file->points;
    *span = file->points > 0 ? (uint32_t)(file->last_ts - file->first_ts) : 0;
}

// Годен ли посчитанный агрегат (c) для запроса с ключом k.
static inline bool hist_agg_fresh(const hist_agg_key_t *c, const hist_agg_key_t *k)
{
    return c->gen == k->gen && c->size == k->size && c->t_from == k->t_from && c->t_to == k->t_to &&
           k->at >= c->at && k->at - c->at < HIST_AGG_MAX_AGE_S;
}
