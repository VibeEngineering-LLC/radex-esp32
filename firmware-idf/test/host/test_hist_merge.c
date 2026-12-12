// (r2): хост-тест слияния истории по времени (hist_merge.c), политики места (hist_space.h) и хвоста файла.
// Файловая система — в памяти (fsim_t), с внедрением сбоев: ошибка записи посреди слияния, несошедшийся размер нового
// файла, отказ замены, отмена. Инвариант: файл истории после загрузки архива НЕУБЫВАЕТ по времени, ни одна строка не
// потеряна и не задвоена; при любом сбое до замены исходный файл байт-в-байт цел.
#include "hist_merge.h"
#include "hist_space.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static uint32_t rs = 12345u;
static uint32_t rnd(void) { rs = rs * 1664525u + 1013904223u; return rs >> 8; }

static char *build(const int64_t *ts, int n, size_t *len)
{
    size_t cap = 64u + (size_t)n * 48u;
    char *b = malloc(cap);
    size_t l = (size_t)snprintf(b, cap, "%s", RADON_CSV_HEADER_TXT);
    for (int i = 0; i < n; i++) {
        l += (size_t)snprintf(b + l, cap - l, RADON_CSV_ROW_FMT, (long long)ts[i], 1.0, 1.0, 21.5, 55.0, 1u);
    }
    *len = l;
    return b;
}

static void seq(int64_t *a, int n, int64_t start, int64_t step)
{
    for (int i = 0; i < n; i++) a[i] = start + (int64_t)i * step;
}

static void mkrows(radon_arch_row_t *r, const int64_t *ts, int n)
{
    for (int i = 0; i < n; i++) {
        r[i].ts = ts[i];
        r[i].radon = 2.0f;
        r[i].radon_avg = 2.0f;
        r[i].temp = 21.5f;
        r[i].hum = 55.0f;
    }
}

typedef struct {
    char  *orig;
    size_t orig_len;
    char  *nf;
    size_t nf_len, nf_cap;
    bool   have_new, replaced, fail_finish, fail_replace;
    long   fail_write_at, cancel_after;
    long   cancel_calls, write_calls, aborts, finishes, replaces;
} fsim_t;

static void fs_init(fsim_t *f, char *orig, size_t len)
{
    memset(f, 0, sizeof(*f));
    f->orig = orig;
    f->orig_len = len;
    f->fail_write_at = -1;
    f->cancel_after = -1;
}

// Аргументы fs_init(&f, build(..., &len), len) вычислялись бы в неопределённом порядке — файл строится отдельно.
static void fs_build(fsim_t *f, const int64_t *ts, int n)
{
    size_t len = 0;
    char *b = build(ts, n, &len);
    fs_init(f, b, len);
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
    f->nf[f->nf_len] = 0;   // результат читается и как строка (strstr)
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
    if (f->fail_replace) return false;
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

static int do_merge(fsim_t *f, const radon_arch_row_t *nw, uint32_t nn, hist_stat_t *st)
{
    uint32_t cap = hist_count_lines(f->orig, f->orig_len);
    hist_line_t *idx = malloc((size_t)cap * sizeof(*idx));
    hist_fs_t ops = { f_write, f_finish, f_abort, f_replace, f_cancel };
    int rc = hist_merge_commit(f->orig, f->orig_len, idx, cap, nw, nn, &ops, f, st);
    free(idx);
    return rc;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

// Метки строк данных результата (после заголовка), по порядку.
static int out_ts(const char *txt, size_t len, int64_t *out, int cap)
{
    int n = 0;
    size_t pos = 0;
    bool header = true;
    while (pos < len) {
        size_t e = pos;
        while (e < len && txt[e] != '\n') e++;
        if (header) {
            header = false;
        } else if (e > pos && n < cap) {
            int64_t t = 0;
            if (hist_line_ts(txt + pos, e - pos, &t)) out[n++] = t;
        }
        pos = e + 1;
    }
    return n;
}

// Результат = ровно строки исходного файла и новые, отсортированные по времени; ничего не потеряно и не задвоено.
static bool result_is(const fsim_t *f, const int64_t *old_ts, int n_old, const int64_t *new_ts, int n_new)
{
    int total = n_old + n_new;
    int64_t *want = malloc((size_t)(total + 1) * sizeof(*want));
    int64_t *got = malloc((size_t)(total + 1) * sizeof(*got));
    memcpy(want, old_ts, (size_t)n_old * sizeof(*want));
    memcpy(want + n_old, new_ts, (size_t)n_new * sizeof(*want));
    qsort(want, (size_t)total, sizeof(*want), cmp_i64);
    int n = out_ts(f->orig, f->orig_len, got, total + 1);
    hist_an_t an;
    hist_analyze(f->orig, f->orig_len, &an);
    bool ok = n == total && an.sorted && an.lines == (uint32_t)total && memcmp(want, got, (size_t)total * sizeof(*want)) == 0;
    free(want);
    free(got);
    return ok;
}

static void t_positions(void)
{
    enum { N = 10, M = 10 };
    int64_t old_ts[N], new_ts[M];
    radon_arch_row_t nw[M];
    hist_stat_t st;
    fsim_t f;
    // архив старше всей истории
    seq(old_ts, N, 1000, 10);
    seq(new_ts, M, 100, 10);
    mkrows(nw, new_ts, M);
    fs_build(&f, old_ts, N);
    int rc = do_merge(&f, nw, M, &st);
    CHECK(rc == HIST_OK && f.replaced && result_is(&f, old_ts, N, new_ts, M) && st.old_rows == N && st.new_rows == M,
          "слияние: архив СТАРШЕ всей истории — новые строки встали перед старыми, файл упорядочен, ничего не потеряно");
    free(f.orig);
    // архив новее всей истории
    seq(new_ts, M, 5000, 10);
    mkrows(nw, new_ts, M);
    fs_build(&f, old_ts, N);
    rc = do_merge(&f, nw, M, &st);
    CHECK(rc == HIST_OK && result_is(&f, old_ts, N, new_ts, M), "слияние: архив НОВЕЕ истории — строки в конце, файл упорядочен");
    free(f.orig);
    // архив попадает в середину истории
    int64_t mid_old[20];
    seq(mid_old, 10, 100, 10);
    seq(mid_old + 10, 10, 1000, 10);
    seq(new_ts, M, 500, 10);
    mkrows(nw, new_ts, M);
    fs_build(&f, mid_old, 20);
    rc = do_merge(&f, nw, M, &st);
    CHECK(rc == HIST_OK && result_is(&f, mid_old, 20, new_ts, M), "слияние: архив в СЕРЕДИНЕ истории — вставлен между двумя её частями");
    free(f.orig);
    // чересполосица: история чётные, архив нечётные
    seq(old_ts, N, 1000, 20);
    seq(new_ts, M, 1010, 20);
    mkrows(nw, new_ts, M);
    fs_build(&f, old_ts, N);
    rc = do_merge(&f, nw, M, &st);
    CHECK(rc == HIST_OK && result_is(&f, old_ts, N, new_ts, M), "слияние: чересполосица (история и архив по очереди) — метки чередуются по времени");
    free(f.orig);
}

static void t_overlap(void)
{
    int64_t old_ts[5] = { 1000, 1010, 1020, 1030, 1040 };
    int64_t new_ts[3] = { 1010, 1020, 1020 };
    radon_arch_row_t nw[3];
    hist_stat_t st;
    fsim_t f;
    mkrows(nw, new_ts, 3);
    fs_build(&f, old_ts, 5);
    int rc = do_merge(&f, nw, 3, &st);
    CHECK(rc == HIST_OK && result_is(&f, old_ts, 5, new_ts, 3), "слияние: равные метки не теряются и не склеиваются (8 строк из 5 + 3)");
    const char *o = strstr(f.orig, "1010,1.00"), *n = strstr(f.orig, "1010,2.00");
    CHECK(o && n && o < n, "слияние: при равных метках старая строка идёт раньше новой");
    free(f.orig);
}

static void t_repair(void)
{
    // как на плате 19.09: 451 строка по возрастанию, затем 110 более старых в конце файла
    enum { A = 451, B = 110 };
    int64_t ts[A + B];
    seq(ts, A, 1789804659LL - (A - 1) * 600LL, 600);
    seq(ts + A, B, 1789574720LL - (B - 1) * 600LL, 600);
    size_t len;
    hist_an_t an;
    fsim_t f;
    hist_stat_t st;
    char *txt = build(ts, A + B, &len);
    hist_analyze(txt, len, &an);
    CHECK(!an.sorted && an.first_inv == A + 1 && an.lines == A + B && an.max_ts == 1789804659LL,
          "анализ: нарушение порядка на плате найдено — обратный шаг на строке 452, строк 561");
    fs_init(&f, txt, len);
    int rc = do_merge(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && f.replaced && st.new_rows == 0 && st.old_rows == A + B && result_is(&f, ts, A + B, NULL, 0),
          "починка: уже нарушенный файл (561 строка) упорядочен слиянием БЕЗ новых записей, строк по-прежнему 561");
    free(f.orig);
    // упорядоченный файл при повторном слиянии не меняется по содержимому
    int64_t s2[6] = { 10, 20, 30, 40, 50, 60 };
    char *t2 = build(s2, 6, &len);
    char *copy = malloc(len + 1);
    memcpy(copy, t2, len + 1);
    fs_init(&f, t2, len);
    rc = do_merge(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && f.orig_len == len && memcmp(f.orig, copy, len) == 0, "починка: упорядоченный файл слиянием не меняется ни на байт");
    free(f.orig);
    free(copy);
}

static void t_junk(void)
{
    const char *txt = "time,radon,radon_avg,temp,hum,n\n100,1.00,1.00,21.5,55,1\nabc def\n-50,1.00,1.00,21.5,55,1\n\n"
                      "300,1.00,1.00,21.5,55,1\n200,1.00,1.00,21.5,55,1\n";
    fsim_t f;
    hist_stat_t st;
    size_t len = strlen(txt);
    char *b = malloc(len + 1);
    memcpy(b, txt, len + 1);
    fs_init(&f, b, len);
    int rc = do_merge(&f, NULL, 0, &st);
    const char *want = "time,radon,radon_avg,temp,hum,n\n100,1.00,1.00,21.5,55,1\nabc def\n-50,1.00,1.00,21.5,55,1\n"
                       "200,1.00,1.00,21.5,55,1\n300,1.00,1.00,21.5,55,1\n";
    CHECK(rc == HIST_OK && f.orig_len == strlen(want) && memcmp(f.orig, want, f.orig_len) == 0,
          "мусор: строки без метки и отрицательные метки остаются рядом с предыдущей, пустая строка отброшена, остальное упорядочено");
    free(f.orig);
    int64_t v = 0;
    CHECK(hist_line_ts("123,4.5", 7, &v) && v == 123 && hist_line_ts("-5,x", 4, &v) && v == -5, "метка строки: положительная и отрицательная");
    CHECK(!hist_line_ts("abc", 3, &v) && !hist_line_ts("123", 3, &v) && !hist_line_ts("", 0, &v) && !hist_line_ts(",1", 2, &v) &&
          !hist_line_ts("12345678901234567890,x", 22, &v), "метка строки: не число, нет запятой, пусто, 20 цифр — строка без метки");
}

static void t_random(void)
{
    enum { A = 5000, B = 3000 };
    static int64_t old_ts[A], new_ts[B];
    static radon_arch_row_t nw[B];
    for (int i = 0; i < A; i++) old_ts[i] = 1000000000LL + (int64_t)(rnd() % 100000u);   // файл целиком не по порядку
    for (int i = 0; i < B; i++) new_ts[i] = 1000000000LL + (int64_t)(rnd() % 100000u);
    qsort(new_ts, B, sizeof(*new_ts), cmp_i64);
    mkrows(nw, new_ts, B);
    fsim_t f;
    hist_stat_t st;
    fs_build(&f, old_ts, A);
    int rc = do_merge(&f, nw, B, &st);
    CHECK(rc == HIST_OK && st.old_rows == A && st.new_rows == B && result_is(&f, old_ts, A, new_ts, B),
          "случайный набор: 5000 строк файла вразнобой + 3000 новых = 8000 строк по возрастанию, множество меток совпало с эталоном");
    free(f.orig);
}

static void t_failures(void)
{
    enum { N = 2000 };
    static int64_t old_ts[N], new_ts[20];
    radon_arch_row_t nw[20];
    hist_stat_t st;
    fsim_t f;
    size_t len;
    seq(old_ts, N, 5000, 10);
    seq(new_ts, 20, 100, 10);
    mkrows(nw, new_ts, 20);
    char *orig = build(old_ts, N, &len);
    char *snap = malloc(len + 1);
    memcpy(snap, orig, len + 1);
    // ошибка записи посреди слияния
    fs_init(&f, orig, len);
    f.fail_write_at = 3000;
    int rc = do_merge(&f, nw, 20, &st);
    CHECK(rc == HIST_ERR_WRITE && !f.replaced && f.replaces == 0 && f.aborts == 1 && !f.have_new && f.orig_len == len && memcmp(f.orig, snap, len) == 0,
          "сбой: ошибка записи посреди слияния — код WRITE, замены не было, временный файл удалён, исходный цел байт-в-байт");
    // размер нового файла не сошёлся
    fs_init(&f, f.orig, len);
    f.fail_finish = true;
    rc = do_merge(&f, nw, 20, &st);
    CHECK(rc == HIST_ERR_FINISH && !f.replaced && f.replaces == 0 && f.aborts == 1 && memcmp(f.orig, snap, len) == 0,
          "сбой: размер нового файла не сошёлся — код FINISH, замены не было, исходный цел");
    // отказ замены: исходный не тронут (в модели), новый файл оставлен для восстановления при старте
    fs_init(&f, f.orig, len);
    f.fail_replace = true;
    rc = do_merge(&f, nw, 20, &st);
    CHECK(rc == HIST_ERR_REPLACE && !f.replaced && f.have_new && f.aborts == 0 && memcmp(f.orig, snap, len) == 0,
          "сбой: отказ замены — код REPLACE, новый файл оставлен для восстановления при старте");
    f_abort(&f);
    // отмена (проверяется раз в 256 строк)
    fs_init(&f, f.orig, len);
    f.cancel_after = 3;
    rc = do_merge(&f, nw, 20, &st);
    CHECK(rc == HIST_ERR_CANCEL && !f.replaced && f.replaces == 0 && f.aborts == 1 && memcmp(f.orig, snap, len) == 0,
          "сбой: отмена посреди слияния — код CANCEL, замены не было, исходный цел");
    // новые строки не по порядку — отказ до записи
    radon_arch_row_t bad[2] = { { 500, 1, 1, 1, 1 }, { 400, 1, 1, 1, 1 } };
    fs_init(&f, f.orig, len);
    rc = do_merge(&f, bad, 2, &st);
    CHECK(rc == HIST_ERR_ORDER && f.write_calls == 0 && f.replaces == 0, "сбой: новые строки не по возрастанию — код ORDER, ничего не записано");
    // индекс строк мал
    hist_line_t small[4];
    hist_fs_t ops = { f_write, f_finish, f_abort, f_replace, f_cancel };
    fs_init(&f, f.orig, len);
    rc = hist_merge_commit(f.orig, f.orig_len, small, 4, nw, 20, &ops, &f, &st);
    CHECK(rc == HIST_ERR_MEM && f.write_calls == 0, "сбой: индекс строк не влезает — код MEM, ничего не записано");
    free(f.orig);
    free(snap);
}

static void t_empty(void)
{
    int64_t new_ts[3] = { 30, 10, 20 };
    qsort(new_ts, 3, sizeof(*new_ts), cmp_i64);
    radon_arch_row_t nw[3];
    mkrows(nw, new_ts, 3);
    fsim_t f;
    hist_stat_t st;
    char *e = malloc(1);
    e[0] = 0;
    fs_init(&f, e, 0);
    int rc = do_merge(&f, nw, 3, &st);
    CHECK(rc == HIST_OK && result_is(&f, NULL, 0, new_ts, 3) && strncmp(f.orig, RADON_CSV_HEADER_TXT, strlen(RADON_CSV_HEADER_TXT)) == 0,
          "пустой файл: создаётся с заголовком и тремя строками по возрастанию");
    free(f.orig);
    e = malloc(1);
    e[0] = 0;
    fs_init(&f, e, 0);
    rc = do_merge(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && f.orig_len == strlen(RADON_CSV_HEADER_TXT), "пустой файл без новых строк: только заголовок");
    free(f.orig);
}

static void t_tail(void)
{
    const char *a = "1,1\n2,2\n";
    const char *b = "1,1\n2,2\n3,3.";
    CHECK(hist_tail_cut(a, strlen(a)) == strlen(a) && hist_tail_cut("", 0) == 0, "хвост: файл кончается на перевод строки или пуст — не трогать");
    CHECK(hist_tail_cut(b, strlen(b)) == 8, "хвост: оборванная строка «3,3.» отсекается, остаётся 8 байт (две целые строки)");
    CHECK(hist_tail_cut("abc", 3) == (size_t)-1, "хвост: в окне нет перевода строки — сколько отсекать неизвестно, файл не трогать");
    CHECK(hist_tail_cut("x\n", 2) == 2 && hist_tail_cut("\n", 1) == 1 && hist_tail_cut("xy\nz", 4) == 3, "хвост: краевые случаи");
}

static void t_policy(void)
{
    const size_t total = 1920150;
    // P2-1: раздел занят чужими файлами, а история мала — не прореживать (прежний код стирал её вдвое при каждой точке)
    size_t H = 100000, X = 1700000;
    int halvings = 0;
    for (int i = 0; i < 5000; i++) {
        if (hist_thin_decision(H, total, H + X) == 1) {
            H /= 2;
            halvings++;
        }
        if (H + X + 36 <= total) H += 36;
    }
    CHECK(halvings == 0 && H > 100000, "прореживание: история 100 КБ при занятом чужими файлами разделе НЕ прореживается (0 раз за 5000 точек)");
    CHECK(hist_thin_decision(200000, total, 1900000) == 0 && hist_thin_decision(300000, total, 1900000) != 0,
          "прореживание: порог по размеру самой истории (256 КБ)");
    CHECK(hist_thin_decision(900000, total, 1900000) == -1 && hist_thin_decision(900000, total, 1400150) == 1,
          "прореживание: большая история и мало места — пропуск (-1); места хватает на временный файл — прореживаем (1)");
    // P2-4: ёмкость с учётом дублирования строк в файл идущего замера
    uint32_t c1 = hist_capacity_rows(8700, total, 8700), c2 = hist_capacity_rows_m(8700, total, 8700, 2);
    printf("   ёмкость дописывания при пустой истории: %u строк, с дублированием в замер: %u\n", (unsigned)c1, (unsigned)c2);
    CHECK(c2 < c1 && c2 * 5u <= c1 * 3u + 5u && c2 > 0, "ёмкость: с дублированием в файл замера — 3/5 от обычной");
    bool ok = true;
    for (size_t f0 = 0; f0 <= 1900000 && ok; f0 += 10000) {
        uint32_t c = hist_capacity_rows_m(f0, total, f0, 2);
        size_t nf = f0 + (size_t)c * HIST_ROW_BYTES_MAX, used = f0 + 2u * (size_t)c * HIST_ROW_BYTES_MAX;
        if (c > 0 && hist_thin_decision(nf, total, used) != 0) ok = false;
    }
    CHECK(ok, "инвариант: после записи cap строк в историю И в файл замера прореживание не срабатывает (перебор 0..1,9 МБ)");
    // слияние: временный файл целиком рядом со старым
    CHECK(hist_merge_cap_rows(1900000, 0, total, 1900000) == -1 && hist_merge_cap_rows(8700, 0, 0, 0) == -1,
          "слияние: история почти с раздел или место неизвестно — не помещается даже упорядочивание (-1)");
    CHECK(hist_merge_cap_rows(8700, 0, total, 8700) == 31676 && hist_merge_cap_rows(8700, 5000, total, 13700) == 15826,
          "слияние: ёмкость 31676 строк (rc8: строка до 58 Б); с файлом замера (5000 Б) — 15826 (две записи одних и тех же строк)");
    ok = true;
    for (size_t f0 = 0; f0 <= 1900000 && ok; f0 += 20000) {
        int32_t c = hist_merge_cap_rows(f0, 0, total, f0);
        if ((c < 0) != !hist_merge_fits(f0, 0, total, f0)) ok = false;
        if (c >= 0 && (!hist_merge_fits(f0, (uint32_t)c, total, f0) || (c < 65536 && hist_merge_fits(f0, (uint32_t)c + 1u, total, f0)))) ok = false;
    }
    CHECK(hist_capacity_rows_m(600000, total, total - 800000, 2) == 2318 && hist_merge_cap_rows(0, 600000, total, total - 800000) == 1159 &&
          hist_append_cap_rows(600000, 600000, total, total - 800000) == 1159,
          "ёмкость дописывания учитывает файл замера: по истории 2318, по слиянию замера 1159 (случай проверяющего) — берётся меньшее");
    CHECK(hist_append_cap_rows(600000, 0, total, total - 800000) == hist_capacity_rows(600000, total, total - 800000),
          "ёмкость дописывания без файла замера — прежняя формула");
    CHECK(ok, "слияние: ёмкость точна — cap строк помещаются, cap+1 нет, -1 ровно когда не влезает и 0 строк (перебор 0..1,9 МБ)");
}

// оборванная последняя строка файла (ошибка записи, обрыв питания) слиянием не узаконивается: «1789500600,4» без перевода
// строки прежде оставалась строкой с радоном 4 навсегда.
static void t_torn(void)
{
    const char *txt = "time,radon,radon_avg,temp,hum,n\n1789500000,50.00,55.00,21.5,55,1\n1789500600,4";
    radon_arch_row_t nw[1] = { { 1789501200LL, 61.0f, 60.0f, 21.5f, 55.0f } };
    fsim_t f;
    hist_stat_t st;
    size_t len = strlen(txt);
    fs_init(&f, malloc(len + 1), len);
    memcpy(f.orig, txt, len + 1);
    int rc = do_merge(&f, nw, 1, &st);
    CHECK(rc == HIST_OK && st.torn == 1 && f.replaced && strstr(f.orig, "1789500600") == NULL && strstr(f.orig, "1789501200,61.00") != NULL &&
              f.orig_len > 0 && f.orig[f.orig_len - 1] == '\n',
          "оборванный хвост: строка «1789500600,4» без перевода строки в результат не попала, новая строка добавлена, файл кончается переводом строки");
    free(f.orig);
    fs_init(&f, malloc(len + 1), len);
    memcpy(f.orig, txt, len + 1);
    rc = do_merge(&f, NULL, 0, &st);
    CHECK(rc == HIST_OK && st.torn == 1 && f.replaced && strstr(f.orig, "1789500600") == NULL && strstr(f.orig, "1789500000,50.00") != NULL,
          "оборванный хвост: даже без новых строк файл переписывается (обрывок убран), целая строка цела");
    free(f.orig);
}

// : новые строки слияния — с колонками часов прибора и источника (архив: tsrc «a»), прежние строки не меняются
static void t_tail8(void)
{
    int64_t old_ts[3] = { 1789000000, 1789000600, 1789001200 };
    int64_t new_ts[2] = { 1789000300, 1789000900 };
    radon_arch_row_t nw[2];
    hist_stat_t st;
    fsim_t f;
    mkrows(nw, new_ts, 2);
    fs_build(&f, old_ts, 3);
    uint32_t cap = hist_count_lines(f.orig, f.orig_len);
    hist_line_t *idx = malloc((size_t)cap * sizeof(*idx));
    hist_fs_t ops = { f_write, f_finish, f_abort, f_replace, f_cancel };
    const hist_tail_t tl = { true, 120, "a" };
    int rc = hist_merge_commit_tail(f.orig, f.orig_len, idx, cap, nw, 2, NULL, &ops, &f, &st, &tl);
    free(idx);
    CHECK(rc == HIST_OK && strstr(f.orig, "1789000300,2.00,2.00,21.5,55,1,1789000180,a\n") &&
          strstr(f.orig, "1789000900,2.00,2.00,21.5,55,1,1789000780,a\n") && strstr(f.orig, "1789000600,1.00,1.00,21.5,55,1\n"),
          "хвост rc8: новые строки — dev_time = time - skew и tsrc a, прежние строки байт в байт");
    free(f.orig);
}
static void tr_put(const char *p, const char *s, size_t n) {
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(s, 1, n, f); fclose(f); }
}
static void t_tail_read(void) {
    static const char L[] = "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n1788463052,0.00,0.00,nan,nan,1\n1788466658,100.00,100.00,25.3,52,1,1788466600,p\n-3600,95.00,95.00,24.1,50,1,0,r\n";
    size_t n = strlen(L);
    char buf[300]; size_t got; long size; int rc;
    remove("/tmp/thm_tr_none");
    got = 77; size = 77;
    rc = hist_tail_read("/tmp/thm_tr_none", buf, 128, &got, &size);
    CHECK(rc == 0 && got == 77 && size == 77, "хвост файла: нет файла — 0, выходы не тронуты");
    tr_put("/tmp/thm_tr_empty", "", 0);
    got = 77; size = 77;
    rc = hist_tail_read("/tmp/thm_tr_empty", buf, 128, &got, &size);
    CHECK(rc == 0, "хвост файла: пустой файл — 0");
    tr_put("/tmp/thm_tr_small", L, n);
    got = 0; size = 0;
    rc = hist_tail_read("/tmp/thm_tr_small", buf, 256, &got, &size);
    CHECK(rc == 1 && got == n && size == (long)n && n < 256 && memcmp(buf, L, n) == 0, "хвост файла: файл меньше окна — весь файл, got = size");
    got = 0; size = 0;
    rc = hist_tail_read("/tmp/thm_tr_small", buf, n, &got, &size);
    CHECK(rc == 1 && got == n && size == (long)n && memcmp(buf, L, n) == 0, "хвост файла: файл ровно в окно — весь файл");
    got = 0; size = 0;
    rc = hist_tail_read("/tmp/thm_tr_small", buf, 64, &got, &size);
    CHECK(rc == 1 && got == 64 && size == (long)n && memcmp(buf, L + n - 64, 64) == 0, "хвост файла: файл больше окна — последние cap байт");
    got = 77;
    rc = hist_tail_read("/tmp", buf, 128, &got, &size);
    CHECK(rc == -1 && got == 77, "хвост файла: каталог вместо файла — ошибка -1, выходы не тронуты");
}
int main(void)
{
    t_torn();
    t_positions();
    t_overlap();
    t_repair();
    t_junk();
    t_random();
    t_failures();
    t_empty();
    t_tail();
    t_policy();
    t_tail8();
    t_tail_read();   // -opt1 (C3)
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
