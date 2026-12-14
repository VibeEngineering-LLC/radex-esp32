// Проверка исходников v1.14.5 там, где поведение на хосте не собрать (код с ESP-IDF): завершение записи, монтирование, отказ открытия.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[r] = 0;
    return b;
}

/* тело функции: от сигнатуры до парной закрывающей скобки (скобок в строках и комментариях проверяемых функций нет) */
static char *body(const char *src, const char *sig)
{
    const char *p = src ? strstr(src, sig) : NULL;
    while (p) {   /* прототип (после сигнатуры «;») пропускается — нужно определение */
        const char *e = p + strlen(sig);
        while (*e == ' ' || *e == '\r' || *e == '\n') e++;
        if (*e != ';') break;
        p = strstr(p + 1, sig);
    }
    if (!p) return NULL;
    p = strchr(p, '{');
    if (!p) return NULL;
    int depth = 0;
    const char *q = p;
    for (; *q; q++) {
        if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) break;
    }
    if (!*q) return NULL;
    size_t n = (size_t)(q - p + 1);
    char *b = malloc(n + 1);
    memcpy(b, p, n);
    b[n] = 0;
    return b;
}

static int has(const char *b, const char *tok) { return b && strstr(b, tok) != NULL; }
static int count(const char *b, const char *tok)
{
    int n = 0;
    for (const char *p = b ? strstr(b, tok) : NULL; p; p = strstr(p + 1, tok)) n++;
    return n;
}

int main(void)
{
    char *r = slurp("main/radon_stats.c");
    char *ws = slurp("main/web_server.c");
    char *vt = slurp("version.txt");

    CHECK(r && ws && vt, "исходники прочитаны (запуск из каталога firmware-idf)");
    if (!r || !ws || !vt) return 1;

    /* 1. Голый fclose дескрипторов записи */
    {
        static const char *names[] = {"f_out", "fout", "s_import_f", "f_tmp", "f_snap", "tfp", "m->f"};
        char buf[48];
        int n = 0;
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            snprintf(buf, sizeof(buf), "fclose(%s)", names[i]);
            n += count(r, buf);
        }
        CHECK(n == 0, "запись на SPIFFS: дескрипторы записи закрываются общей функцией, голого fclose нет");
    }

    /* 2. Дозапись */
    char *ap = body(r, "static bool rs_append_rows(const char *path, const radon_arch_row_t *rows, uint32_t n, const hist_tail_t *tl)");
    CHECK(has(ap, "fsg_close_write(f)") && !has(ap, "fclose("),
          "дозапись: запись завершается fsg_close_write, один путь закрытия");

    /* 3. Правка на месте */
    char *pt = body(r, "static bool rs_rb_patch(void *ctx, const hist_rb_patch_t *p, int n)");
    const char *a = pt ? strstr(pt, "fsync(fd)") : NULL;
    const char *b = pt ? strstr(pt, "close(fd)") : NULL;
    CHECK(a && b && a < b, "правка на месте: fsync(fd) стоит до close(fd)");

    /* 4. Слияние */
    char *mf = body(r, "static bool mrg_finish(void *c, uint64_t bytes)");
    CHECK(has(mf, "fsg_close_write(m->f)"), "слияние: завершение записи через fsg_close_write");

    /* 5. fs_guard.h */
    CHECK(has(r, "#include \"fs_guard.h\""), "radon_stats.c подключает fs_guard.h");

    /* 6. Монтирование: форматирование выключено в конфигурации */
    char *in = body(r, "bool radon_stats_init(void) {");
    CHECK(has(in, ".format_if_mount_failed = false") && count(in, "format_if_mount_failed = true") == 1,
          "монтирование: форматирование при отказе выключено в конфигурации");

    /* 7. Монтирование: форматирование только после проверки стёртости */
    const char *pb = in ? strstr(in, "rs_part_blank(\"storage\")") : NULL;
    const char *pf = in ? strstr(in, "conf.format_if_mount_failed = true") : NULL;
    CHECK(pb && pf && pb < pf,
          "монтирование: форматирование включается только после проверки, что раздел стёрт целиком");

    /* 8. Плата без истории */
    CHECK(has(in, "s_mount_err = (int)ret") && has(r, "int radon_stats_mount_error(void)")
          && has(r, "\\\"error\\\":\\\"mount_failed\\\""),
          "плата без истории: причина отказа монтирования сохранена и отдаётся в /api/stats");

    /* 9. Скан истории */
    char *hs = body(r, "int radon_stats_hist_scan(const char *path, int64_t lo, int64_t hi, hist_pt_t *out, uint32_t max, bool *truncated,");
    CHECK(has(hs, "open_err == ENOENT ? 0 : -1"),
          "скан истории: отказ открытия — ошибка (-1), «пусто» только при ENOENT");

    /* 10. Список замеров */
    char *tl = body(r, "static int radon_stats_tests_list_json_locked(char *buf, size_t len) {");
    CHECK(has(tl, "errno == ENOENT") && has(tl, "if (!d) return -1;"),
          "список замеров: отказ открытия каталога или файла — ошибка, не молчаливый пропуск");

    /* 11. Статистика */
    char *ag = body(r, "static const hist_agg_t *rs_agg_get(time_t t_from, time_t t_to)");
    CHECK(has(ag, "s_agg_open_err = errno;")
          && has(r, "rs_agg_faulty() ? \"read_failed\" : \"\""),
          "статистика: отказ чтения истории отличается от пустой истории (error read_failed, ok false)");

    /* 12. Очередь записи */
    char *hw = slurp("main/hist_wr.h");
    CHECK(hw && has(hw, "retry_runs++")
          && !has(hw, "for (uint32_t i = 0; i < st->qn; i++) hist_wr_lose(st, &st->q[i]);"),
          "очередь записи: в конце обслуживания точки не списываются");

    /* 13. Версия */
    CHECK(strncmp(vt, "v1.14.6", 7) == 0, "версия прошивки v1.14.6 (version.txt)");

    printf("test_v145_gate: %d fail(s)\n", fails);
    return fails;
}
