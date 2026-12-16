// хост-тест однопроходного агрегата /api/stats (main/hist_agg.h). Эталон — дословные копии прежних
// циклов v1.14.1 (radon_stats_period_locked, проход «всё время» в radon_stats_json_locked, radon_stats_assess_src_locked,
// radon_stats_test_start_eff_locked), перенесённые с файла на массив строк. Агрегат обязан давать те же числа бит в бит.
// Usage: test_hist_agg; exit code = число провалов.
#include "hist_agg.h"
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct { int64_t ts; float radon; uint32_t w; } row_t;

#define NMAX 13000
static row_t R[NMAX];
static int N = 0;

/* ── эталон: прежние циклы v1.14.1 на массиве ── */
static void ref_period(int64_t now, uint32_t back, radon_period_t *out)
{
    int64_t start_time = now - back;
    double sum = 0.0;   /* rc15: double — эталон тот же цикл, но точная сумма */ uint32_t points = 0, rows = 0; int64_t min_ts = 0, max_ts = 0;
    for (int i = 0; i < N; i++) {
        int64_t ts = R[i].ts;
        if (ts >= start_time && radex_time_valid((time_t)ts)) {
            if (points == 0 || ts < min_ts) min_ts = ts;
            if (points == 0 || ts > max_ts) max_ts = ts;
            sum += (double)R[i].radon * (double)R[i].w;
            points += R[i].w;
            rows++;
        }
    }
    if (points == 0) { out->mean = 0.0f; out->points = 0; out->coverage = 0.0f; out->span_sec = 0; out->valid = false; return; }
    out->mean = (float)(sum / (double)points);
    out->points = points;
    out->span_sec = max_ts - min_ts;
    uint32_t span = (uint32_t)(max_ts - min_ts);
    uint32_t step = rows > 1 ? span / (rows - 1) : 0;
    out->coverage = back ? (float)(span + step) / (float)back : 0.0f;
    if (out->coverage > 1.0f) out->coverage = 1.0f;
    out->valid = points >= 3 && out->coverage >= 0.8;
}

static void ref_all(radon_period_t *out)
{
    double sum = 0.0;   /* rc15: double — эталон тот же цикл, но точная сумма */ uint32_t points = 0; int64_t first_ts = 0, last_ts = 0;
    for (int i = 0; i < N; i++) {
        int64_t ts = R[i].ts;
        if (radex_time_valid((time_t)ts)) {
            if (points == 0 || ts < first_ts) first_ts = ts;
            if (points == 0 || ts > last_ts) last_ts = ts;
            sum += (double)R[i].radon * (double)R[i].w;
            points += R[i].w;
        }
    }
    if (points > 0) { out->mean = (float)(sum / (double)points); out->points = points; out->span_sec = last_ts - first_ts; out->coverage = 1.0f; out->valid = points >= 3; }
    else { out->mean = 0.0f; out->points = 0; out->span_sec = 0; out->coverage = 0.0f; out->valid = false; }
}

typedef struct { double sum; uint32_t points; int64_t first_ts, last_ts; } ref_win_t;

static void ref_assess(int64_t from, int64_t to, ref_win_t *o)
{
    memset(o, 0, sizeof(*o));
    for (int i = 0; i < N; i++) {
        int64_t ts = R[i].ts;
        if (from != 0 && ts < from) continue;
        if (to != 0 && ts > to) continue;
        if (radex_time_valid((time_t)ts)) {
            if (o->points == 0 || ts < o->first_ts) o->first_ts = ts;
            if (o->points == 0 || ts > o->last_ts) o->last_ts = ts;
            o->sum += (double)R[i].radon * (double)R[i].w;
            o->points += R[i].w;
        }
    }
}

static int64_t ref_first(void)
{
    for (int i = 0; i < N; i++) if (radex_time_valid((time_t)R[i].ts)) return R[i].ts;
    return 0;
}

/* ── данные: ГПСЧ, боевой вид истории ── */
static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xFFFFFFu; }

static void fill(int n, int64_t t0)
{
    N = 0;
    int64_t t = t0;
    /* в начале — относительные метки до синхронизации часов */
    for (int i = 0; i < 5 && N < n; i++) { R[N].ts = 600 * (i + 1); R[N].radon = 30.0f + (float)i; R[N].w = 1; N++; }
    while (N < n) {
        t += 600 + (int64_t)(rnd() % 3000);
        uint32_t r = rnd();
        R[N].ts = t;
        R[N].radon = (float)(r % 40000) / 97.0f;   /* дробные значения: порядок сложения во float заметен */
        R[N].w = 1 + (r % 7 == 0 ? (r >> 4) % 5 : 0);  /* часть строк — уплотнённые, вес > 1 */
        if (r % 997 == 0) R[N].ts = 0;              /* битая метка */
        if (r % 1009 == 0) R[N].ts = t - 5000;      /* строка не по порядку */
        N++;
    }
}

static hist_agg_t A;

static void agg(int64_t now, int64_t from, int64_t to)
{
    hist_agg_init(&A, now, from, to);
    for (int i = 0; i < N; i++) hist_agg_row(&A, R[i].ts, R[i].radon, R[i].w);
}

static bool same_period(const radon_period_t *a, const radon_period_t *b)
{
    return a->mean == b->mean && a->points == b->points && a->coverage == b->coverage &&
           a->span_sec == b->span_sec && a->valid == b->valid;
}

static bool same_win(const hist_agg_win_t *x, const ref_win_t *r)
{
    if (x->points != r->points || x->sum != r->sum) return false;
    if (r->points == 0) return true;
    return x->min_ts == r->first_ts && x->max_ts == r->last_ts;
}

static void test_bitwise(void)
{
    const int64_t T0 = 1760000000;   /* 2025 год */
    fill(12000, T0);
    int64_t last = 0;
    for (int i = 0; i < N; i++) if (R[i].ts > last) last = R[i].ts;
    int64_t nows[3] = { last + 60, last + 3 * 24 * 3600, last - 40 * 24 * 3600 };
    for (int k = 0; k < 3; k++) {
        agg(nows[k], 0, 0);
        for (int i = 0; i < 4; i++) {
            radon_period_t got, ref;
            hist_agg_period(&A, i, &got);
            ref_period(nows[k], HIST_AGG_BACK[i], &ref);
            CHECK(same_period(&got, &ref), "период совпадает с прежним проходом бит в бит");
        }
        radon_period_t ga, ra;
        hist_agg_all(&A, &ga); ref_all(&ra);
        CHECK(same_period(&ga, &ra), "«всё время» совпадает с прежним проходом");
        CHECK(ga.points > 12000, "уплотнённые строки учтены весом");
    }
    /* окно замера: без отметки, от отметки, от отметки до конца */
    int64_t from = R[3000].ts > 0 ? R[3000].ts : T0 + 100000, to = R[9000].ts > 0 ? R[9000].ts : last - 100000;
    int64_t wins[3][2] = { {0, 0}, {from, 0}, {from, to} };
    for (int k = 0; k < 3; k++) {
        agg(last + 60, wins[k][0], wins[k][1]);
        ref_win_t r; ref_assess(wins[k][0], wins[k][1], &r);
        CHECK(same_win(&A.w[HA_TEST], &r), "окно замера совпадает с прежней оценкой (сумма, точки, границы)");
    }
    agg(last + 60, from, to);
    ref_win_t open; ref_assess(from, 0, &open);
    CHECK(A.w[HA_TEST].points < open.points, "отметка конца замера отсекает поздние строки");
    CHECK(A.first_ts == ref_first(), "эффективное начало = первая годная метка в порядке файла");
    CHECK(A.first_ts == R[5].ts || R[5].ts == 0, "относительные метки до синхронизации не считаются началом");
}

static void test_bounds(void)
{
    N = 0;
    const int64_t now = 1770000000;
    R[N].ts = now - 24 * 3600;     R[N].radon = 10.0f; R[N].w = 1; N++;   /* ровно на левой границе суток */
    R[N].ts = now - 24 * 3600 - 1; R[N].radon = 99.0f; R[N].w = 1; N++;   /* на секунду раньше */
    R[N].ts = now - 100;           R[N].radon = 20.0f; R[N].w = 2; N++;
    agg(now, now - 24 * 3600, now - 100);
    radon_period_t p; hist_agg_period(&A, HA_D1, &p);
    CHECK(p.points == 3 && p.mean == (10.0f + 40.0f) / 3, "строка на левой границе периода входит, ранее — нет");
    CHECK(A.w[HA_TEST].points == 3, "строки на границах замера (от и до) входят");
    agg(now, now - 24 * 3600, now - 101);
    CHECK(A.w[HA_TEST].points == 1, "строка позже отметки конца не входит");
    N = 0; agg(now, 0, 0);
    hist_agg_period(&A, HA_D7, &p);
    CHECK(p.points == 0 && !p.valid && p.mean == 0.0f, "пустая история: период пуст и недостоверен");
    hist_agg_all(&A, &p);
    CHECK(p.points == 0 && !p.valid && A.first_ts == 0, "пустая история: «всё время» пусто, начала нет");
}

static void test_fresh(void)
{
    hist_agg_key_t c = { 7, 123456, 1760000000, 0, 1770000000 };
    hist_agg_key_t k = c;
    CHECK(hist_agg_fresh(&c, &k), "кэш: тот же файл и та же секунда — годен");
    k.at = c.at + HIST_AGG_MAX_AGE_S - 1;
    CHECK(hist_agg_fresh(&c, &k), "кэш: моложе предельного возраста — годен");
    k.at = c.at + HIST_AGG_MAX_AGE_S;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: достиг предельного возраста — пересчёт");
    k = c; k.at = c.at - 1;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: часы ушли назад — пересчёт");
    k = c; k.gen++;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: сменилось поколение файла — пересчёт");
    k = c; k.size += 31;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: дописана строка (размер) — пересчёт");
    k = c; k.t_from = 0;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: сменилась отметка старта — пересчёт");
    k = c; k.t_to = 1770000000;
    CHECK(!hist_agg_fresh(&c, &k), "кэш: замер завершён — пересчёт");
}

static void snap_file(int64_t from, int nrows, hist_cnt_t *c)
{
    memset(c, 0, sizeof *c);
    int taken = 0;
    for (int i = 0; i < N && taken < nrows; i++) {
        if (radex_time_valid((time_t)R[i].ts) && R[i].ts >= from) {
            hist_cnt_row(c, R[i].ts, R[i].w);
            taken++;
        }
    }
}

static void check_list_counts(const char *src, int64_t from, int snap_rows)
{
    agg(R[N - 1].ts + 60, from, 0);

    uint32_t ref_pts = 0;
    int64_t ref_first = 0, ref_last = 0;
    int cnt = 0;
    for (int i = 0; i < N; i++) {
        if (radex_time_valid((time_t)R[i].ts) && (from == 0 || R[i].ts >= from)) {
            ref_pts += R[i].w;
            if (cnt == 0) {
                ref_first = R[i].ts;
                ref_last = R[i].ts;
            } else {
                if (R[i].ts < ref_first) ref_first = R[i].ts;
                if (R[i].ts > ref_last)  ref_last  = R[i].ts;
            }
            cnt++;
        }
    }

    hist_cnt_t f;
    snap_file(from, snap_rows, &f);
    uint32_t pts, span;
    printf("info: %s: история %u изм за %lld с, снимок файла %u изм за %lld с\n", src, (unsigned)ref_pts,
           (long long)(ref_last - ref_first), (unsigned)f.points, (long long)(f.last_ts - f.first_ts));

    hist_agg_test_counts(&A, true, &f, &pts, &span);
    {
        char m[160];
        snprintf(m, sizeof m, "список замеров (%s): идущий замер — измерений как в истории", src);
        CHECK(pts == ref_pts, m);
        snprintf(m, sizeof m, "список замеров (%s): идущий замер — длительность как в истории", src);
        CHECK(span == (uint32_t)(ref_last - ref_first), m);
        snprintf(m, sizeof m, "список замеров (%s): идущий замер — те же числа, что окно заключения", src);
        CHECK(pts == A.w[HA_TEST].points &&
              span == (uint32_t)(A.w[HA_TEST].max_ts - A.w[HA_TEST].min_ts), m);
    }

    hist_agg_test_counts(&A, false, &f, &pts, &span);
    {
        char m[160];
        snprintf(m, sizeof m, "список замеров (%s): архивный замер — числа своего файла", src);
        CHECK(pts == f.points && span == (uint32_t)(f.last_ts - f.first_ts), m);
    }

    hist_agg_test_counts(NULL, true, &f, &pts, &span);
    {
        char m[160];
        snprintf(m, sizeof m, "список замеров (%s): агрегата нет — числа файла", src);
        CHECK(pts == f.points, m);
    }
}

static void fill_issue3(void)
{
    N = 0;
    for (int i = 0; i < 3; i++) {
        R[N].ts = -1;
        R[N].radon = 80.0f;
        R[N].w = 1;
        N++;
    }
    int64_t ts = 1795274185;
    for (int i = 0; i < 190; i++) {
        R[N].ts = ts;
        R[N].radon = 100.0f + (float)(i % 50);
        R[N].w = 1;
        N++;
        ts += 3500 + (int64_t)(i % 7) * 7;
    }
    for (int i = 0; i < 2; i++) {
        R[N].ts = -1;
        R[N].radon = 90.0f;
        R[N].w = 1;
        N++;
    }
}

static void test_tests_list(void)
{
    fill_issue3();
    check_list_counts("неявный замер", 0, 68);
    check_list_counts("явная отметка", R[3 + 10].ts, 50);

    hist_cnt_t f;
    snap_file(0, 68, &f);
    CHECK(f.points == 68, "список замеров: снимок файла заморожен на 68 измерениях");
    hist_cnt_t c = {0};
    hist_cnt_row(&c, 1795274185, 1); hist_cnt_row(&c, 1795277785, 5);   /* вторая строка — уплотнённая, вес 5 */
    CHECK(c.points == 6 && c.last_ts - c.first_ts == 3600, "список замеров: файл — уплотнённая строка считается весом");
}

static int load_csv(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;

    char line[160];
    N = 0;
    if (fgets(line, sizeof line, fp) == NULL) {
        fclose(fp);
        return N;
    }

    while (N < NMAX && fgets(line, sizeof line, fp) != NULL) {
        long long ts;
        float radon, ra, t, h;
        unsigned w = 1;
        int k = sscanf(line, "%lld,%f,%f,%f,%f,%u", &ts, &radon, &ra, &t, &h, &w);
        if (k >= 2) {
            if (k < 6 || w == 0) w = 1;
            R[N].ts = (int64_t)ts;
            R[N].radon = radon;
            R[N].w = w;
            N++;
        }
    }
    fclose(fp);
    return N;
}

static void test_tests_list_file(const char *path)
{
    if (load_csv(path) < 3) {
        printf("SKIP: боевой вход %s не прочитан\n", path);
        return;
    }
    int snap = N / 3;
    check_list_counts("боевой вход", 0, snap);
}
int main(int argc, char **argv)
{
    test_bitwise();
    test_bounds();
    test_fresh();
    test_tests_list();                               /* issue #3: числа идущего замера в /api/tests */
    if (argc > 1) test_tests_list_file(argv[1]);     /* боевой вход: выгрузка истории (export.csv, 6/8 колонок) */
    printf("test_hist_agg: %d fail(s)\n", fails);
    return fails;
}
