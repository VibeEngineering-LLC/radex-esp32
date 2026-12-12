// (r4): хост-тест сопоставления записей архива с живыми точками истории по ВСЕМ фазам. Живая точка привязана ко
// времени опроса платы, запись архива — к концу цикла прибора: живая метка позже архивной на фазу phi = 0..(период опроса).
// Прежнее окно ±180 с при опросе раз в 600 с не находило пару при phi 181..420 (каждый цикл добавлялся заново: дубль в
// истории и в файле замера), а при 421..599 сопоставляло запись с СОСЕДНИМ циклом. Здесь: перебор phi с шагом 10 с для
// нескольких периодов цикла и опроса, пропуски живых точек (их записи обязаны быть добавлены), однозначность
// сопоставления, сверка файла замера по тем же правилам, журнал (сырая ОА в radon), предел ОА.
#include "radex_archive.h"
#include "hist_merge.h"
#include "hist_space.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

#define T0 1789500000LL
#define NREC 40

static float oa_of(int k) { return 40.0f + (float)k * 1.37f; }

static bool is_gap(int k, const int *gaps, int ng)
{
    for (int i = 0; i < ng; i++) {
        if (gaps[i] == k) return true;
    }
    return false;
}

// Записи архива от НОВЫХ к СТАРЫМ (как читает прибор): pts[0] — k = NREC-1.
static void build_pts(radex_arch_pt_t *pts, int cycle_s)
{
    for (int i = 0; i < NREC; i++) {
        int k = NREC - 1 - i;
        pts[i].t = (uint32_t)(T0 + (int64_t)k * cycle_s);
        pts[i].oa = oa_of(k);
        pts[i].avg = oa_of(k) + 3.0f;
        pts[i].t10 = 215;
        pts[i].rh = 55;
        pts[i].skip = 0;
    }
}

// Строки истории: живая точка каждого цикла k (кроме пропусков) на метке записи + phi.
static int build_live(hist_pt_t *ex, int cycle_s, int phi, const int *gaps, int ng)
{
    int m = 0;
    for (int k = 0; k < NREC; k++) {
        if (is_gap(k, gaps, ng)) continue;
        ex[m].ts = T0 + (int64_t)k * cycle_s + phi;
        ex[m].v = oa_of(k);
        m++;
    }
    return m;
}

static void t_sweep(int cycle_s, int poll_s)
{
    static radex_arch_pt_t pts[NREC];
    static hist_pt_t ex[NREC];
    static uint8_t used[NREC];
    const int gaps[3] = { 7, 20, 33 };
    int bad_phase = 0, tested = 0, first_bad = -1;
    for (int phi = 0; phi <= poll_s; phi += 10) {
        build_pts(pts, cycle_s);
        int m = build_live(ex, cycle_s, phi, gaps, 3);
        int lag = radex_arch_lag_s(pts, NREC, poll_s);
        radex_arch_mark_t mk;
        radex_arch_mark(pts, NREC, 0, T0 + 1000000LL, ex, used, (uint32_t)m, RADEX_ARCH_DEDUP_WINDOW_S, lag, &mk);
        tested++;
        bool ok = mk.novel == 3 && mk.dup_existing == (uint32_t)(NREC - 3);
        for (int i = 0; ok && i < NREC; i++) {
            int k = NREC - 1 - i;
            if (is_gap(k, gaps, 3) != (pts[i].skip == 0)) ok = false;
        }
        if (!ok) {
            bad_phase++;
            if (first_bad < 0) first_bad = phi;
        }
    }
    char msg[480];
    snprintf(msg, sizeof(msg), "все фазы: цикл %d с, опрос %d с, phi 0..%d шаг 10 (%d фаз): 3 пропуска живых точек добавлены, остальные %d — дубли (первая плохая phi %d)",
             cycle_s, poll_s, poll_s, tested, NREC - 3, first_bad);
    CHECK(bad_phase == 0, msg);
}

static void t_sweep_old_window(void)
{
    static radex_arch_pt_t pts[NREC];
    static hist_pt_t ex[NREC];
    static uint8_t used[NREC];
    const int gaps[1] = { -1 };
    int bad_old = 0;
    for (int phi = 0; phi <= 600; phi += 10) {
        build_pts(pts, 600);
        int m = build_live(ex, 600, phi, gaps, 0);
        radex_arch_mark_t mk;
        radex_arch_mark(pts, NREC, 0, T0 + 1000000LL, ex, used, (uint32_t)m, RADEX_ARCH_DEDUP_WINDOW_S, 0, &mk);
        if (mk.novel != 0) bad_old++;
    }
    CHECK(bad_old >= 20, "контроль: без правила по значению (lag = 0, прежнее окно ±180 с) при опросе 600 с ломается 20+ фаз — тест чувствителен");
}

static void t_one_to_one(void)
{
    static radex_arch_pt_t pts[3];
    hist_pt_t ex[1];
    uint8_t used[1];
    radex_arch_mark_t mk;
    // две записи с ОДИНАКОВОЙ ОА и одна живая строка: сопоставляется только одна запись (строка не делится на две)
    for (int i = 0; i < 2; i++) {
        pts[i].t = (uint32_t)(T0 + (int64_t)(1 - i) * 600);
        pts[i].oa = 55.55f;
        pts[i].avg = 60.0f;
        pts[i].t10 = 215;
        pts[i].rh = 55;
        pts[i].skip = 0;
    }
    ex[0].ts = T0 + 300;
    ex[0].v = 55.55f;
    radex_arch_mark(pts, 2, 0, T0 + 1000000LL, ex, used, 1, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
    CHECK(mk.dup_existing == 1 && mk.novel == 1, "однозначность: одна живая строка не гасит две записи с равной ОА (одна дубль, одна новая)");
    // значение живой строки другое — по значению не сопоставляется, запись новая
    pts[0].skip = pts[1].skip = 0;
    ex[0].v = 12.34f;
    radex_arch_mark(pts, 2, 0, T0 + 1000000LL, ex, used, 1, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
    CHECK(mk.dup_existing == 0 && mk.novel == 2, "живая строка с другим значением вне ±180 с записей не гасит");
    // допуск на округление до 2 знаков
    pts[0].skip = pts[1].skip = 0;
    ex[0].v = 55.554f;
    radex_arch_mark(pts, 2, 0, T0 + 1000000LL, ex, used, 1, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
    CHECK(mk.dup_existing == 1, "допуск: 55,554 против 55,55 — то же значение (округление до 2 знаков)");
    pts[0].skip = pts[1].skip = 0;
    ex[0].v = 55.57f;
    radex_arch_mark(pts, 2, 0, T0 + 1000000LL, ex, used, 1, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
    CHECK(mk.dup_existing == 0, "допуск: 55,57 против 55,55 — другое значение");
    // сдвиг дальше lag_s — не сопоставляется
    pts[0].skip = pts[1].skip = 0;
    ex[0].v = 55.55f;
    ex[0].ts = T0 + 600 + 700;
    radex_arch_mark(pts, 2, 0, T0 + 1000000LL, ex, used, 1, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
    CHECK(mk.dup_existing == 0, "сдвиг больше lag_s (700 > 660): живая строка чужого цикла не гасит запись");
}

static void t_lag(void)
{
    static radex_arch_pt_t pts[NREC];
    build_pts(pts, 600);
    CHECK(radex_arch_lag_s(pts, NREC, 600) == 660 && radex_arch_lag_s(pts, NREC, 60) == 660 && radex_arch_lag_s(pts, NREC, 1800) == 1860,
          "lag: max(цикл 600, опрос) + 60 (опрос 600 -> 660, 60 -> 660, 1800 -> 1860)");
    build_pts(pts, 1200);
    CHECK(radex_arch_lag_s(pts, NREC, 600) == 1260, "lag: цикл 1200 с, опрос 600 с -> 1260");
    CHECK(radex_arch_lag_s(pts, 1, 600) == 660 && radex_arch_lag_s(pts, 0, 600) == 660, "lag: записей меньше двух — цикл по умолчанию 600 с");
    build_pts(pts, 40000);
    CHECK(radex_arch_lag_s(pts, NREC, 600) == 7260, "lag: цикл 40000 с ограничен 7200 (+60)");
}

typedef struct {
    uint64_t bytes;
    bool     fail;
} sink_t;

static bool s_write(void *c, const char *d, size_t n) { (void)d; ((sink_t *)c)->bytes += n; return true; }
static bool s_finish(void *c, uint64_t b) { return ((sink_t *)c)->bytes == b; }
static void s_abort(void *c) { (void)c; }
static bool s_replace(void *c) { (void)c; return true; }

static void t_recon_sweep(int cycle_s, int poll_s)
{
    static radex_arch_pt_t pts[NREC];
    static char txt[NREC * 64 + 64];
    static hist_line_t idx[NREC + 4];
    static radon_arch_row_t nw[NREC];
    const int gaps[3] = { 7, 20, 33 };
    int bad_phase = 0, first_bad = -1, tested = 0;
    hist_fs_t ops = { s_write, s_finish, s_abort, s_replace, NULL };
    for (int phi = 0; phi <= poll_s; phi += 10) {
        size_t len = (size_t)snprintf(txt, sizeof(txt), "%s", RADON_CSV_HEADER_TXT);
        for (int k = 0; k < NREC; k++) {
            if (is_gap(k, gaps, 3)) continue;
            len += (size_t)snprintf(txt + len, sizeof(txt) - len, "%lld,%.2f,%.2f,21.5,55,1\n", (long long)(T0 + (int64_t)k * cycle_s + phi),
                                    (double)oa_of(k), (double)(oa_of(k) + 3.0f));
        }
        build_pts(pts, cycle_s);
        int lag = radex_arch_lag_s(pts, NREC, poll_s);
        for (int k = 0; k < NREC; k++) {
            nw[k].ts = T0 + (int64_t)k * cycle_s;
            nw[k].radon = oa_of(k);
            nw[k].radon_avg = oa_of(k) + 3.0f;
            nw[k].temp = 21.5f;
            nw[k].hum = 55.0f;
        }
        sink_t sk = { 0, false };
        hist_stat_t st;
        const hist_recon_t rc = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, lag, NULL };
        int r = hist_merge_commit_ex(txt, len, idx, NREC + 4, nw, NREC, &rc, &ops, &sk, &st);
        tested++;
        bool ok = r == HIST_OK && st.new_rows == 3 && st.skipped == (uint32_t)(NREC - 3);
        if (ok) {
            for (uint32_t i = 0; i < 3; i++) {
                if (!is_gap((int)((nw[i].ts - T0) / cycle_s), gaps, 3)) ok = false;
            }
        }
        if (!ok) {
            bad_phase++;
            if (first_bad < 0) first_bad = phi;
        }
    }
    char msg[480];
    snprintf(msg, sizeof(msg), "файл замера, все фазы: цикл %d с, опрос %d с (%d фаз): из архива в файл идут ровно 3 пропущенные записи, %d — пропущены как имеющиеся (первая плохая phi %d)",
             cycle_s, poll_s, tested, NREC - 3, first_bad);
    CHECK(bad_phase == 0, msg);
}

static void t_recon_old_window(void)
{
    static char txt[NREC * 64 + 64];
    static hist_line_t idx[NREC + 4];
    static radon_arch_row_t nw[NREC];
    hist_fs_t ops = { s_write, s_finish, s_abort, s_replace, NULL };
    int added_all = 0;
    for (int phi = 190; phi <= 410; phi += 10) {
        size_t len = (size_t)snprintf(txt, sizeof(txt), "%s", RADON_CSV_HEADER_TXT);
        for (int k = 0; k < NREC; k++) {
            len += (size_t)snprintf(txt + len, sizeof(txt) - len, "%lld,%.2f,%.2f,21.5,55,1\n", (long long)(T0 + (int64_t)k * 600 + phi),
                                    (double)oa_of(k), (double)(oa_of(k) + 3.0f));
        }
        for (int k = 0; k < NREC; k++) {
            nw[k].ts = T0 + (int64_t)k * 600;
            nw[k].radon = oa_of(k);
            nw[k].radon_avg = oa_of(k) + 3.0f;
            nw[k].temp = 21.5f;
            nw[k].hum = 55.0f;
        }
        sink_t sk = { 0, false };
        hist_stat_t st;
        const hist_recon_t rc = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, 0, NULL };
        hist_merge_commit_ex(txt, len, idx, NREC + 4, nw, NREC, &rc, &ops, &sk, &st);
        if (st.new_rows == NREC) added_all++;
    }
    CHECK(added_all == 23, "контроль: без правила по значению (lag = 0) при phi 190..410 файл замера принимает КАЖДЫЙ цикл заново (все 40 записей, 23 фазы) — дефект воспроизведён");
}

static void t_journal_row(void)
{
    radex_journal_record_t r;
    radon_arch_row_t o;
    memset(&r, 0, sizeof(r));
    r.oa = 79.31f;
    r.unk_f10 = 97.33f;
    r.temp_x10 = 215;
    r.humidity = 55;
    CHECK(radex_arch_journal_row(&r, 1789500000LL, &o) && o.radon == 97.33f && o.radon_avg == 79.31f && o.ts == 1789500000LL && o.hum == 55.0f,
          "журнал: radon = сырая ОА (unk_f10 97,33), radon_avg = скользящее (oa 79,31) — запись №264 с платы");
    r.unk_f10 = NAN;
    CHECK(radex_arch_journal_row(&r, 1, &o) && o.radon == 79.31f, "журнал: сырая не число — radon = oa");
    r.unk_f10 = -5.0f;
    CHECK(radex_arch_journal_row(&r, 1, &o) && o.radon == 79.31f, "журнал: сырая отрицательная — radon = oa");
    r.unk_f10 = 3.0e38f;
    CHECK(radex_arch_journal_row(&r, 1, &o) && o.radon == 79.31f, "журнал: сырая 3e38 — radon = oa");
    r.oa = 3.0e38f;
    CHECK(!radex_arch_journal_row(&r, 1, &o), "журнал: oa 3e38 — запись негодна");
    r.oa = NAN;
    CHECK(!radex_arch_journal_row(&r, 1, &o), "журнал: oa не число — запись негодна");
    r.oa = 79.31f;
    r.temp_x10 = 999;
    r.humidity = 200;
    CHECK(radex_arch_journal_row(&r, 1, &o) && isnan(o.temp) && isnan(o.hum), "журнал: температура и влажность вне диапазона — нет данных");
}

static void t_oa_max(void)
{
    static radex_arch_pt_t p[4];
    radex_arch_mark_t mk;
    for (int i = 0; i < 4; i++) {
        p[i].t = (uint32_t)(T0 + (int64_t)(3 - i) * 600);
        p[i].oa = 50.0f;
        p[i].avg = 50.0f;
        p[i].t10 = 215;
        p[i].rh = 55;
        p[i].skip = 0;
    }
    p[0].oa = 3.0e38f;
    p[1].avg = 1.0e7f;
    p[2].oa = RADEX_ARCH_OA_MAX;
    radex_arch_mark(p, 4, 0, T0 + 1000000LL, NULL, NULL, 0, RADEX_ARCH_DEDUP_WINDOW_S, 0, &mk);
    CHECK(mk.bad_val == 2 && mk.novel == 2 && p[0].skip == 3 && p[1].skip == 3 && p[2].skip == 0,
          "предел ОА: 3e38 и avg 1e7 — негодные, ровно 1e6 — годна");
    char b[96];
    int n = snprintf(b, sizeof(b), RADON_CSV_ROW_FMT, (long long)T0, (double)RADEX_ARCH_OA_MAX, (double)RADEX_ARCH_OA_MAX, 21.5, 55.0, 4294967295u);
    CHECK(n > 0 && n < (int)sizeof(b), "предел ОА: строка с ОА 1e6 и максимальным весом помещается в буфер строки слияния (96 Б)");
    n = snprintf(b, sizeof(b), RADON_CSV_ROW_FMT, 1789650712LL, (double)RADEX_ARCH_OA_MAX, (double)RADEX_ARCH_OA_MAX, -60.0, 100.0, 1u);
    CHECK(n == 45, "худшая строка без колонок rc8 (ОА и среднее 1e6, температура -60,0, влажность 100, вес 1) — 45 байт");
    radon_arch_row_t wr = { 1789650712LL, RADEX_ARCH_OA_MAX, RADEX_ARCH_OA_MAX, -60.0f, 100.0f };
    hist_tail_t wt = { true, -1000, "n" };   // + часы прибора 10 знаков и буква источника
    n = hist_row_fmt(b, sizeof(b), &wr, 1u, &wt);
    CHECK(n == 58 && (size_t)n == HIST_ROW_BYTES_MAX, "худшая НОВАЯ строка rc8 (с dev_time и tsrc) — ровно 58 байт = HIST_ROW_BYTES_MAX");
}

// Два пути сопоставления — radex_arch_mark (по записям истории в памяти, новые -> старые) и hist_merge_commit_ex (по тексту файла
// замера) — обязаны давать ОДИН И ТОТ ЖЕ набор добавленных записей при любых значениях, в том числе равных подряд (прежде порядок
// обхода и пометка «занята» различались: в истории добавлялась запись, а в файле замера — нет). Живой ряд без цикла 0.
static void t_cross(void)
{
    enum { NC = 8 };
    static radex_arch_pt_t pts[NC];
    static hist_pt_t ex[NC];
    static uint8_t used[NC];
    static char txt[NC * 64 + 64];
    static hist_line_t idx[NC + 4];
    static radon_arch_row_t nw[NC];
    hist_fs_t ops = { s_write, s_finish, s_abort, s_replace, NULL };
    const char *names[3] = { "все значения равны", "значения парами", "все разные" };
    int bad[3] = { 0, 0, 0 };
    for (int pat = 0; pat < 3; pat++) {
        for (int phi = 0; phi <= 600; phi += 10) {
            float val[NC];
            for (int k = 0; k < NC; k++) val[k] = pat == 0 ? 55.5f : (pat == 1 ? 50.0f + (float)(k / 2) * 3.0f : 50.0f + (float)k * 1.7f);
            for (int i = 0; i < NC; i++) {
                int k = NC - 1 - i;
                pts[i].t = (uint32_t)(T0 + (int64_t)k * 600);
                pts[i].oa = val[k];
                pts[i].avg = val[k] + 3.0f;
                pts[i].t10 = 215;
                pts[i].rh = 55;
                pts[i].skip = 0;
            }
            int m = 0;
            size_t len = (size_t)snprintf(txt, sizeof(txt), "%s", RADON_CSV_HEADER_TXT);
            for (int k = 1; k < NC; k++) {
                ex[m].ts = T0 + (int64_t)k * 600 + phi;
                ex[m].v = val[k];
                m++;
                len += (size_t)snprintf(txt + len, sizeof(txt) - len, "%lld,%.2f,%.2f,21.5,55,1\n", (long long)ex[m - 1].ts, (double)val[k], (double)(val[k] + 9.0f));
            }
            radex_arch_mark_t mk;
            radex_arch_mark(pts, NC, 0, T0 + 1000000LL, ex, used, (uint32_t)m, RADEX_ARCH_DEDUP_WINDOW_S, 660, &mk);
            for (int k = 0; k < NC; k++) {
                nw[k].ts = T0 + (int64_t)k * 600;
                nw[k].radon = val[k];
                nw[k].radon_avg = val[k] + 3.0f;
                nw[k].temp = 21.5f;
                nw[k].hum = 55.0f;
            }
            sink_t sk = { 0, false };
            hist_stat_t st;
            const hist_recon_t rc = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, 660, NULL };
            hist_merge_commit_ex(txt, len, idx, NC + 4, nw, NC, &rc, &ops, &sk, &st);
            bool same = st.new_rows == mk.novel;
            for (uint32_t j = 0; same && j < st.new_rows; j++) {
                int k = (int)((nw[j].ts - T0) / 600);
                if (pts[NC - 1 - k].skip != 0) same = false;
            }
            for (int i = 0; same && i < NC; i++) {
                int k = NC - 1 - i;
                bool in_recon = false;
                for (uint32_t j = 0; j < st.new_rows; j++) {
                    if (nw[j].ts == T0 + (int64_t)k * 600) in_recon = true;
                }
                if ((pts[i].skip == 0) != in_recon) same = false;
            }
            if (!same) bad[pat]++;
        }
    }
    char msg[200];
    snprintf(msg, sizeof(msg), "оба пути дают одни и те же добавляемые записи на всех фазах: %s (плохих фаз %d), %s (%d), %s (%d)", names[0], bad[0], names[1], bad[1], names[2], bad[2]);
    CHECK(bad[0] == 0 && bad[1] == 0 && bad[2] == 0, msg);
}

static void t_live_dup(void)
{
    int64_t ts = 0;
    float v = 0;
    const char *t1 = "time,radon,radon_avg,temp,hum,n\n1789500000,50.00,55.00,21.5,55,1\n1789500600,61.25,55.00,21.5,55,1\n";
    const char *t3 = "time,radon,radon_avg,temp,hum,n\n";
    const char *t4 = "0,50.00,55.00,21.5,55,1\n";
    const char *t5 = "0,50.00,55.00,21.5,55,1\n1789500600,61.25,55.00,21.5,55,1\n";
    CHECK(hist_tail_last(t1, strlen(t1), true, &ts, &v) && ts == 1789500600LL && v == 61.25f, "хвост файла: последняя целая строка (метка и radon)");
    const char *t2 = "time,radon,radon_avg,temp,hum,n\n1789500000,50.00,55.00,21.5,55,1\n1789500600,4";
    CHECK(hist_tail_last(t2, strlen(t2), true, &ts, &v) && ts == 1789500000LL, "хвост файла: оборванная последняя строка не считается, берётся предыдущая");
    CHECK(!hist_tail_last(t3, strlen(t3), true, &ts, &v), "хвост файла: только заголовок — строки нет");
    CHECK(!hist_tail_last(t4, strlen(t4), false, &ts, &v), "хвост файла: начало строки обрезано окном (файл больше окна) — не доверяем");
    CHECK(hist_tail_last(t5, strlen(t5), false, &ts, &v) && ts == 1789500600LL, "хвост файла: целая последняя строка в окне после обрезанной — берётся");
    CHECK(hist_live_dup(1789500000LL, 55.55f, 1789500250LL, 55.55f) && hist_live_dup(1789500000LL, 55.55f, 1789500000LL, 55.554f) &&
              hist_live_dup(1789500000LL, 55.55f, 1789500000LL + HIST_LIVE_DUP_S, 55.55f),
          "живая точка: то же значение через 250 с, через 0 с и ровно на границе окна — повтор той же записи цикла");
    CHECK(!hist_live_dup(1789500000LL, 55.55f, 1789500600LL, 55.55f) && !hist_live_dup(1789500000LL, 55.55f, 1789500000LL + HIST_LIVE_DUP_S + 1, 55.55f),
          "живая точка: то же значение через 600 с (законный следующий цикл с тем же значением) — не повтор");
    CHECK(!hist_live_dup(1789500000LL, 55.55f, 1789500250LL, 55.57f) && !hist_live_dup(1789500000LL, 55.55f, 1789499000LL, 55.55f),
          "живая точка: другое значение или метка раньше последней строки — не повтор");
}

int main(void)
{
    t_cross();
    t_live_dup();
    t_sweep(600, 600);
    t_sweep(600, 300);
    t_sweep(600, 60);
    t_sweep(600, 10);
    t_sweep(1200, 600);
    t_sweep(3600, 600);
    t_sweep_old_window();
    t_one_to_one();
    t_lag();
    t_recon_sweep(600, 600);
    t_recon_sweep(600, 300);
    t_recon_sweep(1200, 600);
    t_recon_old_window();
    t_journal_row();
    t_oa_max();
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
