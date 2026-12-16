// Поведенческий хост-тест main/radon_stats.c (v1.14.5): модуль собирается целиком (#include "radon_stats.c"),
// ESP-IDF/FreeRTOS/NVS — заглушки test/host/stubs/idf_stubs.h, ввод-вывод настоящий (каталог /data контейнера),
// отказы — -Wl,--wrap=fopen,fsync. Каждый сценарий проверяет результат исполнения кода прошивки, а не текст исходника.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <setjmp.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "idf_stubs.h"
/* NVS-блоб "astart" (выбор начала оценки) в этом тесте хранится по-настоящему */
static char t_ast_blob[64];
static size_t t_ast_len;
static esp_err_t t_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    if (strcmp(key, "astart") != 0 || t_ast_len == 0) return nvs_get_blob(h, key, out, len);
    memcpy(out, t_ast_blob, t_ast_len); *len = t_ast_len; return ESP_OK;
}
static esp_err_t t_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len) {
    if (strcmp(key, "astart") != 0 || len > sizeof t_ast_blob) return nvs_set_blob(h, key, v, len);
    memcpy(t_ast_blob, v, len); t_ast_len = len; return ESP_OK;
}
#define nvs_get_blob t_get_blob
#define nvs_set_blob t_set_blob
#include "radon_stats.c"
#include <time.h>

/* === Внешние функции, нужные прошивке === */

net_time_source_t net_time_source(void) { return TIME_SRC_NONE; }
bool ota_verify_pending(void) { return false; }

/* === Внедрение отказов: wrap fopen / fsync === */

static const char *T_FAIL_PATH;
static int T_FAIL_NTH, T_FAIL_N, T_FAIL_ERR;
static const char *T_RERR_PATH;
static long T_RERR_BYTES;
static int T_DIRTY_ERRNO;
static int T_FSYNC_ERR;
static int T_FSYNCS;

FILE *__real_fopen(const char *p, const char *m);
int __real_fsync(int fd);

typedef struct { FILE *f; long left; } t_rr_t;

static ssize_t t_rr_read(void *c, char *b, size_t n)
{
    t_rr_t *t = (t_rr_t *)c;
    if (t->left <= 0) { errno = EIO; return -1; }
    size_t want = n < (size_t)t->left ? n : (size_t)t->left;
    size_t got = fread(b, 1, want, t->f);
    t->left -= (long)got;
    return (ssize_t)got;
}

static int t_rr_close(void *c)
{
    t_rr_t *t = (t_rr_t *)c;
    fclose(t->f);
    free(t);
    return 0;
}

FILE *__wrap_fopen(const char *p, const char *m)
{
    /* 1. отказ на N-й попытке */
    if (T_FAIL_PATH && strcmp(p, T_FAIL_PATH) == 0) {
        T_FAIL_N++;
        if (T_FAIL_NTH == 0 || T_FAIL_N == T_FAIL_NTH) {
            errno = T_FAIL_ERR ? T_FAIL_ERR : EIO;
            return NULL;
        }
    }
    /* 2. поток чтения с ограничением байтов */
    if (T_RERR_PATH && strcmp(p, T_RERR_PATH) == 0 && m[0] == 'r') {
        FILE *rf = __real_fopen(p, m);
        if (!rf) return NULL;
        t_rr_t *c = malloc(sizeof *c);
        if (!c) { fclose(rf); return NULL; }
        c->f = rf;
        c->left = T_RERR_BYTES;
        cookie_io_functions_t io = { .read = t_rr_read, .write = NULL,
                                     .seek = NULL, .close = t_rr_close };
        FILE *f = fopencookie((void *)c, "r", io);
        if (!f) { fclose(rf); free(c); }
        return f;
    }
    /* 3. обычный open, возможно с подменой errno */
    FILE *f = __real_fopen(p, m);
    if (f && T_DIRTY_ERRNO) errno = T_DIRTY_ERRNO;
    return f;
}

int __wrap_fsync(int fd)
{
    T_FSYNCS++;
    if (T_FSYNC_ERR) { errno = T_FSYNC_ERR; return -1; }
    return __real_fsync(fd);
}

/* === Вспомогательные функции === */

static int fails;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
    else         { printf("ok: %s\n", msg); } \
} while (0)

static void t_wipe(void)
{
    struct stat so;
    if (stat("/data_off", &so) == 0) rename("/data_off", "/data");   /* остался от сценария списка замеров */
    mkdir("/data", 0777);
    mkdir("/data", 0777);
    DIR *d = opendir("/data");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char path[8 + sizeof e->d_name];
        snprintf(path, sizeof path, "/data/%s", e->d_name);
        if (e->d_type == DT_DIR) rmdir(path);
        else unlink(path);
    }
    closedir(d);
}

static void t_write(const char *path, const char *text)
{
    FILE *f = __real_fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static long t_read(const char *path, char *buf, size_t cap)
{
    FILE *f = __real_fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    return (long)n;
}

static bool t_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static long t_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long)st.st_size;
}

static void t_row(char *out, size_t cap, long long ts)
{
    snprintf(out, cap, "%lld,12.50,12.00,20.0,40.0,1\n", ts);
}

static long long T0;

static void t_reset(void)
{
    t_wipe();
    T_FAIL_PATH = NULL; T_FAIL_NTH = T_FAIL_N = T_FAIL_ERR = 0;
    T_RERR_PATH = NULL; T_RERR_BYTES = 0;
    T_DIRTY_ERRNO = 0; T_FSYNC_ERR = 0; T_FSYNCS = 0;
    stub_log_clear(); stub_nvs_clear();
    STUB_REG_RET = ESP_OK; STUB_REG_RET_FMT = ESP_OK; STUB_REG_CALLS = 0;
    memset(STUB_REG_FMT, 0, sizeof STUB_REG_FMT);
    STUB_PART_PRESENT = true; STUB_PART_SIZE = 4096; STUB_PART_DIRTY = -1;
    STUB_FS_TOTAL = 1048576; STUB_FS_USED = 102400;
    STUB_NWAIT = 0; STUB_WAIT_LIMIT = 0; STUB_WAIT_HOOK = NULL;
    mounted = true; s_mount_err = 0; s_agg_open_err = 0; s_agg_ok = false;
    filename = "/data/radon.csv";
    memset(&s_wr, 0, sizeof s_wr); s_wr_errno = 0; s_wr_task = NULL;
    if (s_import_f) { fclose(s_import_f); s_import_f = NULL; }
    s_import_rows = 0;
}

static void t_hist(int nrows, long long first, long long step)
{
    size_t sz = (size_t)nrows * 64 + 128;
    char *buf = malloc(sz);
    if (!buf) abort();
    int len = (int)strlen(RADON_CSV_HEADER);
    memcpy(buf, RADON_CSV_HEADER, len);
    buf[len] = '\0';
    for (int i = 0; i < nrows; i++) {
        int n = snprintf(buf + len, sz - (size_t)len, "%lld,12.50,12.00,20.0,40.0,1\n",
                         first + (long long)i * step);
        if (n > 0) len += n;
    }
    t_write(filename, buf);
    free(buf);
}

/* === Сценарии === */

/* 1. Стёрт ли раздел */
static void t_part_blank(void)
{
    t_reset();
    CHECK(rs_part_blank("storage"), "раздел: все байты 0xFF — стёрт");
    STUB_PART_DIRTY = 4095;
    CHECK(!rs_part_blank("storage"), "раздел: не-0xFF байт в последнем блоке — не стёрт");
    STUB_PART_DIRTY = 0;
    CHECK(!rs_part_blank("storage"), "раздел: не-0xFF байт в первом блоке — не стёрт");
    STUB_PART_DIRTY = -1; STUB_PART_PRESENT = false;
    CHECK(!rs_part_blank("storage"), "раздела нет — не считается стёртым");
}

/* 2. Инициализация: отказ монтирования */
static void t_init_mount(void)
{
    char b[8192];
    /* a) отказ, раздел с данными */
    t_reset(); mounted = false; STUB_REG_RET = ESP_ERR_NOT_FOUND; STUB_PART_DIRTY = 100;
    bool r = radon_stats_init();
    CHECK(!r && STUB_REG_CALLS == 1 && !STUB_REG_FMT[0],
          "отказ монтирования, раздел с данными: один вызов без форматирования");
    CHECK(radon_stats_mount_error() == ESP_ERR_NOT_FOUND, "отказ монтирования: код сохранён");
    int n = radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(n > 0 && strstr(b, "\"ok\":false") &&
          strstr(b, "\"error\":\"mount_failed\"") && strstr(b, "\"esp_err\":261"),
          "/api/stats: mount_failed и esp_err 261");

    /* b) отказ, раздела нет */
    t_reset(); mounted = false; STUB_REG_RET = ESP_ERR_NOT_FOUND; STUB_PART_PRESENT = false;
    r = radon_stats_init();
    CHECK(!r && STUB_REG_CALLS == 1 && !STUB_REG_FMT[0],
          "отказ монтирования, раздела нет: без форматирования");

    /* c) отказ, раздел стёрт — второй вызов с форматированием */
    t_reset(); mounted = false; STUB_REG_RET = ESP_ERR_NOT_FOUND; STUB_REG_RET_FMT = ESP_OK;
    r = radon_stats_init();
    CHECK(r && STUB_REG_CALLS == 2 && !STUB_REG_FMT[0] && STUB_REG_FMT[1] &&
          radon_stats_mount_error() == 0,
          "отказ монтирования, раздел стёрт: второй вызов с форматированием, смонтировано");
}

/* 3. Заголовок новой истории */
static void t_init_header(void)
{
    char b[8192];
    t_reset(); mounted = false; T_FSYNC_ERR = EIO;
    bool r = radon_stats_init();
    CHECK(r && t_exists("/data/radon.csv") &&
          stub_log_has("Заголовок /data/radon.csv не подтверждён"),
          "старт: заголовок новой истории подтверждается (fsync), отказ виден в журнале");

    t_reset(); mounted = false; r = radon_stats_init();
    t_read("/data/radon.csv", b, sizeof b);
    CHECK(r && strcmp(b, RADON_CSV_HEADER) == 0 && !stub_log_has("не подтверждён"),
          "старт: новая история — заголовок");
}

/* 4. Перенос заголовка из старой истории */
static void t_migrate(void)
{
    char b[8192];
    const char *old = "time,radon,radon_avg,temp,hum\n";
    char text[256];
    size_t len = strlen(old);
    memcpy(text, old, len);
    t_row(text + len, sizeof(text) - len, 1750000000LL);

    t_reset(); mounted = false; t_write(filename, text);
    T_FSYNC_ERR = EIO; radon_stats_init(); T_FSYNC_ERR = 0;
    t_read(filename, b, sizeof b);
    CHECK(strncmp(b, old, strlen(old)) == 0 && stub_log_has("перенос заголовка не удался"),
          "перенос заголовка: запись не подтверждена — файл истории прежний");

    t_reset(); mounted = false; t_write(filename, text);
    radon_stats_init();
    t_read(filename, b, sizeof b);
    CHECK(strncmp(b, RADON_CSV_HEADER, strlen(RADON_CSV_HEADER)) == 0,
          "перенос заголовка: без отказа — канонический");
}

/* 5. /api/stats */
static void t_stats(void)
{
    char b[8192];
    int n;

    /* a) файла нет — хранилище исправно */
    t_reset();
    n = radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(n > 0 && strstr(b, "\"ok\":true") && strstr(b, "\"error\":\"\""),
          "/api/stats: файла нет (ENOENT) — хранилище исправно, ошибки нет");

    /* b) история не открылась (ENOTDIR) */
    t_reset(); t_write("/data/nd", "x"); filename = "/data/nd/radon.csv";
    n = radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(n > 0 && strstr(b, "\"ok\":false") &&
          strstr(b, "\"error\":\"read_failed\"") && strstr(b, "\"errno\":20"),
          "/api/stats: история не открылась (ENOTDIR) — ok:false, read_failed, errno 20");

    /* c) ошибка чтения заголовка */
    t_reset(); t_hist(1, T0, 600); T_RERR_PATH = filename; T_RERR_BYTES = 0;
    n = radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(n > 0 && strstr(b, "\"ok\":false") &&
          strstr(b, "\"error\":\"read_failed\"") && strstr(b, "\"errno\":5"),
          "/api/stats: ошибка чтения заголовка — ok:false, errno 5 (EIO)");

    /* d) история читается */
    t_reset(); t_hist(2, T0, 600);
    n = radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(n > 0 && strstr(b, "\"storage\":{\"ok\":true,\"bytes\":") != NULL,
          "/api/stats: история читается — полный ответ");
}

/* 6. hist_write JSON */
static void t_hist_write_json(void)
{
    t_reset(); s_wr.retry_runs = 7;
    char b[1024] = "{\"x\":1}";
    int n = rs_hist_write_json(b, sizeof b, (int)strlen(b));
    CHECK(n > 7 && strstr(b, "\"retry_runs\":7,") != NULL,
          "/api/stats: hist_write.retry_runs");
}

/* 7. Дозапись строк */
static void t_append(void)
{
    char b[8192];
    radon_arch_row_t row = { (int64_t)(T0 + 600), 15.0f, 14.0f, 21.0f, 41.0f };
    hist_tail_t tl = { false, 0, "" };

    /* a) fsync отказал — дозапись не подтверждена */
    t_reset(); t_hist(1, T0, 600);
    T_FSYNC_ERR = ENOSPC; T_DIRTY_ERRNO = EBADF; errno = 0;
    bool ok = rs_append_rows(filename, &row, 1, &tl);
    int e = errno;
    CHECK(!ok, "дозапись: fsync отказал — дозапись не подтверждена");
    CHECK(e == ENOSPC, "дозапись: errno — первая ошибка записи, а не след починки хвоста");

    /* b) живая точка: отказ записи */
    t_reset(); t_hist(1, T0, 600);
    hist_wr_item_t it = rs_item((time_t)(T0 + 1200), 0, 16.0f, 15.0f, 21.0f, 41.0f);
    T_FSYNC_ERR = ENOSPC; T_DIRTY_ERRNO = EBADF;
    int r = rs_wr_write(NULL, &it);
    CHECK(r == HIST_WR_FAIL && s_wr_errno == ENOSPC,
          "живая точка: отказ записи, last_errno = ENOSPC");

    /* c) без отказа — строка в файле */
    t_reset(); t_hist(1, T0, 600);
    ok = rs_append_rows(filename, &row, 1, &tl);
    t_read(filename, b, sizeof b);
    char want[32];
    snprintf(want, sizeof want, "%lld,", (long long)(T0 + 600));
    CHECK(ok && strstr(b, want) != NULL, "дозапись: без отказа — строка в файле");
}

/* 8. Чтение истории (scan) */
static void t_hist_scan(void)
{
    hist_pt_t pts[16]; bool tr; radon_hist_scan_t sc;

    /* a) файла нет */
    t_reset();
    CHECK(radon_stats_hist_scan(NULL, 0, INT64_MAX, pts, 16, &tr, &sc, NULL, NULL) == 0,
          "чтение истории: файла нет (ENOENT) — пусто, 0");

    /* b) не открылась (ENOTDIR) */
    t_reset(); t_write("/data/nd", "x");
    CHECK(radon_stats_hist_scan("/data/nd/radon.csv", 0, INT64_MAX, pts, 16, &tr, &sc,
          NULL, NULL) == -1,
          "чтение истории: не открылась (ENOTDIR) — ошибка, -1");

    /* c) файл есть, fopen отказал */
    t_reset(); t_hist(1, T0, 600); T_FAIL_PATH = filename; T_FAIL_ERR = EIO; errno = ENOENT;
    CHECK(radon_stats_hist_scan(NULL, 0, INT64_MAX, pts, 16, &tr, &sc, NULL, NULL) == -1,
          "чтение истории: файл есть, fopen отказал (EIO) — ошибка, хотя errno до вызова ENOENT");

    /* d) две строки */
    t_reset(); t_hist(2, T0, 600);
    CHECK(radon_stats_hist_scan(NULL, 0, INT64_MAX, pts, 16, &tr, &sc, NULL, NULL) == 2,
          "чтение истории: две строки");
}

/* 9. Задача записи (повторы) */
static void t_wr_hook(int k)
{
    if (k == 2) T_FAIL_PATH = NULL;
    if (k == 3) {
        s_wr.q[s_wr.qn++] = rs_item((time_t)(T0 + 1200), 0, 16.0f, 15.0f, 21.0f, 41.0f);
        T_FAIL_PATH = filename;
    }
}

static void t_wr_task_test(void)
{
    char b[8192];
    t_reset(); t_hist(1, T0, 600);
    s_wr.q[0] = rs_item((time_t)(T0 + 600), 0, 15.0f, 14.0f, 21.0f, 41.0f);
    s_wr.qn = 1;
    T_FAIL_PATH = filename; T_FAIL_ERR = EACCES;
    STUB_WAIT_HOOK = t_wr_hook; STUB_WAIT_LIMIT = 5;

    if (setjmp(STUB_JB) == 0) rs_wr_task(NULL);

    STUB_WAIT_LIMIT = 0; STUB_WAIT_HOOK = NULL; T_FAIL_PATH = NULL;
    TickType_t *w = STUB_WAITS;

    CHECK(STUB_NWAIT == 6, "задача записи: шесть ожиданий");
    CHECK(w[0] != portMAX_DELAY && w[0] == pdMS_TO_TICKS(60000),
          "задача записи: очередь не пуста — пробуждение по таймеру 60 с");
    CHECK(w[1] == pdMS_TO_TICKS(60000) && w[2] == pdMS_TO_TICKS(120000),
          "задача записи: пауза повтора растёт (60 -> 120 с)");
    CHECK(w[3] == portMAX_DELAY, "задача записи: очередь пуста — ожидание без таймера");
    CHECK(w[4] == pdMS_TO_TICKS(60000) && w[5] == pdMS_TO_TICKS(120000),
          "задача записи: после записи пауза снова с 60 с");

    t_read(filename, b, sizeof b);
    char want[32];
    snprintf(want, sizeof want, "%lld,", T0 + 600);
    CHECK(strstr(b, want) != NULL, "задача записи: отложенная точка записана повтором");
}

/* 10. Правка на месте (rb_patch) */
static void t_rb_patch_test(void)
{
    rs_rb_ctx_t c = { NULL, 0 };
    t_reset(); t_hist(1, T0, 600);
    T_FSYNCS = 0;
    bool ok = rs_rb_patch(&c, NULL, 0);
    CHECK(ok && T_FSYNCS >= 1, "правка на месте: fsync до close, подтверждена");

    T_FSYNC_ERR = EIO;
    CHECK(!rs_rb_patch(&c, NULL, 0), "правка на месте: fsync отказал — не подтверждена");
}

/* 11. Новый замер */
static void t_start_test(void)
{
    t_reset(); T_FSYNC_ERR = EIO;
    bool r = radon_stats_start_test();
    T_FSYNC_ERR = 0;
    CHECK(r && stub_log_has("заголовок файла замера") && stub_log_has("не подтверждён"),
          "новый замер: заголовок файла замера подтверждается, отказ в журнале");
}

/* 12. Список замеров */
static void t_tests_list(void)
{
    char b[8192];
    char path[64];
    snprintf(path, sizeof path, "/data/test_%lld.csv", 1750000000LL);
    char text[256];
    memcpy(text, RADON_CSV_HEADER, strlen(RADON_CSV_HEADER));
    size_t len = strlen(RADON_CSV_HEADER);
    t_row(text + len, sizeof(text) - len, 1750000000LL);
    int n;

    /* a) каталог не открылся */
    t_reset(); rename("/data", "/data_off");
    n = radon_stats_tests_list_json(b, sizeof b);
    rename("/data_off", "/data");
    CHECK(n == -1, "список замеров: каталог не открылся — отказ, а не пустой список");

    /* b) файл замера не открылся (EIO) */
    t_reset(); t_write(path, text); T_FAIL_PATH = path; T_FAIL_ERR = EIO;
    n = radon_stats_tests_list_json(b, sizeof b);
    CHECK(n == -1, "список замеров: файл замера не открылся (EIO) — отказ");

    /* c) файл убран (ENOENT) — пропущен */
    t_reset(); t_write(path, text); T_FAIL_PATH = path; T_FAIL_ERR = ENOENT;
    n = radon_stats_tests_list_json(b, sizeof b);
    CHECK(n > 0 && strstr(b, "1750000000") == NULL,
          "список замеров: файл убран (ENOENT) — пропущен");

    /* d) файл в списке */
    t_reset(); t_write(path, text);
    n = radon_stats_tests_list_json(b, sizeof b);
    CHECK(n > 0 && strstr(b, "1750000000") != NULL, "список замеров: файл в списке");
}

/* 13. Уплотнение */
static void t_compact_test(void)
{
    char before[8192], after[8192];
    int r;

    /* a) запись не подтверждена */
    t_reset(); t_hist(3, T0, 600);
    t_read(filename, before, sizeof before);
    T_FSYNC_ERR = ENOSPC;
    r = radon_stats_compact(30, 365);
    T_FSYNC_ERR = 0;
    t_read(filename, after, sizeof after);
    CHECK(r == -1 && strcmp(before, after) == 0 && !t_exists("/data/radon_c.csv"),
          "уплотнение: запись не подтверждена — история не тронута, временного файла нет");

    /* b) пустая история */
    t_reset(); t_write(filename, ""); T_FSYNCS = 0;
    r = radon_stats_compact(30, 365);
    CHECK(r == -1 && T_FSYNCS >= 1 && !t_exists("/data/radon_c.csv"),
          "уплотнение: пустая история — временный файл закрыт через fsync и удалён");

    /* c) ошибка чтения */
    t_reset(); t_hist(3, T0, 600);
    T_RERR_PATH = filename; T_RERR_BYTES = (long)strlen(RADON_CSV_HEADER) + 5;
    T_FSYNCS = 0;
    r = radon_stats_compact(30, 365);
    CHECK(r == -1 && T_FSYNCS >= 1 && !t_exists("/data/radon_c.csv"),
          "уплотнение: ошибка чтения — временный файл закрыт через fsync и удалён");

    /* d) без отказа */
    t_reset(); t_hist(3, T0, 600);
    r = radon_stats_compact(30, 365);
    CHECK(r >= 0, "уплотнение: без отказа — выполнено");
}

/* 14. Импорт */
static void t_import_test(void)
{
    char b[8192];
    char line[64];
    t_row(line, sizeof line, T0 + 600);
    char before[8192], after[8192];
    char tf[64];
    snprintf(tf, sizeof tf, "/data/test_%lld.csv", T0 + 600);
    bool b1; int r;

    /* a) запись временного файла не подтверждена */
    t_reset(); t_hist(1, T0, 600);
    t_read(filename, before, sizeof before);
    b1 = radon_stats_import_begin();
    radon_stats_import_line(line);
    T_FSYNC_ERR = EIO;
    r = radon_stats_import_commit();
    T_FSYNC_ERR = 0;
    t_read(filename, after, sizeof after);
    CHECK(b1 && r == -1 && strcmp(before, after) == 0 && !t_exists("/data/radon_imp.csv"),
          "импорт: запись временного файла не подтверждена — история не тронута");

    /* b) импорт в замер: запись не подтверждена */
    t_reset();
    b1 = radon_stats_import_begin();
    radon_stats_import_line(line);
    T_FSYNC_ERR = EIO;
    int rows = -1;
    time_t f = radon_stats_import_commit_as_test(&rows);
    T_FSYNC_ERR = 0;
    CHECK(b1 && f == 0 && !t_exists(tf) && !t_exists("/data/radon_imp.csv"),
          "импорт в замер: запись не подтверждена — файла замера нет");

    /* c) отмена — файл закрыт через fsync и удалён */
    t_reset();
    b1 = radon_stats_import_begin();
    radon_stats_import_line(line);
    T_FSYNCS = 0;
    radon_stats_import_abort();
    CHECK(b1 && T_FSYNCS >= 1 && !t_exists("/data/radon_imp.csv"),
          "импорт: отмена — файл закрыт через fsync и удалён");

    /* d) без отказа — одна строка */
    t_reset(); t_hist(1, T0, 600);
    b1 = radon_stats_import_begin();
    radon_stats_import_line(line);
    r = radon_stats_import_commit();
    CHECK(b1 && r == 1, "импорт: без отказа — одна строка принята");
}

/* 15. Имя замера */
static void t_label(void)
{
    char b[8192];
    const char *lf = "/data/labels.csv";
    bool r;

    t_reset(); t_write(lf, "1750000000,old\n");
    T_FSYNC_ERR = EIO;
    r = radon_stats_test_label_set(1750000000, "new");
    T_FSYNC_ERR = 0;
    t_read(lf, b, sizeof b);
    CHECK(!r && strcmp(b, "1750000000,old\n") == 0,
          "имя замера: запись не подтверждена — реестр имён прежний");

    t_reset(); t_write(lf, "1750000000,old\n");
    r = radon_stats_test_label_set(1750000000, "new");
    t_read(lf, b, sizeof b);
    CHECK(r && strcmp(b, "1750000000,new\n") == 0, "имя замера: без отказа — заменено");
}

/* 16. Снимок замера */
static void t_snapshot(void)
{
    char tf[64];
    snprintf(tf, sizeof tf, "/data/test_%lld.csv", T0);
    uint32_t pts = 99;
    time_t s;

    t_reset(); stub_nvs_set("tstart", T0); t_hist(2, T0 + 60, 60);
    T_FSYNC_ERR = EIO;
    s = radon_stats_test_snapshot(&pts);
    T_FSYNC_ERR = 0;
    CHECK(s == 0 && !t_exists(tf), "снимок замера: запись не подтверждена — файла замера нет");

    t_reset(); stub_nvs_set("tstart", T0); t_hist(2, T0 + 60, 60);
    s = radon_stats_test_snapshot(&pts);
    CHECK(s == (time_t)T0 && pts == 2 && t_exists(tf),
          "снимок замера: без отказа — две записи");
}

/* 17. Слияние (mrg) */
static void t_mrg(void)
{
    rs_mrg_t m;
    bool ok;

    /* a) запись не подтверждена */
    t_reset(); memset(&m, 0, sizeof m);
    snprintf(m.fam.wip, sizeof m.fam.wip, "/data/mrg_main.wip");
    snprintf(m.fam.neu, sizeof m.fam.neu, "/data/mrg_main.new");
    m.f = fopen(m.fam.wip, "w");
    fputs("abc", m.f);
    T_FSYNC_ERR = EIO;
    ok = mrg_finish(&m, 3);
    T_FSYNC_ERR = 0;
    CHECK(!ok && m.f == NULL && !t_exists("/data/mrg_main.new"),
          "слияние: запись не подтверждена — .new не создан");

    /* b) без отказа */
    t_reset(); memset(&m, 0, sizeof m);
    snprintf(m.fam.wip, sizeof m.fam.wip, "/data/mrg_main.wip");
    snprintf(m.fam.neu, sizeof m.fam.neu, "/data/mrg_main.new");
    m.f = fopen(m.fam.wip, "w");
    fputs("abc", m.f);
    ok = mrg_finish(&m, 3);
    CHECK(ok && t_exists("/data/mrg_main.new"), "слияние: без отказа — .new");

    /* c) отмена */
    t_reset(); memset(&m, 0, sizeof m);
    snprintf(m.fam.wip, sizeof m.fam.wip, "/data/mrg_main.wip");
    snprintf(m.fam.neu, sizeof m.fam.neu, "/data/mrg_main.new");
    m.f = fopen(m.fam.wip, "w");
    fputs("abc", m.f);
    T_FSYNCS = 0;
    mrg_abort(&m);
    CHECK(m.f == NULL && T_FSYNCS >= 1 && !t_exists("/data/mrg_main.wip"),
          "слияние: отмена — файл закрыт через fsync и удалён");
}

/* 18. Прореживание */
static void t_thin(void)
{
    long sz;

    /* a) запись временного файла не подтверждена */
    t_reset(); t_hist(8000, T0 - 8000LL * 600, 600);
    sz = t_size(filename);
    STUB_FS_TOTAL = 4194304;
    STUB_FS_USED = STUB_FS_TOTAL - ((size_t)sz / 2 + 100000);
    T_FSYNC_ERR = EIO;
    radon_stats_add(time(NULL), 0, 50.0f, 45.0f, 22.0f, 40.0f);
    T_FSYNC_ERR = 0;
    CHECK(stub_log_has("Прореживание не удалось") && !stub_log_has("Прорежено") &&
          !t_exists("/data/radon_temp.csv") && t_size(filename) >= sz,
          "прореживание: запись временного файла не подтверждена — история не тронута");

    /* b) без отказа */
    t_reset(); t_hist(8000, T0 - 8000LL * 600, 600);
    sz = t_size(filename);
    STUB_FS_TOTAL = 4194304;
    STUB_FS_USED = STUB_FS_TOTAL - ((size_t)sz / 2 + 100000);
    radon_stats_add(time(NULL), 0, 50.0f, 45.0f, 22.0f, 40.0f);
    CHECK(stub_log_has("Прорежено") && t_size(filename) < sz,
          "прореживание: без отказа — история прорежена");
}

/* Тест сеанса прибора: история, device-override, сброс, поздний старт, явный замер пользователя */
static void t_dev_session(void)
{
    char b[8192];
    char want[96];

    /* 1 — история, dev_session не задан */
    t_reset();
    t_hist(20, T0, 60);
    radon_stats_set_dev_session(0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(want, sizeof want, "\"test\":{\"start\":%lld,", (long long)T0);
    CHECK(strstr(b, want) != NULL, "hist: start==T0");
    CHECK(strstr(b, "\"source\":\"history\"") != NULL, "hist: source==history");

    /* 2 — device-сеанс задан */
    radon_stats_set_dev_session(T0 + 600);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(want, sizeof want, "\"test\":{\"start\":%lld,", (long long)(T0 + 600));
    CHECK(strstr(b, want) != NULL, "dev: start==T0+600");
    CHECK(strstr(b, "\"source\":\"device\"") != NULL, "dev: source==device");
    CHECK(radon_stats_test_start_eff() == (time_t)(T0 + 600), "dev: eff_start==T0+600");

    /* 3 — сброс на приборе: кэш не держит старое значение */
    radon_stats_set_dev_session(T0 + 900);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(want, sizeof want, "\"test\":{\"start\":%lld,", (long long)(T0 + 900));
    CHECK(strstr(b, want) != NULL, "reset: start==T0+900");

    /* 4 — сеанс начался после всех записей */
    radon_stats_set_dev_session(T0 + 3000);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(want, sizeof want, "\"test\":{\"start\":%lld,", (long long)(T0 + 3000));
    CHECK(strstr(b, want) != NULL, "late: start==T0+3000");
    CHECK(strstr(b, "\"source\":\"device\"") != NULL, "late: source==device");
    CHECK(radon_stats_test_start_eff() == (time_t)0, "late: eff_start==0");

    /* Сценарий 5: замера пользователя, начало = T0+600, источник device */
    radon_stats_set_dev_session(T0 + 600);
    CHECK(radon_stats_assess_start_set("s"), "user: выбор начала — сеанс");
    CHECK(radon_stats_start_test(), "user: start_test ok");
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);

    snprintf(want, sizeof want, "\"test\":{\"start\":%lld,", (long long)(T0 + 600));
    CHECK(strstr(b, want) != NULL, "user: start at dev session");
    CHECK(strstr(b, "\"source\":\"device\"") != NULL, "user: source device");
    CHECK(strstr(b, "\"explicit\":true") != NULL, "user: explicit true");
    CHECK(strstr(b, "\"c\":0.0,") == NULL, "user: c not zero");

    snprintf(want, sizeof want, "\"mstart\":%lld}", (long long)(T0 + 600));
    CHECK(strstr(b, want) == NULL, "user: no mstart set");
    CHECK(strstr(b, "\"mstart\":0}") == NULL, "user: no mstart zero");

    /* Сценарий 6: замер завершён, записи позже конца замера */
    CHECK(radon_stats_finish_test(), "done: finish_test ok");
    t_hist(20, T0 + 8000, 60);
    radon_stats_set_dev_session(T0 + 600);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);

    CHECK(strstr(b, "\"finished\":true") != NULL, "done: finished true");
    CHECK(strstr(b, "\"c\":0.0,") == NULL, "done: c not zero");
    snprintf(want, sizeof want, "\"start\":%lld,", (long long)(T0 + 8000));
    CHECK(strstr(b, want) != NULL, "done: start = first point");
    /* Сценарий 7: сессия устройства снята — прежнее поведение */
    radon_stats_set_dev_session(0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);

    CHECK(strstr(b, "\"choice\"") == NULL, "nodev: BLE не отдаёт выбор даты (оценка как в базе 7bfbea2)");
    CHECK(strstr(b, "\"source\":\"user\"") != NULL, "nodev: source user");

    /* Очистка состояния */
    radon_stats_set_dev_session(0);
    t_reset();
}
static void t_ble_days(void)
{
    radon_assess_t o;
    radon_assess_t p;
    float uv, kp;

    /* Сброс и подготовка истории: первая точка за 3 суток до T0 */
    t_reset();
    t_hist(100, T0 - 3 * 86400LL, 1800);

    /* Через историю с явной границей from: сутки считаются от from */
    radon_stats_assess_range((time_t)(T0 - 5 * 86400LL), 0, 200.0f, 0.3f, false, &o);
    CHECK(o.days == 4, "BLE сутки: при заданной границе from ожидалось 4 сутки");
    find_uv_kp(4, false, &uv, &kp);
    CHECK(o.uv == uv, "BLE сутки: коэффициент uv должен совпадать с таблицей для 4 суток");
    CHECK(o.kp == kp, "BLE сутки: коэффициент kp должен совпадать с таблицей для 4 суток");

    /* Тот же срок без границы: сутки считаются от первой точки */
    radon_stats_assess_range(0, 0, 200.0f, 0.3f, false, &o);
    CHECK(o.days == 2, "BLE сутки: без границы ожидалось 2 сутки от первой точки");

    /* Прямой путь итоговой функции с отметкой старта раньше первой точки */
    time_t first = (time_t)(T0 - 3 * 86400LL);
    time_t last = first + 99 * 1800;

    rs_assess_finish(&p, 100 * 12.5, 100, first, last,
                     (time_t)(T0 - 5 * 86400LL), 200.0f, 0.3f, false);
    CHECK(p.days == 4, "BLE сутки: rs_assess_finish с отметкой старта ожидалось 4 сутки");

    rs_assess_finish(&p, 100 * 12.5, 100, first, last,
                     0, 200.0f, 0.3f, false);
    CHECK(p.days == 2, "BLE сутки: rs_assess_finish без отметки старта ожидалось 2 сутки");

    /* Путь /api/stats: отметка старта «сейчас», история начинается на сутки позже отметки */
    char b[8192];
    t_reset();
    CHECK(radon_stats_start_test(), "BLE сутки: start_test");
    long long S = (long long)radon_stats_test_start();
    t_hist(100, S + 86400LL, 1800);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"days\":3") != NULL, "BLE сутки: /api/stats считает сутки от отметки старта (3), как база");
    t_reset();
}
static void t_ble_assess(void)
{
    char b[8192];
    char w[96];

    /* Сброс хранилища и состояний выбора */
    t_reset();
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    t_ast_len = 0;
    radon_stats_set_dev_session(0);

    /* История 5 суток: 240 точек, шаг 1800 с */
    t_hist(240, T0 - 5 * 86400LL, 1800);

    /* Оценка без запроса даты */
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"choice\"") == NULL, "BLE: поле choice не должно присутствовать");
    CHECK(strstr(b, "\"unset\"") == NULL, "BLE: поле unset не должно присутствовать");
    CHECK(strstr(b, "\"days\":4") != NULL, "BLE: оценка должна дать days=4");
    CHECK(strstr(b, "\"crit1\"") != NULL, "BLE: оценка посчитана без запроса даты");

    /* Выбор даты в BLE игнорируется */
    snprintf(w, sizeof w, "%lld", T0 - 86400LL);
    radon_stats_assess_start_set(w);
    s_ast_loaded = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"choice\"") == NULL, "BLE: после выбора даты поле choice не появляется");
    CHECK(strstr(b, "\"unset\"") == NULL, "BLE: после выбора даты поле unset не появляется");
    CHECK(strstr(b, "\"days\":4") != NULL, "BLE: после выбора даты days всё равно 4");

    /* Тот же срок на другом пути */
    radon_assess_t o;
    radon_stats_assess_range(0, 0, 200.0f, 0.3f, false, &o);
    CHECK(o.days == 4, "BLE: assess_range возвращает days=4");

    /* Очистка */
    radon_stats_set_dev_session(0);
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    t_ast_len = 0;
    t_reset();
}
#if CONFIG_RADEX_VARIANT_USB   /* rc15: выбор даты — только USB; тот же контракт проверяет test_rc15_usb.c, BLE — t_ble_assess */
static void t_assess_choice(void)
{
    char b[8192];
    char w[128];

    /* 0. инициализация: история, сеанс, NVS-состояние */
    t_reset();
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    t_ast_len = 0;
    t_hist(20, T0, 60);
    radon_stats_set_dev_session(T0 + 600);
    radon_stats_dev_session_seen(5, T0 + 600);

    /* 1. до выбора: verdict unset, choice none, критериев нет, средняя есть */
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "выбора нет: вопрос");
    CHECK(strstr(b, "\"crit1\"") == NULL, "выбора нет: оценка не считается");
    CHECK(strstr(b, "\"periods\":{\"d1\":{\"mean\"") != NULL, "выбора нет: средняя работает");

    /* 2. отклоняем невалидные аргументы */
    CHECK(!radon_stats_assess_start_set("abc"), "мусор не принят");
    CHECK(!radon_stats_assess_start_set("99999999999"), "дата из будущего не принята");

    /* 3. выбор сеанса: окно с T0+600 */
    CHECK(radon_stats_assess_start_set("s"), "сеанс: принят");
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"session\",\"choice_from\":%lld}", T0 + 600);
    CHECK(strstr(b, w) != NULL, "сеанс: окно с начала сеанса");
    snprintf(w, sizeof w, "\"test\":{\"start\":%lld,", T0 + 600);
    CHECK(strstr(b, w) != NULL, "сеанс: start");

    /* 4. выбор своей даты T0+900 */
    snprintf(w, sizeof w, "%lld", T0 + 900);
    CHECK(radon_stats_assess_start_set(w), "своя: принята");
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 900);
    CHECK(strstr(b, w) != NULL, "своя: дата");
    snprintf(w, sizeof w, "\"test\":{\"start\":%lld,", T0 + 900);
    CHECK(strstr(b, w) != NULL, "своя: окно с даты");

    /* 5. прибор отключён — выбор остаётся */
    radon_stats_set_dev_session(0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 900);
    CHECK(strstr(b, w) != NULL, "нет прибора: выбор жив");

    /* 6. перезагрузка платы: выбор восстанавливается из NVS */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 900);
    CHECK(strstr(b, w) != NULL, "перезагрузка: выбор из NVS");

    /* 7. прибор вернулся, начало не прочитано — выбор жив */
    radon_stats_dev_session_seen(5, 0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 900);
    CHECK(strstr(b, w) != NULL, "тот же сеанс без начала: выбор жив");

    /* 8. джиттер начала (+45 с) — выбор жив */
    radon_stats_dev_session_seen(5, T0 + 645);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 900);
    CHECK(strstr(b, w) != NULL, "джиттер начала: выбор жив");

    /* 9. сброс прибора: новый номер сеанса — выбор снят */
    radon_stats_dev_session_seen(6, 0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "сброс прибора: вопрос снова");

    /* 10. сброс сохранён в NVS: после перезагрузки снова unset */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast.mode = 2;
    s_ast.start = T0;
    s_ast_loaded = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "сброс прибора: сохранён в NVS");

    /* 11. тот же номер, но начало прыгнуло вперёд — выбор снят */
    radon_stats_set_dev_session(T0 + 600);
    radon_stats_dev_session_seen(6, T0 + 600);
    CHECK(radon_stats_assess_start_set("s"), "повторный выбор");
    radon_stats_dev_session_seen(6, T0 + 600 + 7 * 3600);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "скачок начала: вопрос снова");

    /* 12. BLE: сеанса нет — "s" недоступен; своя дата работает;
       первый poll привязывает, смена номера снимает выбор */
    t_reset();
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    t_ast_len = 0;
    t_hist(20, T0, 60);
    radon_stats_set_dev_session(0);
    CHECK(!radon_stats_assess_start_set("s"), "BLE: сеанса нет — вариант недоступен");
    snprintf(w, sizeof w, "%lld", T0 + 300);
    CHECK(radon_stats_assess_start_set(w), "BLE: своя дата");
    radon_stats_dev_session_seen(9, 0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T0 + 300);
    CHECK(strstr(b, w) != NULL, "BLE: первый номер сеанса привязывается, выбор жив");
    radon_stats_dev_session_seen(10, 0);
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "BLE: после привязки смена сеанса снимает");

    /* 13. финальная очистка */
    radon_stats_set_dev_session(0);
    memset(&s_ast, 0, sizeof s_ast);
    t_ast_len = 0;
    t_reset();
}
#endif   /* CONFIG_RADEX_VARIANT_USB */
/* === Точка входа === */

int main(void)
{
    T0 = (long long)time(NULL) - 7200;
    t_part_blank();
    t_init_mount();
    t_init_header();
    t_migrate();
    t_stats();
    t_hist_write_json();
    t_append();
    t_hist_scan();
    t_wr_task_test();
    t_rb_patch_test();
    t_start_test();
    t_tests_list();
    t_compact_test();
    t_import_test();
    t_label();
    t_snapshot();
    t_mrg();
    t_thin();
    t_dev_session();
#if CONFIG_RADEX_VARIANT_USB
    t_assess_choice();
#endif
    t_ble_days();
    t_ble_assess();
    t_reset();
    printf("test_rs_behav: %d fail(s)\n", fails);
    return fails;
}
