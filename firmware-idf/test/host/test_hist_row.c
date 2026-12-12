// /* Тест формата строки истории v3 (main/hist_merge.c, main/dev_clock.h):
//    шесть колонок без хвоста — байт в байт как прежде;
//    восемь колонок с часами прибора и источником метки, метка p/r, разбор хвоста,
//    обезличивание при импорте, перевод часов прибора в эпоху по поясу платы.
//    Usage: test_hist_row; exit code = число провалов. */
#define _GNU_SOURCE
#include "hist_merge.h"
#include "dev_clock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static void t_fmt(void)
{
    char a[96], b[96];
    radon_arch_row_t r = { 1796497630LL, 87.33f, 73.64f, 25.4f, 14.0f };
    snprintf(a, sizeof(a), RADON_CSV_ROW_FMT, 1796497630LL, 87.33, 73.64, 25.4, 14.0, 1u);
    hist_row_fmt(b, sizeof(b), &r, 1u, NULL);
    CHECK(strcmp(a, b) == 0, "формат: без хвоста — шесть колонок, байт в байт как прежде");
    hist_tail_t none = { false, 0, "" };
    hist_row_fmt(b, sizeof(b), &r, 1u, &none);
    CHECK(strcmp(a, b) == 0, "формат: часов нет и источник пуст — шесть колонок");
    hist_tail_t n = { true, 29, "n" };
    hist_row_fmt(b, sizeof(b), &r, 1u, &n);
    CHECK(strcmp(b, "1796497630,87.33,73.64,25.4,14,1,1796497601,n\n") == 0, "формат: восемь колонок — dev_time = time - skew, tsrc");
    hist_tail_t j = { false, 0, "j" };
    hist_row_fmt(b, sizeof(b), &r, 1u, &j);
    CHECK(strcmp(b, "1796497630,87.33,73.64,25.4,14,1,,j\n") == 0, "формат: часов нет, источник есть — dev_time пусто");
    radon_arch_row_t q = { -3630, 87.33f, 73.64f, 25.4f, 14.0f };
    hist_tail_t p = { false, 0, "p1a2b3c4d+3630" };
    int k = hist_row_fmt(b, sizeof(b), &q, 1u, &p);
    CHECK(strcmp(b, "-000003630,87.33,73.64,25.4,14,1,,p1a2b3c4d+3630\n") == 0 && strchr(b, ',') - b == 10 && k == (int)strlen(b),
          "формат: относительная метка — ровно 10 знаков (перенос на месте не меняет длину)");
    radon_arch_row_t z = { 1796497630LL, NAN, NAN, NAN, NAN };
    hist_row_fmt(b, sizeof(b), &z, 3u, NULL);
    snprintf(a, sizeof(a), RADON_CSV_ROW_FMT, 1796497630LL, (double)NAN, (double)NAN, (double)NAN, (double)NAN, 3u);
    CHECK(strcmp(a, b) == 0, "формат: нет данных (nan) и вес 3 — как прежде");
}

static void t_tail(void)
{
    int64_t dev = -1;
    char tag[HIST_TAG_MAX];
    CHECK(hist_row_tail("1796497630,87.33,73.64,25.4,14,1,1796497601,n\n", &dev, tag, sizeof(tag)) && dev == 1796497601 && strcmp(tag, "n") == 0,
          "хвост: восемь колонок — часы прибора и источник");
    CHECK(!hist_row_tail("1796497630,87.33,73.64,25.4,14,1\n", &dev, tag, sizeof(tag)) && dev == 0 && tag[0] == 0,
          "хвост: шесть колонок — хвоста нет");
    CHECK(!hist_row_tail("1796497630,87.33,73.64,25.4,14\n", &dev, tag, sizeof(tag)) && dev == 0, "хвост: пять колонок — хвоста нет");
    CHECK(hist_row_tail("-000003630,87.33,73.64,25.4,14,1,,p1a2b3c4d+3630\n", &dev, tag, sizeof(tag)) && dev == 0 &&
          strcmp(tag, "p1a2b3c4d+3630") == 0, "хвост: пустые часы прибора, метка p");
    CHECK(hist_row_tail("1796497630,87.33,73.64,25.4,14,1,1796497601,zz\n", &dev, tag, sizeof(tag)) && dev == 1796497601 && tag[0] == 0,
          "хвост: источник не по грамматике — пусто");
    CHECK(hist_row_tail("1796497630,87.33,73.64,25.4,14,1,1796497601,p1A2B3C4D+3630\n", &dev, tag, sizeof(tag)) && tag[0] == 0,
          "хвост: метка с заглавными hex — не по грамматике");
    CHECK(hist_row_tail("1796497630,87.33,73.64,25.4,14,1,1796497601,b\r\n", &dev, tag, sizeof(tag)) && strcmp(tag, "b") == 0,
          "хвост: перевод строки \\r\\n");
}

static void t_tag(void)
{
    char c = 0;
    uint32_t boot = 0;
    int64_t up = 0;
    CHECK(hist_tag_rel("p1a2b3c4d+3630", 14, &c, &boot, &up) && c == 'p' && boot == 0x1a2b3c4du && up == 3630, "метка: p, включение, секунда работы");
    CHECK(hist_tag_ok("r00c0ffee+0", 11) && hist_tag_ok("a", 1) && hist_tag_ok("c", 1), "метка: r с нулевой секундой, однобуквенные");
    CHECK(!hist_tag_ok("p1a2b3c4d3630", 13) && !hist_tag_ok("r1a2b3c4d+", 10) && !hist_tag_ok("xy", 2) && !hist_tag_ok("q1a2b3c4d+5", 11),
          "метка: без '+', без цифр, две буквы, чужая буква — не по грамматике");
    char t[HIST_TAG_MAX];
    hist_tag_rel_fmt(t, sizeof(t), 'p', 0x00c0ffeeu, 999999999999LL);
    CHECK(strcmp(t, "p00c0ffee+999999999999") == 0 && strlen(t) < HIST_TAG_MAX, "метка: самая длинная помещается в HIST_TAG_MAX");
}

static void t_import(void)
{
    char a[HIST_TAG_MAX] = "p1a2b3c4d+3630", b[HIST_TAG_MAX] = "r1a2b3c4d+3630", c[HIST_TAG_MAX] = "n", d[HIST_TAG_MAX] = "r1a2b3c4d+3630";
    hist_tag_import(a, -3630);
    hist_tag_import(b, 1796497630);
    hist_tag_import(c, 1796497630);
    hist_tag_import(d, -3630);
    CHECK(a[0] == 0 && strcmp(b, "r") == 0 && strcmp(c, "n") == 0 && d[0] == 0,
          "импорт: номера включений чужого файла убраны (p — пусто, r с реальной меткой — «r»), прочие источники как есть");
}

static void t_clock(void)
{
    setenv("TZ", "MSK-3", 1);
    tzset();
    CHECK(radex_s2000_epoch(0) == 946684800LL - 3 * 3600, "часы прибора: 2000-01-01 00:00:00 прибора в поясе MSK-3 = 946674000");
    struct tm tm = { 0 };
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = 11;
    tm.tm_mday = 6;
    tm.tm_hour = 12;
    time_t u = timegm(&tm);
    CHECK(radex_s2000_epoch((uint32_t)(u - 946684800)) == (int64_t)u - 3 * 3600,
          "часы прибора: 06.12.2026 12:00 на экране прибора = 09:00 UTC (как импорт выгрузки прибора, mktime)");
}

// /* Проверка строк: каждая строка резервной копии истории платы пересобирается hist_row_fmt без хвоста — байт в байт;
//    с хвостом — та же строка плюс две колонки, и разбор отдаёт хвост обратно. */
static void t_backup(void)
{
    const char *path = "/backups/radex_history_fixed_20260919.csv";
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("SKIP: %s нет (боевые образцы не смонтированы)\n", path);
        return;
    }
    char line[160], b[160], w[160];
    long rows = 0, same = 0, tail = 0;
    while (fgets(line, sizeof(line), f)) {
        long long ts;
        float v[4];
        unsigned n;
        if (sscanf(line, "%lld,%f,%f,%f,%f,%u", &ts, &v[0], &v[1], &v[2], &v[3], &n) != 6) continue;
        rows++;
        radon_arch_row_t r = { ts, v[0], v[1], v[2], v[3] };
        hist_row_fmt(b, sizeof(b), &r, n, NULL);
        if (strcmp(b, line) == 0) same++;
        hist_tail_t tl = { true, -120, "a" };
        hist_row_fmt(w, sizeof(w), &r, n, &tl);
        int64_t dev = 0;
        char tag[HIST_TAG_MAX];
        size_t l = strlen(line) - 1;
        if (strncmp(w, line, l) == 0 && hist_row_tail(w, &dev, tag, sizeof(tag)) && dev == ts + 120 && strcmp(tag, "a") == 0) tail++;
    }
    fclose(f);
    printf("боевые строки: %ld из %s\n", rows, path);
    CHECK(rows > 400 && same == rows, "боевые строки: без хвоста — байт в байт как в резервной копии платы");
    CHECK(rows > 400 && tail == rows, "боевые строки: с хвостом — та же строка плюс две колонки, хвост разбирается обратно");
}

// /*: строка истории всегда целая (radon_csv_write_row, rs_append_rows).
// : признак «записана без хвоста». */
static void t_fit(void)
{
    char a[128], b[128];
    bool cut = true;
    /* (1) обычная строка: как hist_row_fmt */
    radon_arch_row_t r = { 1796497630LL, 87.33f, 73.64f, 25.4f, 14.0f };
    hist_tail_t n = { true, 29, "n" };
    int ka = hist_row_fmt(a, sizeof(a), &r, 1u, &n);
    int kb = hist_row_fmt_fit(b, sizeof(b), &r, 1u, &n, &cut);
    bool cut_full = cut;
    CHECK(ka == kb && strcmp(a, b) == 0,
          "формат rc9 (P3-4): обычная строка — как hist_row_fmt, с хвостом");

    /* (2) длинная строка (импорт с абсурдными значениями): с хвостом > 127 знаков, без хвоста помещается */
    radon_arch_row_t big = { 1796497630LL, 1e38f, 1e38f, 25.4f, 14.0f };
    hist_tail_t pt = { true, -4000000000LL, "p1a2b3c4d+999999999999" };
    int kfull = hist_row_fmt(a, sizeof(a), &big, 4000000000u, &pt);
    char six[128];
    int k6 = hist_row_fmt(six, sizeof(six), &big, 4000000000u, NULL);
    cut = false;
    kb = hist_row_fmt_fit(b, sizeof(b), &big, 4000000000u, &pt, &cut);
    bool cut_big = cut;
    CHECK(kfull >= 128 && k6 < 128 && kb == k6 && strcmp(b, six) == 0 && b[kb - 1] == '\n',
          "формат rc9 (P3-4): с хвостом не помещается в 128 Б — шесть колонок, строка целая (с переводом строки)");

    /* (3) не помещается и без хвоста — 0 */
    char small[40];
    cut = true;
    kb = hist_row_fmt_fit(small, sizeof(small), &big, 4000000000u, &pt, &cut);
    bool cut_small = cut;
    CHECK(kb == 0,
          "формат rc9 (P3-4): не помещается и без хвоста — 0, строка не пишется");

    /* /* (4) Без хвоста (tl = NULL) — признака нет; cut = NULL допустим */
    cut = true;
    int k0 = hist_row_fmt_fit(b, sizeof(b), &r, 1u, NULL, &cut);
    bool cut_none = cut;
    int kn = hist_row_fmt_fit(b, sizeof(b), &big, 4000000000u, &pt, NULL);
    CHECK(!cut_full && cut_big && !cut_small && !cut_none && k0 > 0 && kn == k6,
          "формат rc10 (P3-2): признак «записана без хвоста» — только у укороченной строки; cut = NULL допустим");
}

// Уплотнение перечитывает строки с отрицательной меткой, разорвавшие группу, и пишет их после неё.
// Образец: три строки суток, две строки «-1,...», три строки тех же суток.
static bool neg_first(const char *line) { return line[0] == '-'; }

static void t_copy_neg(void)
{
    static const char *L[] = {
        "1796492274,73.33,239.70,25.1,13,1\n",
        "1796492874,69.33,239.68,25.2,13,1\n",
        "1796493474,86.67,239.67,25.2,13,1\n",
        "-1,83.33,239.65,25.2,13,1\n",
        "-1,72.00,239.64,25.3,14,1\n",
        "1796495876,94.00,239.61,25.6,14,1\n",
        "1796496476,68.67,239.59,25.6,14,1\n",
        "1796497076,56.00,239.57,25.4,14,1\n",
    };
    FILE *in = tmpfile();
    FILE *out = tmpfile();
    long off[9];
    off[0] = 0;
    for (int i = 0; i < 8; i++) {
        fputs(L[i], in);
        off[i + 1] = off[i] + (long)strlen(L[i]);
    }
    /* диапазон, как его запоминает уплотнение: от начала первой строки -1 до конца последней; читается уже строка 6 */
    fseek(in, off[6], SEEK_SET);
    long n1 = hist_copy_neg(in, off[3], off[5], out, neg_first);
    long pos1 = ftell(in);
    /* шире: от второй строки суток до седьмой — строки суток не копируются */
    long n2 = hist_copy_neg(in, off[1], off[7], out, neg_first);
    long pos2 = ftell(in);
    char got[256];
    rewind(out);
    size_t k = fread(got, 1, sizeof(got) - 1, out);
    got[k] = 0;
    char want[256];
    snprintf(want, sizeof(want), "%s%s%s%s", L[3], L[4], L[3], L[4]);
    CHECK(n1 == 2 && n2 == 2 && pos1 == off[6] && pos2 == off[6] && strcmp(got, want) == 0,
          "уплотнение rc10 (P3-1): строки с отрицательной меткой из диапазона — как есть и по порядку, строки суток — нет, позиция чтения восстановлена");
    long n3 = hist_copy_neg(in, off[0], off[3], out, neg_first);
    long n4 = hist_copy_neg(in, off[5], off[8] + 100, out, neg_first);
    CHECK(n3 == 0 && n4 == -1,
          "уплотнение rc10 (P3-1): диапазон без отрицательных — 0 строк; диапазон за концом файла — ошибка (-1)");
    fclose(in);
    fclose(out);
}

// Диапазон отложенных строк ts<0 внутри открытой группы — hist_neg_defer (уплотнение, radon_stats.c).
// Цикл группы: первая строка с меткой открывает группу, строки ts<0 внутри неё откладываются, после группы диапазон
// копируется hist_copy_neg.
// Образцы: четыре сочетания боевых строк выгрузки платы.
static const char *const NG_DAY[] = {
    "1796492274,73.33,239.70,25.1,13,1\n",
    "1796492874,69.33,239.68,25.2,13,1\n",
    "1796493474,86.67,239.67,25.2,13,1\n",
    "1796495876,94.00,239.61,25.6,14,1\n",
    "1796551193,101.33,238.21,24.8,15,1,1796551960,n\n",
    "1796551793,61.33,238.19,24.7,15,1,1796552561,n\n",
};
static const char *const NG_NEG[] = { "-1,83.33,239.65,25.2,13,1\n", "-1,72.00,239.64,25.3,14,1\n" };

// s — сочетание: 'd' — строка суток (по порядку из NG_DAY), '0'/'1' — строка NG_NEG. Возврат — 1, если на выходе ровно
// строки ts<0 образца, по одному разу и в порядке входа.
static int ng_case(const char *s)
{
    FILE *in = tmpfile(), *out = tmpfile();
    char want[512] = "";
    int di = 0;
    for (const char *p = s; *p; p++) {
        const char *l = *p == 'd' ? NG_DAY[di++ % 6] : NG_NEG[*p - '0'];
        fputs(l, in);
        if (*p != 'd') strcat(want, l);
    }
    rewind(in);
    long from = -1, to = -1;
    bool grp = false, err = false;
    char line[128];
    for (;;) {
        long at = ftell(in);
        if (!fgets(line, sizeof(line), in)) break;
        if (line[0] == '-' && grp) {
            if (!hist_neg_defer(&from, &to, at, ftell(in))) err = true;
            continue;
        }
        grp = true;
    }
    long n = from >= 0 ? hist_copy_neg(in, from, to, out, neg_first) : 0;
    char got[512];
    rewind(out);
    size_t k = fread(got, 1, sizeof(got) - 1, out);
    got[k] = 0;
    fclose(in);
    fclose(out);
    return !err && n >= 0 && strcmp(got, want) == 0;
}

static void t_neg_defer(void)
{
    static const char *const C[] = { "ddd01ddd", "dd0d", "d010d", "dd0dd1d" };
    int ok = 0;
    printf("  neg_defer образцы:");
    for (int i = 0; i < 4; i++) {
        int r = ng_case(C[i]);
        printf(" %s=%d", C[i], r);
        ok += r;
    }
    printf("\n");
    long f = -1, t = -1;
    bool bad = !hist_neg_defer(&f, &t, -1, 10) && f == -1 && t == 10;
    CHECK(ok == 4, "уплотнение rc11 (M4, M5): диапазон отложенных строк ts<0 — от первой до конца последней, на боевых строках 4 из 4");
    CHECK(bad, "уплотнение rc11: позиция не получена (ftell = -1) — ошибка, как ошибка чтения");
}
int main(void)
{
    t_fmt();
    t_tail();
    t_tag();
    t_import();
    t_clock();
    t_backup();
    t_fit();
    t_copy_neg();
    t_neg_defer();
    printf("test_hist_row: %d fail(s)\n", fails);
    return fails;
}
