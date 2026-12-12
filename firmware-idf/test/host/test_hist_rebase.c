// Тест переноса относительных меток истории (main/hist_rebase.h):
// учёт строк с относительной меткой, классы строк hist_rb_fix, история боевого размера (11 015 строк, из них 300 с меткой p),
// перенос без временного файла, обрыв питания посреди переноса (после порции и посреди строки), сироты и строки rc6/rc7,
// повтор без записи, отказы, уступка ядра, таблица смещений включений.
// Usage: test_hist_rebase; exit code = число провалов.
#define _GNU_SOURCE
#include "hist_rebase.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

#define B1 0x1a2b3c4du        // включение, в котором часы появились (его смещение известно)
#define B2 0x00c0ffeeu        // прошлое включение без часов (смещения нет)
#define OFF1 1796494000LL     // смещение B1: реальное время минус секунда работы
#define BULK 11015
#define NEG 300

static const hist_rb_off_t T1[] = { { B1, OFF1 } };
static hist_rb_patch_t batch[HIST_RB_BATCH];

typedef struct {
    char *buf;
    size_t len;
    long pcalls, plines, yields, opens;
    int cut;        // >= 0: питание пропадает на вызове записи с этим номером (0 — первый): отказ, дальше ничего не пишется
    int tear;       // > 0 вместе с cut: на этом вызове первая правка успевает записать только первые tear байт
    bool fail;      // отказ записи
    bool race;      // строка с относительной меткой пишется во время прохода
    ts_neg_t *neg;
} io_t;

static FILE *op_in(void *c)
{
    io_t *io = c;
    io->opens++;
    if (io->race) ts_neg_produced(io->neg);
    if (!io->buf) return NULL;
    FILE *f = fmemopen(io->buf, io->len, "r");
    static char rb[HIST_RB_BUF];
    if (f) hist_rb_buffer(f, rb);
    return f;
}

static bool op_patch(void *c, const hist_rb_patch_t *p, int n)
{
    io_t *io = c;
    long k = io->pcalls++;
    if (io->fail) return false;
    if (io->cut >= 0 && k >= io->cut) {
        if (k == io->cut && io->tear > 0 && n > 0) memcpy(io->buf + p[0].off, p[0].text, (size_t)io->tear);
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (p[i].off + p[i].len > io->len) return false;
        memcpy(io->buf + p[i].off, p[i].text, p[i].len);
        io->plines++;
    }
    return true;
}

static void op_yield(void *c)
{
    ((io_t *)c)->yields++;
}

static const hist_rb_io_t IO = { op_in, op_patch, op_yield, NULL, NULL };

// Строка включения boot с секундой работы U = 60*i + 30 в форме radon_stats.c (hist_row_fmt): c == 'p' — метка -U (10 знаков),
// c == 'r' — метка off + U; часы прибора — у чётных строк, у нечётных колонка пустая.
static size_t row_rel(char *b, size_t cap, long i, uint32_t boot, char c, long long off)
{
    long long u = 60LL * i + 30;
    char t[24], dev[24] = "";
    if (c == 'p') snprintf(t, sizeof(t), "-%09lld", u);
    else snprintf(t, sizeof(t), "%lld", off + u);
    if (i % 2 == 0) snprintf(dev, sizeof(dev), "%lld", 1796400000LL + u);
    return (size_t)snprintf(b, cap, "%s,%.2f,%.2f,%.1f,%.0f,%u,%s,%c%08x+%lld\n", t, 50.0 + (double)((i * 37) % 200) + 0.33,
                            60.0 + (double)((i * 11) % 150) + 0.64, 25.4, 14.0, 1u, dev, c, (unsigned)boot, u);
}

// Структура rc8: заголовок, строки neg (6 колонок, метки через 600 с), затем строки neg включения boot.
static char *history(long rows, long neg, uint32_t boot, char c, long long off, size_t *len)
{
    size_t cap = 128 + (size_t)rows * 64, n = 0;
    char *b = malloc(cap);
    n += (size_t)snprintf(b + n, cap - n, "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
    for (long i = 0; i < rows - neg; i++) {
        n += (size_t)snprintf(b + n, cap - n, "%lld,%.2f,%.2f,%.1f,%.0f,%u\n", 1781000000LL + (long long)i * 600,
                              40.0 + (double)((i * 53) % 300) + 0.17, 55.0 + (double)((i * 7) % 120) + 0.5, 23.1, 41.0, 1u);
    }
    for (long i = 0; i < neg; i++) n += row_rel(b + n, cap - n, i, boot, c, off);
    *len = n;
    return b;
}

static void io_init(io_t *io, ts_neg_t *neg, long rows, long nneg, uint32_t boot)
{
    memset(io, 0, sizeof(*io));
    io->buf = history(rows, nneg, boot, 'p', 0, &io->len);
    io->cut = -1;
    io->neg = neg;
}

static double ms_since(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (double)(b.tv_sec - a->tv_sec) * 1000.0 + (double)(b.tv_nsec - a->tv_nsec) / 1e6;
}

static void t_neg(void)
{
    ts_neg_t n = TS_NEG_INIT;
    CHECK(ts_neg_need(&n), "учёт: после старта содержимое файла неизвестно — проход нужен");
    uint32_t s = ts_neg_snap(&n);
    ts_neg_done(&n, s);
    CHECK(!ts_neg_need(&n), "учёт: проход закончен — больше не нужен");
    ts_neg_produced(&n);
    CHECK(ts_neg_need(&n), "учёт: записана строка с относительной меткой — проход нужен");
    s = ts_neg_snap(&n);
    ts_neg_produced(&n);
    ts_neg_done(&n, s);
    CHECK(ts_neg_need(&n), "учёт: строка, записанная во время прохода, не теряется");
}

static void t_fix(void)
{
    char o[HIST_RB_LINE];
    const char *p = "-000003630,87.33,73.64,25.4,14,1,1796401234,p1a2b3c4d+3630\n";
    const char *good = "1796497630,87.33,73.64,25.4,14,1,1796401234,r1a2b3c4d+3630\n";
    size_t n = strlen(p);
    CHECK(hist_rb_fix(p, n, T1, 1, o) == HIST_RB_L_PATCH && memcmp(o, good, n) == 0 && strlen(good) == n,
          "строка: p -> 10 знаков метки = off + U и буква r, длина та же, остальное байт в байт");
    CHECK(hist_rb_fix(good, n, T1, 1, o) == HIST_RB_L_OK, "строка: уже переведённая — OK, правки нет");
    const char *torn1 = "1796003630,87.33,73.64,25.4,14,1,1796401234,p1a2b3c4d+3630\n";
    const char *torn2 = "1796497630,87.33,73.64,25.4,14,1,1796401234,p1a2b3c4d+3630\n";
    CHECK(hist_rb_fix(torn1, n, T1, 1, o) == HIST_RB_L_PATCH && memcmp(o, good, n) == 0,
          "строка: рваная (обрыв посреди метки) — доводится до правильной");
    CHECK(hist_rb_fix(torn2, n, T1, 1, o) == HIST_RB_L_PATCH && memcmp(o, good, n) == 0,
          "строка: рваная (метка новая, буква p) — доводится до правильной");
    const char *orph = "-000003630,87.33,73.64,25.4,14,1,,p00c0ffee+3630\n";
    CHECK(hist_rb_fix(orph, strlen(orph), T1, 1, o) == HIST_RB_L_ORPHAN, "строка: p без смещения своего включения — сирота");
    const char *leg1 = "-3630,87.33,73.64,25.4,14,1\n", *leg2 = "-000003630,87.33,73.64,25.4,14,1\n";
    CHECK(hist_rb_fix(leg1, strlen(leg1), T1, 1, o) == HIST_RB_L_LEGACY && hist_rb_fix(leg2, strlen(leg2), T1, 1, o) == HIST_RB_L_LEGACY,
          "строка: относительная без метки (rc6/rc7) — LEGACY");
    const char *real6 = "1781000000,40.17,55.50,23.1,41,1\n", *hdr = "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n";
    const char *real8 = "1796497630,87.33,73.64,25.4,14,1,1796497601,n\n", *rfor = "1796497630,87.33,73.64,25.4,14,1,,r00c0ffee+3630\n";
    CHECK(hist_rb_fix(real6, strlen(real6), T1, 1, o) == HIST_RB_L_NONE && hist_rb_fix(hdr, strlen(hdr), T1, 1, o) == HIST_RB_L_NONE &&
          hist_rb_fix(real8, strlen(real8), T1, 1, o) == HIST_RB_L_NONE && hist_rb_fix(rfor, strlen(rfor), T1, 1, o) == HIST_RB_L_NONE,
          "строка: реальная метка, заголовок, источник n, r чужого включения — не трогаются");
}

static void t_bulk(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, BULK, NEG, B1);
    size_t len0 = io.len, elen = 0;
    char *want = history(BULK, NEG, B1, 'r', OFF1, &elen);
    hist_rb_stat_t st;
    struct timespec a;
    clock_gettime(CLOCK_MONOTONIC, &a);
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    double ms = ms_since(&a);
    printf("замер: %d строк, из них %d с меткой p: перенос на месте %.1f мс (хост), вызовов записи %ld, строк исправлено %ld\n",
           BULK, NEG, ms, io.pcalls, io.plines);
    CHECK(r == NEG && st.patched == NEG && io.plines == NEG && st.lines == BULK + 1, "перенос: 11 015 строк, исправлено ровно 300");
    CHECK(io.len == len0 && elen == len0 && memcmp(io.buf, want, elen) == 0,
          "перенос: файл совпадает с ожидаемым байт в байт (длина та же, заголовок и прочие строки не тронуты)");
    CHECK(io.pcalls == (NEG + HIST_RB_BATCH - 1) / HIST_RB_BATCH, "порция: правки пишутся порциями по HIST_RB_BATCH (300 строк — 10 вызовов)");
    CHECK(!ts_neg_need(&n), "перенос: после прохода учёт закрыт");
    CHECK(io.len == len0, "место: перенос не создаёт файлов и не меняет длину — места сверх страниц правки не нужно (раздел полон)");
    long pc = io.pcalls;
    ts_neg_produced(&n);
    r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 0 && io.pcalls == pc && st.ok == NEG && !ts_neg_need(&n), "повтор: второй проход по исправленному файлу — 0 правок, запись не открывается");
    free(want);
    free(io.buf);
}

static void t_skip(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, BULK, 0, B1);
    hist_rb_stat_t st;
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 0 && io.pcalls == 0 && !ts_neg_need(&n), "пропуск: переводить нечего — записи нет, учёт закрыт");
    long op = io.opens;
    r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 0 && io.opens == op, "пропуск: учёт закрыт — файл не открывается");
    free(io.buf);
}

// Обрыв питания на вызове записи cut (tear байт первой правки этого вызова успевают лечь), затем старт: учёт с нуля, таблица
// смещений из NVS (tab, nt). Возврат — итог второго прохода; *same — файл совпал с непрерванным переносом байт в байт.
static long interrupted(int cut, int tear, const hist_rb_off_t *tab, int nt, bool *same, long *first)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, 2000, NEG, B1);
    io.cut = cut;
    io.tear = tear;
    hist_rb_stat_t st;
    *first = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    bool need = ts_neg_need(&n);
    ts_neg_t n2 = TS_NEG_INIT;
    io.cut = -1;
    long r = hist_rb_run(&IO, &io, &n2, tab, nt, batch, &st);
    size_t elen = 0;
    char *want = history(2000, NEG, B1, 'r', OFF1, &elen);
    *same = need && elen == io.len && memcmp(io.buf, want, elen) == 0;
    free(want);
    free(io.buf);
    return r;
}

static void t_interrupt(void)
{
    bool same = false;
    long first = 0;
    long r = interrupted(1, 0, T1, 1, &same, &first);
    CHECK(first == HIST_RB_FAIL && r == NEG - HIST_RB_BATCH && same, "обрыв: после первой порции — следующий старт доводит остальное, байт в байт");
    r = interrupted(4, 0, T1, 1, &same, &first);
    CHECK(first == HIST_RB_FAIL && r == NEG - 4 * HIST_RB_BATCH && same, "обрыв: после четвёртой порции — доводится, байт в байт");
    r = interrupted(3, 4, T1, 1, &same, &first);
    CHECK(first == HIST_RB_FAIL && r == NEG - 3 * HIST_RB_BATCH && same, "обрыв: посреди метки строки — рваная строка доводится, байт в байт");
    r = interrupted(3, 10, T1, 1, &same, &first);
    CHECK(first == HIST_RB_FAIL && r == NEG - 3 * HIST_RB_BATCH && same, "обрыв: метка записана, буква нет — доводится, байт в байт");
    r = interrupted(2, 0, NULL, 0, &same, &first);
    CHECK(first == HIST_RB_FAIL && r == 0 && !same, "обрыв: смещение не попало в NVS — остальные строки сироты, файл не трогается");
}

static void t_orphan(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    memset(&io, 0, sizeof(io));
    io.cut = -1;
    io.neg = &n;
    char b[2048];
    size_t k = (size_t)snprintf(b, sizeof(b), "time,radon,radon_avg,temp,hum,n\n");
    for (long i = 0; i < 10; i++) k += (size_t)snprintf(b + k, sizeof(b) - k, "%lld,40.17,55.50,23.1,41,1\n", 1781000000LL + i * 600);
    for (long i = 0; i < 5; i++) k += (size_t)snprintf(b + k, sizeof(b) - k, "%lld,87.33,73.64,25.4,14,1\n", -(60LL * i + 30));
    for (long i = 0; i < 5; i++) k += row_rel(b + k, sizeof(b) - k, i, B2, 'p', 0);
    char copy[2048];
    memcpy(copy, b, k);
    io.buf = b;
    io.len = k;
    hist_rb_stat_t st;
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 0 && io.pcalls == 0 && st.orphan == 5 && st.legacy == 5 && memcmp(b, copy, k) == 0,
          "сирота: строки чужого включения и строки rc6/rc7 не переводятся, файл байт в байт");
    CHECK(!ts_neg_need(&n), "сирота: такие строки учёт открытым не держат (проход не повторяется при каждой синхронизации)");
}

static void t_fail(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, 50, 5, B1);
    io.fail = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == HIST_RB_FAIL && ts_neg_need(&n), "отказ: запись правки не удалась — перенос нужен");
    io.fail = false;
    r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 5 && !ts_neg_need(&n), "отказ: запись вернулась — перенос сделан");
    free(io.buf);
    io_t none;
    ts_neg_t m = TS_NEG_INIT;
    memset(&none, 0, sizeof(none));
    none.cut = -1;
    CHECK(hist_rb_run(&IO, &none, &m, T1, 1, batch, &st) == HIST_RB_NOFILE && ts_neg_need(&m),
          "отказ: файла истории нет — не «занято» (rc7, P3-2), перенос нужен");
}

static void t_race(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, 50, 0, B1);
    io.race = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 0 && ts_neg_need(&n), "гонка: строка с относительной меткой во время прохода — следующий проход нужен");
    free(io.buf);
}

static void t_yield(void)
{
    ts_neg_t n = TS_NEG_INIT;
    io_t io;
    io_init(&io, &n, 1001, 10, B1);
    hist_rb_stat_t st;
    long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
    CHECK(r == 10, "уступка: перенос сделан");
    CHECK(io.yields == (1001 + 1) / HIST_RB_YIELD_LINES + 1, "уступка: ядро отдаётся каждые HIST_RB_YIELD_LINES строк и после порции правок");
    CHECK(HIST_RB_YIELD_LINES >= 16 && HIST_RB_YIELD_LINES <= 256, "уступка: порция строк между уступками от 16 до 256");
    free(io.buf);
}

static void t_policy(void)
{
    CHECK(ts_rb_may_try(10, -1), "повтор: отказа не было — пробовать");
    CHECK(!ts_rb_may_try(100 + TS_RB_HOLD_FAIL_S - 1, 100), "повтор: после отказа записи раньше паузы — не пробовать");
    CHECK(ts_rb_may_try(100 + TS_RB_HOLD_FAIL_S, 100), "повтор: пауза после отказа прошла — пробовать");
    CHECK(TS_RB_HOLD_FAIL_S >= 3600, "повтор: после отказа записи не чаще синхронизации SNTP (раз в час)");
    CHECK(HIST_RB_BUF >= 4096, "перенос: буфер чтения не меньше 4 КБ (буфер libc по умолчанию — 128 Б)");
}

static void t_table(void)
{
    hist_rb_off_t t[HIST_RB_OFFS];
    int n = 0;
    for (uint32_t b = 1; b <= HIST_RB_OFFS; b++) n = hist_rb_off_put(t, n, HIST_RB_OFFS, b, 1000 + b);
    CHECK(n == HIST_RB_OFFS && hist_rb_off_find(t, n, 1) && hist_rb_off_find(t, n, 1)->off == 1001, "таблица: заполнена по порядку");
    n = hist_rb_off_put(t, n, HIST_RB_OFFS, 3, 9999);
    CHECK(n == HIST_RB_OFFS && hist_rb_off_find(t, n, 3)->off == 1003 && hist_rb_off_find(t, n, 1),
          "таблица: повтор того же включения не дублирует и не меняет смещение");
    n = hist_rb_off_put(t, n, HIST_RB_OFFS, 77, 7777);
    CHECK(n == HIST_RB_OFFS && !hist_rb_off_find(t, n, 1) && hist_rb_off_find(t, n, 2) && hist_rb_off_find(t, n, 77) &&
          hist_rb_off_find(t, n, 77)->off == 7777, "таблица: полная — вытесняется старейшая запись");
    CHECK(sizeof(hist_rb_off_t) == 16 && HIST_RB_OFFS == 8, "таблица: 8 записей по 16 Б (ключ NVS radon/rb_offs)");
}

static void t_getline(void)
{
    /* P3-1: getline считает байты файла, NUL внутри строки не останавливает */
    char src[] = "ab\0c\nxy\n";
    FILE *f = fmemopen(src, sizeof(src) - 1, "r");
    char buf[16];
    size_t n1 = hist_rb_getline(f, buf, sizeof(buf));
    size_t n2 = hist_rb_getline(f, buf, sizeof(buf));
    size_t n3 = hist_rb_getline(f, buf, sizeof(buf));
    fclose(f);
    CHECK(n1 == 5 && n2 == 3 && n3 == 0,
          "rc9 P3-1: чтение строки считает байты файла, а не strlen (NUL внутри строки)");

    {
        /* P3-1: строка с NUL не правится; позиции после неё верны */
        char b[4096];
        char w[4096];
        size_t k  = (size_t)snprintf(b, sizeof(b), "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
        size_t kw = (size_t)snprintf(w, sizeof(w), "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
        for (long i = 0; i <= 2; i++) {
            k  += row_rel(b + k,  sizeof(b) - k,  i, B1, 'p', 0);
            kw += row_rel(w + kw, sizeof(w) - kw, i, B1, 'r', OFF1);
        }
        /* six-column row with NUL at byte 12 */
        const char six[] = "1781000600,40.17,55.50,23.1,41,1\n";
        size_t slen = strlen(six);
        memcpy(b + k, six, slen);
        memcpy(w + kw, six, slen);
        b[k + 12] = '\0';
        w[kw + 12] = '\0';
        k += slen;
        kw += slen;
        for (long i = 3; i <= 5; i++) {
            k  += row_rel(b + k,  sizeof(b) - k,  i, B1, 'p', 0);
            kw += row_rel(w + kw, sizeof(w) - kw, i, B1, 'r', OFF1);
        }
        /* row i=6: 'p' row with NUL at byte 15 — not patched */
        size_t l6 = row_rel(b + k, sizeof(b) - k, 6, B1, 'p', 0);
        memcpy(w + kw, b + k, l6);
        b[k + 15] = '\0';
        w[kw + 15] = '\0';
        k += l6;
        kw += l6;
        /* row i=7: normal patch */
        k  += row_rel(b + k,  sizeof(b) - k,  7, B1, 'p', 0);
        kw += row_rel(w + kw, sizeof(w) - kw, 7, B1, 'r', OFF1);

        io_t io;
        memset(&io, 0, sizeof(io));
        io.cut = -1;
        ts_neg_t n = TS_NEG_INIT;
        io.neg = &n;
        io.buf = b;
        io.len = k;
        hist_rb_stat_t st;
        long r = hist_rb_run(&IO, &io, &n, T1, 1, batch, &st);
        CHECK(r == 7 && k == kw && memcmp(b, w, k) == 0,
              "rc9 P3-1: строка с NUL не правится, позиции правок после неё верны, соседние строки байт в байт");
    }
}

/* чтение строки через fgets (одна блокировка файла на строку): длинная строка — кусками, строка ровно cap-1 байт,
    короткая строка после длинной (заполнитель буфера), конец файла без перевода строки */
static void t_getline10(void)
{
    char src[] = "0123456789abcdefXYZ\nabcdefghijklmn\nxy\nq";
    FILE *f = fmemopen(src, sizeof(src) - 1, "r");
    char buf[16];
    size_t n[6];
    char s[6][16];
    for (int i = 0; i < 6; i++) {
        n[i] = hist_rb_getline(f, buf, sizeof(buf));
        memcpy(s[i], buf, sizeof(buf));
    }
    fclose(f);
    CHECK(n[0] == 15 && memcmp(s[0], "0123456789abcde", 15) == 0
       && n[1] == 5 && memcmp(s[1], "fXYZ\n", 5) == 0
       && n[2] == 15 && memcmp(s[2], "abcdefghijklmn\n", 15) == 0
       && n[3] == 3 && memcmp(s[3], "xy\n", 3) == 0
       && n[4] == 1 && s[4][0] == 'q' && s[4][1] == 0
       && n[5] == 0,
          "rc10 getline: длинная строка кусками, строка ровно cap-1 байт, короткая после длинной, конец без перевода строки");
}
/* P3-1: сверка диска */
static void t_verify(void)
{
    const char *p = "-000003630,87.33,73.64,25.4,14,1,1796401234,p1a2b3c4d+3630\n";
    const char *good = "1796497630,87.33,73.64,25.4,14,1,1796401234,r1a2b3c4d+3630\n";
    const char *other = "-000003690,87.33,73.64,25.4,14,1,1796401234,p1a2b3c4d+3690\n";
    size_t n = strlen(p);
    hist_rb_patch_t pp;
    memset(&pp, 0, sizeof(pp));
    pp.off = 100;
    pp.len = (uint16_t)n;
    hist_rb_fix(p, n, T1, 1, pp.text);
    bool yes = hist_rb_verify(p, n, &pp, T1, 1) && hist_rb_verify(good, n, &pp, T1, 1);
    char nul[HIST_RB_LINE];
    memcpy(nul, p, n);
    nul[20] = '\0';
    bool no = !hist_rb_verify(other, n, &pp, T1, 1)
           && !hist_rb_verify(nul, n, &pp, T1, 1)
           && !hist_rb_verify(p, n - 1, &pp, T1, 1)
           && !hist_rb_verify(p, n, &pp, NULL, 0);
    CHECK(yes, "rc9 P3-1: сверка диска — на месте та же строка (или уже исправленная) — правка пишется");
    CHECK(no,  "rc9 P3-1: сверка диска — другая строка, NUL, другая длина, нет смещения включения — правка не пишется");
}

/* P3-2: номер включения в таблице */
static void t_off_state(void)
{
    CHECK(hist_rb_off_state(T1, 1, B1, OFF1) == 0
      && hist_rb_off_state(T1, 1, B1, OFF1 + 1) == -1
      && hist_rb_off_state(T1, 1, B2, 5) == 1
      && hist_rb_off_state(NULL, 0, B1, OFF1) == 1,
          "rc9 P3-2: номер включения в таблице с другим смещением — -1 (перенос не идёт), с тем же — 0, нет — 1");
}

/* P2-1: begin / end wrapper */
typedef struct { io_t io; long begins, ends, pc_at_begin; bool begin_ok, foreign; } be_t;
static FILE *be_in(void *c) { return op_in(&((be_t *)c)->io); }
static bool be_patch(void *c, const hist_rb_patch_t *p, int n) { return op_patch(&((be_t *)c)->io, p, n); }
static void be_yield(void *c) { op_yield(&((be_t *)c)->io); }
/* Возвратные значения: 1 — отметка установлена текущим вызовом, 0 — отметка уже существовала (foreign), -1 — отметка
   не записана. */
static int be_begin(void *c) { be_t *b = c; b->begins++; b->pc_at_begin = b->io.pcalls; return !b->begin_ok ? -1 : b->foreign ? 0 : 1; }
static void be_end(void *c) { ((be_t *)c)->ends++; }
static const hist_rb_io_t BE_IO = { be_in, be_patch, be_yield, be_begin, be_end };

static void t_begin_end(void)
{
    hist_rb_stat_t st;

    /* (A) begin once before first patch, end once after success; (A2) nothing to patch */
    be_t a; memset(&a, 0, sizeof(a));
    ts_neg_t na = TS_NEG_INIT;
    io_init(&a.io, &na, 100, 40, B1);
    a.begin_ok = true;
    long ra = hist_rb_run(&BE_IO, &a, &na, T1, 1, batch, &st);

    be_t z; memset(&z, 0, sizeof(z));
    ts_neg_t nz = TS_NEG_INIT;
    io_init(&z.io, &nz, 100, 0, B1);
    z.begin_ok = true;
    long rz = hist_rb_run(&BE_IO, &z, &nz, T1, 1, batch, &st);

    CHECK(ra == 40 && a.begins == 1 && a.pc_at_begin == 0 && a.ends == 1
      && rz == 0 && z.begins == 0 && z.ends == 0,
          "rc9 P2-1: отметка ставится один раз до первой правки и снимается после прохода; без правок — ни того, ни другого");

    /* (B) begin fails -> FAIL, nothing written */
    be_t b; memset(&b, 0, sizeof(b));
    ts_neg_t nb = TS_NEG_INIT;
    io_init(&b.io, &nb, 100, 40, B1);
    b.begin_ok = false;
    char *copy = malloc(b.io.len);
    memcpy(copy, b.io.buf, b.io.len);
    long rb = hist_rb_run(&BE_IO, &b, &nb, T1, 1, batch, &st);
    CHECK(rb == HIST_RB_FAIL && b.io.pcalls == 0 && b.ends == 0 && memcmp(copy, b.io.buf, b.io.len) == 0,
          "rc9 P2-1: отметка не записалась — правок нет, HIST_RB_FAIL, файл не тронут");

    /* (C) write fails after begin -> end not called */
    be_t c; memset(&c, 0, sizeof(c));
    ts_neg_t nc = TS_NEG_INIT;
    io_init(&c.io, &nc, 100, 40, B1);
    c.begin_ok = true;
    c.io.fail = true;
    long rc = hist_rb_run(&BE_IO, &c, &nc, T1, 1, batch, &st);
    CHECK(rc == HIST_RB_FAIL && c.begins == 1 && c.ends == 0,
          "rc9 P2-1: отказ записи после отметки — отметка остаётся");

    free(a.io.buf);
    free(z.io.buf);
    free(b.io.buf);
    free(c.io.buf);
    free(copy);
}

/* Восстановление при старте; проверка раздела при отметке. Уровень отметки: 2 — файл существовал до начала проверки.
   Вызов seen выполняется до проверки. Исход NOFILE. */
typedef struct { int dirty; int v[2]; int nv, fscks, clears, seens, fsck_at_seen; } rec_t;
static int  rc_dirty(void *c) { return ((rec_t *)c)->dirty; }
static int  rc_verify(void *c) { rec_t *r = c; int x = r->v[r->nv < 2 ? r->nv : 1]; r->nv++; return x; }
static bool rc_fsck(void *c) { ((rec_t *)c)->fscks++; return true; }
static void rc_clear(void *c) { rec_t *r = c; r->clears++; r->dirty = 0; }
static void rc_seen(void *c) { rec_t *r = c; r->seens++; r->fsck_at_seen = r->fscks; r->dirty = 2; }
static const hist_rb_rec_io_t REC = { rc_dirty, rc_verify, rc_fsck, rc_clear, rc_seen };

static void t_recover(void)
{
    const struct { int dirty; int v0, v1; int want, fsck, nv, clears, seens; } cs[] = {
        { 0,  1,  1, HIST_RB_REC_CLEAN,     0, 0, 0, 0 },
        { 1,  1,  1, HIST_RB_REC_READ_OK,   1, 2, 1, 1 },
        { 1, -1, -1, HIST_RB_REC_NOFILE,    1, 2, 1, 0 },
        { 2, -1, -1, HIST_RB_REC_LOST,      1, 2, 1, 0 },
        { 1,  0,  1, HIST_RB_REC_FIXED,     1, 2, 1, 1 },
        { 1, -2,  1, HIST_RB_REC_FIXED,     1, 2, 1, 1 },
        { 1,  0,  0, HIST_RB_REC_BAD,       1, 2, 1, 1 },
        { 1,  0, -1, HIST_RB_REC_LOST,      1, 2, 1, 1 },
        { 1,  1, -1, HIST_RB_REC_LOST,      1, 2, 1, 1 },
        { 2,  1, -1, HIST_RB_REC_LOST,      1, 2, 1, 0 },
        { 2,  1,  1, HIST_RB_REC_READ_OK,   1, 2, 1, 0 },
        { 1,  1, -2, HIST_RB_REC_UNCHECKED, 1, 2, 0, 1 },
        { -1, 1,  1, HIST_RB_REC_NOMARK,    0, 0, 0, 0 },   // Уровень не прочитан: отсутствуют операции чтения, проверки и снятия отметки.
    };
    size_t ncs = sizeof(cs) / sizeof(cs[0]);
    bool out_ok = true, fsck_ok = true, clr_ok = true, seen_ok = true;
    for (size_t i = 0; i < ncs; i++) {
        rec_t r;
        memset(&r, 0, sizeof(r));
        r.dirty = cs[i].dirty;
        r.v[0]  = cs[i].v0;
        r.v[1]  = cs[i].v1;
        r.fsck_at_seen = -1;
        int x = hist_rb_recover(&REC, &r);
        out_ok = out_ok && x == cs[i].want;
        fsck_ok = fsck_ok && r.fscks == cs[i].fsck && r.nv == cs[i].nv;
        clr_ok = clr_ok && r.clears == cs[i].clears && (r.dirty != 0) == (cs[i].dirty != 0 && cs[i].clears == 0);
        seen_ok = seen_ok && r.seens == cs[i].seens && (r.seens == 0 || r.fsck_at_seen == 0);
    }
    CHECK(out_ok, "rc10 P2-1: восстановление при старте — исходы по таблице спеки rc10/rc11 (окно g — LOST, «не проверить» — UNCHECKED, файла не было — NOFILE)");
    CHECK(fsck_ok, "rc10 P2-1: при отметке проверка раздела идёт всегда, даже если файл читается; без отметки — ни чтения, ни проверки");
    CHECK(clr_ok, "rc10 P2-1: отметка снимается во всех исходах, кроме «отметки нет» и «не проверить»");
    CHECK(seen_ok, "rc11 П-3: файл был до проверки раздела — уровень отметки 2 ДО проверки (при уровне 2 и без файла — нет)");
}
/* P3-3: ошибка чтения в самом переносе (до первой правки) ставит отметку. Поток только на запись: чтение — ошибка (ferror). */
static FILE *bad_in(void *c) { ((be_t *)c)->io.opens++; return fopen("/dev/null", "w"); }
static const hist_rb_io_t BAD_IO = { bad_in, be_patch, be_yield, be_begin, be_end };

static void t_read_err(void)
{
    be_t a; memset(&a, 0, sizeof(a));
    ts_neg_t na = TS_NEG_INIT;
    a.io.cut = -1;
    a.begin_ok = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&BAD_IO, &a, &na, T1, 1, batch, &st);
    CHECK(r == HIST_RB_BUSY && a.begins == 1 && a.io.pcalls == 0 && a.ends == 0 && ts_neg_need(&na),
          "rc10 P3-3: ошибка чтения до первой правки — отметка ставится, HIST_RB_BUSY, правок нет, перенос остаётся нужным");
}

/* Существующая отметка (установленная ошибкой чтения или прерванным проходом) не снимается проходом с правками.
   Снятие выполняется только проверкой раздела при старте. */
static void t_foreign(void)
{
    be_t a; memset(&a, 0, sizeof(a));
    ts_neg_t na = TS_NEG_INIT;
    io_init(&a.io, &na, 100, 40, B1);
    a.begin_ok = true;
    a.foreign = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&BE_IO, &a, &na, T1, 1, batch, &st);
    CHECK(r == 40 && a.begins == 1 && a.ends == 0 && !ts_neg_need(&na),
          "rc11 П-2: чужая отметка — правки пишутся, но проход её не снимает");
    free(a.io.buf);
}

/* Ошибка fseek к запомненной позиции после первой порции данных приводит к повторному запросу отметки. Логика: каждая
   ошибка чтения устанавливает отметку. Код ошибки HIST_RB_BUSY, отметка не снимается. */
static FILE *seek_in(void *c)
{
    be_t *b = c;
    if (b->io.opens == 0) return op_in(&b->io);
    b->io.opens++;
    static char tiny[4] = "x\n";
    return fmemopen(tiny, 2, "r");   /* позиция после первой порции дальше конца — fseek отказывает */
}
static const hist_rb_io_t SEEK_IO = { seek_in, be_patch, be_yield, be_begin, be_end };

static void t_seek_err(void)
{
    be_t a; memset(&a, 0, sizeof(a));
    ts_neg_t na = TS_NEG_INIT;
    io_init(&a.io, &na, 100, 40, B1);
    a.begin_ok = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&SEEK_IO, &a, &na, T1, 1, batch, &st);
    CHECK(r == HIST_RB_BUSY && a.begins == 2 && a.ends == 0 && a.io.pcalls == 1 && a.io.opens == 2 && ts_neg_need(&na),
          "rc11 M2: ошибка fseek после первой порции — запрос отметки, HIST_RB_BUSY, отметка не снимается");
    free(a.io.buf);
}

/* отказ записи в первой порции — строки уже отданы в запись (sent), хотя исправленных нет:
   прошивка по sent поднимает поколение файла */
static void t_sent(void)
{
    be_t a; memset(&a, 0, sizeof(a));
    ts_neg_t na = TS_NEG_INIT;
    io_init(&a.io, &na, 100, 40, B1);
    a.begin_ok = true;
    a.io.fail = true;
    hist_rb_stat_t st;
    long r = hist_rb_run(&BE_IO, &a, &na, T1, 1, batch, &st);
    be_t b; memset(&b, 0, sizeof(b));
    ts_neg_t nb = TS_NEG_INIT;
    io_init(&b.io, &nb, 100, 40, B1);
    b.begin_ok = true;
    hist_rb_stat_t sb;
    long rb = hist_rb_run(&BE_IO, &b, &nb, T1, 1, batch, &sb);
    CHECK(r == HIST_RB_FAIL && st.patched == 0 && st.sent == HIST_RB_BATCH && rb == 40 && sb.sent == 40 && sb.patched == 40,
          "rc11 3.1: отказ в первой порции — sent = размер порции при patched = 0; без отказа sent = patched");
    free(a.io.buf);
    free(b.io.buf);
}
static void t_rc9(void)
{
    t_getline();
    t_getline10();
    t_verify();
    t_off_state();
    t_begin_end();
    t_recover();
    t_read_err();
    t_foreign();
    t_seek_err();
    t_sent();
}
/* уровень отметки по ответу NVS — «нет ключа» и «не прочитать» различаются */
static void t_level(void)
{
    bool ok = hist_rb_level(HIST_RB_NVS_OK, 0) == 0 && hist_rb_level(HIST_RB_NVS_OK, 1) == 1
              && hist_rb_level(HIST_RB_NVS_OK, 2) == 2 && hist_rb_level(HIST_RB_NVS_NONE, 0) == 0
              && hist_rb_level(HIST_RB_NVS_NONE, 2) == 0 && hist_rb_level(HIST_RB_NVS_ERR, 0) == -1
              && hist_rb_level(HIST_RB_NVS_ERR, 2) == -1;
    CHECK(ok, "rc12 П-2: уровень NVS — значение как есть (2 не сводится к 1), нет ключа — 0, ошибка чтения — -1");
}

/* постановка отметки не понижает уровень и не присваивает чужую отметку */
typedef struct { int calls; int last; bool ok; } mu_t;
static bool mu_put(void *c, uint8_t v) { mu_t *p = c; p->calls++; p->last = v; return p->ok; }

static void t_mark_up(void)
{
    const struct { int level; bool ok; int want, calls, last; } cs[] = {
        {  0, true,   1, 1, 1 },   // отметки нет — пишется 1, своя
        {  0, false, -1, 1, 1 },   // запись отказала — правок нет
        {  1, true,   0, 0, 0 },   // стоит — NVS не переписывается, не своя
        {  2, true,   0, 0, 0 },   // уровень 2 не понижается
        {  2, false,  0, 0, 0 },
        { -1, true,   0, 1, 2 },   // уровень не прочитан — пишется 2 (ничего не понижает), не своя
        { -1, false, -1, 1, 2 },   // не прочитан и не записан — правок нет
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(cs) / sizeof(cs[0]); i++) {
        mu_t p = { 0, 0, cs[i].ok };
        int r = hist_rb_mark_up(cs[i].level, mu_put, &p);
        ok = ok && r == cs[i].want && p.calls == cs[i].calls && p.last == cs[i].last;
    }
    CHECK(ok, "rc12 П-2/П-3: постановка отметки — своя только при уровне 0, стоящая не переписывается, непрочитанный уровень — 2 и не своя");
}

/* старт, файл истории не открылся — пустой создаётся только при ENOENT. errno — из перечня
   spiffs_res_to_errno (esp_spiffs.c IDF v6.1) и VFS: EIO, ENODEV, EBADF, ENFILE, ENOMEM. */
static void t_start_missing(void)
{
    const struct { int err, rec; bool copies; int want; } cs[] = {
        { ENOENT, HIST_RB_REC_CLEAN,     false, HIST_START_CREATE },
        { ENOENT, HIST_RB_REC_NOFILE,    false, HIST_START_CREATE },
        { ENOENT, HIST_RB_REC_NOMARK,    false, HIST_START_CREATE },
        { EIO,    HIST_RB_REC_CLEAN,     false, HIST_START_KEEP_ERR },
        { ENODEV, HIST_RB_REC_CLEAN,     false, HIST_START_KEEP_ERR },
        { ENFILE, HIST_RB_REC_READ_OK,   false, HIST_START_KEEP_ERR },
        { EBADF,  HIST_RB_REC_FIXED,     false, HIST_START_KEEP_ERR },
        { ENOMEM, HIST_RB_REC_NOFILE,    true,  HIST_START_KEEP_ERR },
        { EIO,    HIST_RB_REC_UNCHECKED, false, HIST_START_KEEP_ERR },
        { ENOENT, HIST_RB_REC_UNCHECKED, false, HIST_START_KEEP_UNCHECKED },
        { ENOENT, HIST_RB_REC_NOFILE,    true,  HIST_START_KEEP_COPIES },
        { ENOENT, HIST_RB_REC_CLEAN,     true,  HIST_START_KEEP_COPIES },
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(cs) / sizeof(cs[0]); i++)
        ok = ok && hist_start_missing(cs[i].err, cs[i].rec, cs[i].copies) == cs[i].want;
    CHECK(ok, "rc12 П-7: старт — пустой файл создаётся только при ENOENT, отметка проверена и копий рядом нет");
}

static void t_rc12(void)
{
    t_level();
    t_mark_up();
    t_start_missing();
}
int main(void)
{
    t_neg();
    t_fix();
    t_bulk();
    t_skip();
    t_interrupt();
    t_orphan();
    t_fail();
    t_race();
    t_yield();
    t_policy();
    t_table();
    t_rc9();
    t_rc12();
    printf("test_hist_rebase: %d fail(s)\n", fails);
    return fails;
}
