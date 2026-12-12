// (r3): хост-тест сверки файла замера (hist_merge_commit_ex, режим сверки). Сценарий с платы 19.09: в файле идущего
// замера 106 пар «сглаженная строка на t (первая сборка) + сырая на t+1 (r2)», а история и файл замера расходятся (в
// архиве есть строки, которых в файле замера нет). Требуется: новые строки сверяются с СОБСТВЕННЫМ содержимым файла
// (±180 с), сглаженные дубли убираются (остаётся сырая), законные соседние точки цикла не задеваются, при любом сбое до
// замены исходный файл цел байт-в-байт, а если менять нечего — файл не трогается вовсе.
#include "hist_merge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct {
    int64_t     ts;
    const char *radon;
    const char *avg;
} rs_t;

static char *build_rows(const rs_t *r, int n, size_t *len)
{
    size_t cap = 64u + (size_t)n * 64u;
    char *b = malloc(cap);
    size_t l = (size_t)snprintf(b, cap, "%s", RADON_CSV_HEADER_TXT);
    for (int i = 0; i < n; i++) {
        l += (size_t)snprintf(b + l, cap - l, "%lld,%s,%s,21.5,55,1\n", (long long)r[i].ts, r[i].radon, r[i].avg);
    }
    *len = l;
    return b;
}

typedef struct {
    char  *orig;
    size_t orig_len;
    char  *nf;
    size_t nf_len, nf_cap;
    bool   have_new, replaced, fail_finish;
    long   fail_write_at, cancel_after;
    long   cancel_calls, write_calls, aborts, finishes, replaces;
} fsim_t;

static void fs_from(fsim_t *f, const rs_t *r, int n)
{
    size_t len = 0;
    char *b = build_rows(r, n, &len);
    memset(f, 0, sizeof(*f));
    f->orig = b;
    f->orig_len = len;
    f->fail_write_at = -1;
    f->cancel_after = -1;
}

static bool f_write(void *c, const char *d, size_t n)
{
    fsim_t *f = c;
    f->write_calls++;
    f->have_new = true;
    bool cut = f->fail_write_at >= 0 && (long)(f->nf_len + n) > f->fail_write_at;
    size_t take = cut ? (size_t)(f->fail_write_at > (long)f->nf_len ? f->fail_write_at - (long)f->nf_len : 0) : n;
    if (f->nf_len + take + 1 > f->nf_cap) {
        f->nf_cap = (f->nf_len + take + 1) * 2;
        f->nf = realloc(f->nf, f->nf_cap);
    }
    memcpy(f->nf + f->nf_len, d, take);
    f->nf_len += take;
    f->nf[f->nf_len] = 0;
    return !cut;
}

static bool f_finish(void *c, uint64_t bytes)
{
    fsim_t *f = c;
    f->finishes++;
    return !f->fail_finish && f->nf_len == bytes;
}

static void f_abort(void *c)
{
    fsim_t *f = c;
    f->aborts++;
    free(f->nf);
    f->nf = NULL;
    f->nf_len = f->nf_cap = 0;
    f->have_new = false;
}

static bool f_replace(void *c)
{
    fsim_t *f = c;
    f->replaces++;
    free(f->orig);
    f->orig = f->nf;
    f->orig_len = f->nf_len;
    f->nf = NULL;
    f->nf_len = f->nf_cap = 0;
    f->have_new = false;
    f->replaced = true;
    return true;
}

static bool f_cancel(void *c)
{
    fsim_t *f = c;
    f->cancel_calls++;
    return f->cancel_after >= 0 && f->cancel_calls >= f->cancel_after;
}

static int do_recon(fsim_t *f, radon_arch_row_t *nw, uint32_t nn, hist_stat_t *st)
{
    uint32_t cap = hist_count_lines(f->orig, f->orig_len);
    hist_line_t *idx = malloc((size_t)cap * sizeof(*idx));
    hist_fs_t ops = { f_write, f_finish, f_abort, f_replace, f_cancel };
    const hist_recon_t rc = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, 0, NULL };
    int r = hist_merge_commit_ex(f->orig, f->orig_len, idx, cap, nw, nn, &rc, &ops, f, st);
    free(idx);
    return r;
}

static int count_smooth(const fsim_t *f)
{
    int n = 0;
    size_t pos = 0;
    bool header = true;
    while (pos < f->orig_len) {
        size_t e = pos;
        while (e < f->orig_len && f->orig[e] != '\n') e++;
        if (header) header = false;
        else if (e > pos && hist_line_smooth(f->orig + pos, e - pos)) n++;
        pos = e + 1;
    }
    return n;
}

static uint32_t count_rows(const fsim_t *f)
{
    hist_an_t an;
    hist_analyze(f->orig, f->orig_len, &an);
    return an.lines;
}

static bool sorted_ok(const fsim_t *f)
{
    hist_an_t an;
    hist_analyze(f->orig, f->orig_len, &an);
    return an.sorted;
}

static bool has(const fsim_t *f, const char *needle)
{
    return strstr(f->orig, needle) != NULL;
}

static void mkrows(radon_arch_row_t *r, const int64_t *ts, int n)
{
    for (int i = 0; i < n; i++) {
        r[i].ts = ts[i];
        r[i].radon = 77.33f;
        r[i].radon_avg = 81.2f;
        r[i].temp = 21.5f;
        r[i].hum = 55.0f;
    }
}

#define T0 1789577734LL

// Файл замера с платы: 200 обычных строк, затем 106 пар «сглаженная t + сырая t+1»; архив содержит все сырые строки плюс
// 8 строк, которых в файле замера нет (история и файл замера разошлись).
enum { BASE = 200, PAIRS = 106, EXTRA = 8, FILE_ROWS = BASE + 2 * PAIRS, CANDS = BASE + EXTRA + PAIRS };

static rs_t *board_file(void)
{
    rs_t *r = malloc(sizeof(*r) * FILE_ROWS);
    int n = 0;
    for (int i = 0; i < BASE; i++, n++) {
        r[n].ts = T0 + 600LL * i;
        r[n].radon = "50.00";
        r[n].avg = "60.00";
    }
    for (int k = 0; k < PAIRS; k++) {
        r[n].ts = T0 + 600LL * (300 + k);
        r[n].radon = "99.54";
        r[n].avg = "99.54";
        n++;
        r[n].ts = T0 + 600LL * (300 + k) + 1;
        r[n].radon = "77.33";
        r[n].avg = "81.20";
        n++;
    }
    return r;
}

static int board_cands(int64_t *ts)
{
    int n = 0;
    for (int i = 0; i < BASE; i++) ts[n++] = T0 + 600LL * i;
    for (int j = 0; j < EXTRA; j++) ts[n++] = T0 + 600LL * (210 + j);
    for (int k = 0; k < PAIRS; k++) ts[n++] = T0 + 600LL * (300 + k) + 1;
    return n;
}

static void t_smooth_fn(void)
{
    CHECK(hist_line_smooth("100,5.00,5.00,21.5,55,1", 23) && hist_line_smooth("100,-1.00,-1.00,x", 17),
          "признак сглаженной строки: radon == radon_avg (в том числе отрицательные)");
    CHECK(!hist_line_smooth("100,5.00,5.10,21.5,55,1", 23) && !hist_line_smooth("100,nan,nan,21.5,55,1", 21) &&
          !hist_line_smooth("100,,,x", 7) && !hist_line_smooth("100", 3) && !hist_line_smooth("100,5.00", 8),
          "признак сглаженной строки: разные значения, nan, пусто, обрыв строки — не сглаженная");
}

static void t_board(void)
{
    rs_t *r = board_file();
    fsim_t f;
    int64_t ts[CANDS];
    radon_arch_row_t nw[CANDS];
    hist_stat_t st;
    fs_from(&f, r, FILE_ROWS);
    int n = board_cands(ts);
    mkrows(nw, ts, n);
    int rc = do_recon(&f, nw, (uint32_t)n, &st);
    CHECK(rc == HIST_OK && f.replaced && st.dropped == PAIRS && st.skipped == BASE + PAIRS && st.new_rows == EXTRA &&
          st.old_rows == BASE + PAIRS,
          "сверка: 106 пар — убрано 106 сглаженных, из архива пропущено 306 (уже в файле), добавлено 8 (в замере их не было)");
    CHECK(count_smooth(&f) == 0 && !has(&f, "99.54") && has(&f, "77.33") && count_rows(&f) == BASE + EXTRA + PAIRS && sorted_ok(&f),
          "сверка: сглаженных 0, значения сырые, 314 строк без задвоений, время не убывает");
    free(f.orig);
    free(r);
}

static void t_file_only(void)
{
    rs_t *r = board_file();
    fsim_t f;
    hist_stat_t st;
    fs_from(&f, r, FILE_ROWS);
    int rc = do_recon(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && f.replaced && st.dropped == PAIRS && st.new_rows == 0 && count_smooth(&f) == 0 &&
          count_rows(&f) == BASE + PAIRS && sorted_ok(&f),
          "ремонт без архива: пары из самого файла (сглаженная + сырая рядом) — сглаженные убраны, строк 306");
    free(f.orig);
    free(r);
}

static void t_untouched(void)
{
    rs_t r[6] = { { 1000, "50.00", "60.00" }, { 1600, "50.00", "60.00" }, { 2200, "44.00", "44.00" },
                  { 2800, "50.00", "60.00" }, { 3400, "50.00", "60.00" }, { 4000, "50.00", "60.00" } };
    fsim_t f;
    hist_stat_t st;
    fs_from(&f, r, 6);
    char *snap = malloc(f.orig_len + 1);
    memcpy(snap, f.orig, f.orig_len + 1);
    size_t len = f.orig_len;
    int rc = do_recon(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && st.unchanged == 1 && st.dropped == 0 && f.write_calls == 0 && f.replaces == 0 && f.finishes == 0 &&
          f.cancel_calls == 0 && f.orig_len == len && memcmp(f.orig, snap, len) == 0,
          "нечего менять: сглаженная строка без пары (соседи в 600 с) остаётся, файл не тронут, fs не вызывался");
    free(f.orig);
    free(snap);
}

static void t_replace(void)
{
    rs_t r[5];
    int64_t ts[5];
    radon_arch_row_t nw[5];
    for (int i = 0; i < 5; i++) {
        r[i].ts = 1789580000LL + 600LL * i;
        r[i].radon = "99.54";
        r[i].avg = "99.54";
        ts[i] = r[i].ts + 1;
    }
    fsim_t f;
    hist_stat_t st;
    fs_from(&f, r, 5);
    mkrows(nw, ts, 5);
    int rc = do_recon(&f, nw, 5, &st);
    CHECK(rc == HIST_OK && f.replaced && st.dropped == 5 && st.new_rows == 5 && st.skipped == 0 && count_smooth(&f) == 0 &&
          !has(&f, "99.54") && count_rows(&f) == 5 && sorted_ok(&f),
          "замена: в файле только сглаженные, в архиве сырые на t+1 — все 5 сглаженных заменены сырыми");
    free(f.orig);
}

static void t_dedup_own(void)
{
    rs_t r[3] = { { 1000, "50.00", "60.00" }, { 1600, "50.00", "60.00" }, { 2200, "50.00", "60.00" } };
    int64_t ts[4] = { 1180, 1781, 2380, 2381 };
    radon_arch_row_t nw[4];
    fsim_t f;
    hist_stat_t st;
    fs_from(&f, r, 3);
    mkrows(nw, ts, 4);
    int rc = do_recon(&f, nw, 4, &st);
    CHECK(rc == HIST_OK && st.new_rows == 2 && st.skipped == 2 && has(&f, "\n1781,77.33") && has(&f, "\n2381,77.33") &&
          !has(&f, "\n1180,") && !has(&f, "\n2380,") && count_rows(&f) == 5 && sorted_ok(&f),
          "сверка с собственным содержимым: ровно 180 с — дубль, 181 с — новая");
    free(f.orig);
    rs_t r2[1] = { { 1000, "50.00", "60.00" } };
    int64_t ts2[2] = { 5000, 5100 };
    radon_arch_row_t nw2[2];
    fs_from(&f, r2, 1);
    mkrows(nw2, ts2, 2);
    rc = do_recon(&f, nw2, 2, &st);
    CHECK(rc == HIST_OK && st.new_rows == 1 && st.skipped == 1 && has(&f, "\n5100,") && !has(&f, "\n5000,"),
          "сверка: две новые строки ближе 180 с друг к другу — остаётся более новая (как в radex_arch_mark: обход от новых к старым)");
    free(f.orig);
}

static void t_pair_boundary(void)
{
    rs_t r[4] = { { 1000, "50.00", "60.00" }, { 1030, "70.00", "70.00" }, { 2000, "50.00", "60.00" }, { 2031, "71.00", "71.00" } };
    fsim_t f;
    hist_stat_t st;
    fs_from(&f, r, 4);
    int rc = do_recon(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && st.dropped == 1 && !has(&f, "\n1030,") && has(&f, "\n2031,71.00") && count_rows(&f) == 3,
          "граница пары: сглаженная в 30 с от сырой убирается, в 31 с — остаётся (законные соседи не задеваются)");
    free(f.orig);
}

static void t_junk(void)
{
    const char *txt = "time,radon,radon_avg,temp,hum,n\n100,50.00,60.00,21.5,55,1\nabc def\n-50,1.00,1.00,21.5,55,1\n"
                      "700,50.00,60.00,21.5,55,1\n720,9.00,9.00,21.5,55,1\n";
    fsim_t f;
    hist_stat_t st;
    memset(&f, 0, sizeof(f));
    f.orig_len = strlen(txt);
    f.orig = malloc(f.orig_len + 1);
    memcpy(f.orig, txt, f.orig_len + 1);
    f.fail_write_at = -1;
    f.cancel_after = -1;
    int rc = do_recon(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && st.dropped == 1 && has(&f, "abc def") && has(&f, "\n-50,1.00,1.00") && !has(&f, "\n720,") && count_rows(&f) == 4,
          "мусорные строки и строки с отрицательной меткой в сверке не участвуют и сохраняются");
    free(f.orig);
}

static void t_failures(void)
{
    rs_t *r = board_file();
    fsim_t f;
    hist_stat_t st;
    int64_t ts[CANDS];
    radon_arch_row_t nw[CANDS];
    fs_from(&f, r, FILE_ROWS);
    char *snap = malloc(f.orig_len + 1);
    memcpy(snap, f.orig, f.orig_len + 1);
    size_t len = f.orig_len;
    int n = board_cands(ts);
    mkrows(nw, ts, n);
    f.fail_write_at = 3000;
    int rc = do_recon(&f, nw, (uint32_t)n, &st);
    CHECK(rc == HIST_ERR_WRITE && !f.replaced && f.replaces == 0 && f.aborts == 1 && f.orig_len == len && memcmp(f.orig, snap, len) == 0,
          "сбой сверки: ошибка записи на середине — код WRITE, замены не было, файл замера цел байт-в-байт");
    f.fail_write_at = -1;
    f.fail_finish = true;
    mkrows(nw, ts, n);
    rc = do_recon(&f, nw, (uint32_t)n, &st);
    CHECK(rc == HIST_ERR_FINISH && f.replaces == 0 && memcmp(f.orig, snap, len) == 0,
          "сбой сверки: размер нового файла не сошёлся — код FINISH, файл замера цел");
    f.fail_finish = false;
    f.cancel_after = 1;
    f.cancel_calls = 0;
    mkrows(nw, ts, n);
    rc = do_recon(&f, nw, (uint32_t)n, &st);
    CHECK(rc == HIST_ERR_CANCEL && f.replaces == 0 && memcmp(f.orig, snap, len) == 0,
          "сбой сверки: отмена — код CANCEL, файл замера цел");
    f.cancel_after = -1;
    mkrows(nw, ts, n);
    rc = do_recon(&f, nw, (uint32_t)n, &st);
    CHECK(rc == HIST_OK && f.replaced && count_smooth(&f) == 0, "после сбоев тот же ремонт проходит и даёт результат");
    free(f.orig);
    free(snap);
    free(r);
}

int main(void)
{
    t_smooth_fn();
    t_board();
    t_file_only();
    t_untouched();
    t_replace();
    t_dedup_own();
    t_pair_boundary();
    t_junk();
    t_failures();
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
