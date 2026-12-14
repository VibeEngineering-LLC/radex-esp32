// Поведенческий хост-тест обработчиков выдачи истории. Тела handle_export_body, handle_history_range_body,
// ws_send_chunk, ws_assess_params (main/web_server.c) и rs_fix_tail, rs_last_row (main/radon_stats.c) извлекаются
// скриптом test/host/ws_extract.sh в ws_ext.inc / rs_ext.inc; здесь — заглушки httpd, NVS, кучи, fread и fopen
// (-Wl,--wrap=fopen: в том числе в main/hist_merge.c). Проверяется поведение (байты ответа, завершающий чанк, код
// возврата, выделения/освобождения, размер файла).
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <errno.h>
#include <math.h>
#include <sys/types.h>
#include <unistd.h>

/* ── типы и константы ESP-IDF ── */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define HTTPD_RESP_USE_STRLEN -1
#define MALLOC_CAP_SPIRAM 1
typedef struct { int dummy; } httpd_req_t;
typedef uint32_t nvs_handle_t;
#define NVS_READONLY 0

static const char *TAG = "web";

static void ws_log(const char *tag, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "LOGW %s: ", tag);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#define ESP_LOGW(tag, ...) ws_log(tag, __VA_ARGS__)

/* ── состояние стенда ── */
static const char *F_PATH;
static const char *QUERY;
static unsigned GEN;
static int GEN_BUMP;
static unsigned NC;
static unsigned FAILAT;
static unsigned GENAT;
static int END_SEEN;
static char *OUT;
static size_t OUTN, OUTCAP;
static size_t MAXCHUNK;
static int PS_OK, ML_OK;
static int ALLOCS, FREES;
static size_t MAXREAD;
static int CAP_READ;
static int RERR_OPEN;
static long RERR_BYTES;
static int OPENS;
static const char *FOPEN_FAIL_PATH;
static int FOPEN_FAIL_NTH, FOPEN_FAIL_ERR, FOPEN_PATH_N;   /* отказ только N-го открытия пути (0 — каждого), errno (0 — EACCES) */
static int NVS_OPEN_OK;
static int HTTP_STATUS;   /* код, выставленный обработчиком: 404 (httpd_resp_send_404) или из httpd_resp_set_status; 0 — не выставлен */
static int MOUNT_ERR;     /* esp_err_t отказа монтирования хранилища (0 — смонтировано) */
static int32_t NV_CRL, NV_UD;
static int8_t NV_RESTR;

static void reset(void)
{
    free(OUT);
    F_PATH = 0; QUERY = 0;
    GEN = 0; GEN_BUMP = 0;
    NC = 0; FAILAT = 0; GENAT = 0;
    END_SEEN = 0;
    OUT = 0; OUTN = 0; OUTCAP = 0;
    MAXCHUNK = 0;
    PS_OK = 1; ML_OK = 1;
    ALLOCS = 0; FREES = 0;
    MAXREAD = 0; CAP_READ = 0;
    RERR_OPEN = 0; RERR_BYTES = 0; OPENS = 0;
    FOPEN_FAIL_PATH = 0; FOPEN_FAIL_NTH = 0; FOPEN_FAIL_ERR = 0; FOPEN_PATH_N = 0;
    NVS_OPEN_OK = 0;
    NV_CRL = 0; NV_UD = 0; NV_RESTR = 0;
    HTTP_STATUS = 0; MOUNT_ERR = 0;
}

/* ── заглушки httpd ── */
static esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *b, ssize_t n)
{
    (void)r;
    NC++;
    if (GENAT && NC >= GENAT) GEN_BUMP = 1;
    if (FAILAT && NC >= FAILAT) return ESP_FAIL;
    if (!b) { END_SEEN = 1; return ESP_OK; }
    size_t m = n < 0 ? strlen(b) : (size_t)n;
    if (OUTN + m > OUTCAP) {
        size_t nc = OUTCAP ? OUTCAP : 256;
        while (nc < OUTN + m) nc *= 2;
        char *p = realloc(OUT, nc);
        if (!p) return ESP_FAIL;
        OUT = p; OUTCAP = nc;
    }
    memcpy(OUT + OUTN, b, m);
    OUTN += m;
    if (m > MAXCHUNK) MAXCHUNK = m;
    return ESP_OK;
}

static inline esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, ssize_t n)
{
    (void)r;
    httpd_resp_send_chunk(r, b, n);
    return httpd_resp_send_chunk(r, 0, 0);
}

static inline esp_err_t httpd_resp_send_404(httpd_req_t *r)
{ (void)r; HTTP_STATUS = 404; return ESP_OK; }

static inline esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s)
{ (void)r; HTTP_STATUS = atoi(s); return ESP_OK; }

static inline int radon_stats_mount_error(void)
{ return MOUNT_ERR; }

static inline esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t)
{ (void)r; (void)t; return ESP_OK; }

static inline esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v)
{ (void)r; (void)k; (void)v; return ESP_OK; }

static inline void extract_prefix(httpd_req_t *r, char *p, size_t n)
{ (void)r; (void)n; p[0] = 0; }

static inline esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t n)
{
    (void)r;
    if (!QUERY) return ESP_FAIL;
    snprintf(buf, n, "%s", QUERY);
    return ESP_OK;
}

static inline esp_err_t httpd_query_key_value(const char *q, const char *key, char *val, size_t n)
{
    size_t klen = strlen(key);
    const char *p = q;
    for (;;) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p && *p != '&' && i < n - 1) val[i++] = *p++;
            val[i] = 0;
            return ESP_OK;
        }
        const char *amp = strchr(p, '&');
        if (!amp) return ESP_FAIL;
        p = amp + 1;
    }
}

/* ── куча / NVS ── */
static inline void *heap_caps_malloc(size_t n, int caps)
{
    (void)caps;
    if (!PS_OK) return NULL;
    ALLOCS++;
    return malloc(n);
}

static inline esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)ns; (void)mode;
    if (!NVS_OPEN_OK) return ESP_FAIL;
    *h = 1;
    return ESP_OK;
}

static inline esp_err_t nvs_get_i32(nvs_handle_t h, const char *key, int32_t *out)
{
    (void)h;
    if (strcmp(key, "crl") == 0) { *out = NV_CRL; return ESP_OK; }
    if (strcmp(key, "ud")  == 0) { *out = NV_UD;  return ESP_OK; }
    return ESP_FAIL;
}

static inline esp_err_t nvs_get_i8(nvs_handle_t h, const char *key, int8_t *out)
{
    (void)h;
    if (strcmp(key, "restr") == 0) { *out = NV_RESTR; return ESP_OK; }
    return ESP_FAIL;
}

static inline void nvs_close(nvs_handle_t h)
{ (void)h; }

/* ── перехват fread + включение заголовков ── */
static size_t ws_fread(void *b, size_t s, size_t n, FILE *f)
{
    if (s * n > MAXREAD) MAXREAD = s * n;
    if (CAP_READ && s == 1 && n > 1024) n = 1024;
    return fread(b, s, n, f);
}
#define fread(b, s, n, f) ws_fread(b, s, n, f)
#include "hist_out.h"
#include "hist_merge.h"
#undef fread

/* ── заглушки radon_stats (после include radon_stats.h) ── */
uint32_t radon_stats_generation(void)
{ return GEN + (GEN_BUMP ? 1u : 0u); }

const char *radon_stats_file(void)
{ return F_PATH; }

FILE *radon_stats_hist_fopen(const char *path)   /* Э2.6: BLE-ветка — обычный fopen (перехватывается --wrap=fopen) */
{ return fopen(path ? path : F_PATH, "r"); }

const char *radon_stats_csv_header(void)
{ return "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n"; }

bool radon_csv_parse(const char *line, radon_row_t *out)
{
    memset(out, 0, sizeof(*out));
    long long ts;
    float r = NAN, ra = NAN, t = NAN, h = NAN;
    unsigned w = 1;
    int k = sscanf(line, "%lld,%f,%f,%f,%f,%u", &ts, &r, &ra, &t, &h, &w);
    if (k < 2) return false;
    out->ts = (time_t)ts;
    out->radon = r;
    out->radon_avg = ra;
    out->temp = t;
    out->hum = h;
    out->w = (k < 6 || w == 0) ? 1 : w;
    return true;
}

/* ── перехват fopen (линк --wrap=fopen) ── */
static FILE *RR;
static long RLEFT;

static ssize_t rr_read(void *c, char *b, size_t n)
{
    (void)c;
    if (RLEFT <= 0) { errno = EIO; return -1; }
    if (n > (size_t)RLEFT) n = (size_t)RLEFT;
    size_t g = fread(b, 1, n, RR);
    RLEFT -= (long)g;
    return (ssize_t)g;
}

static int rr_close(void *c)
{
    (void)c;
    fclose(RR);
    return 0;
}

FILE *__real_fopen(const char *p, const char *m);
int __real_fclose(FILE *f);

/* Учёт открытых кодом прошивки файлов (-Wl,--wrap=fclose). Отслеживаются только потоки, выданные __wrap_fopen; потоки
   помощников теста (__real_fopen) и внутренний поток rr_close не считаются. */
static FILE *LIVE_F[32];
static int LIVE;

static FILE *live_add(FILE *f)
{
    if (f) for (int i = 0; i < 32; i++) if (!LIVE_F[i]) { LIVE_F[i] = f; LIVE++; break; }
    return f;
}

int __wrap_fclose(FILE *f)
{
    for (int i = 0; i < 32; i++) if (f && LIVE_F[i] == f) { LIVE_F[i] = NULL; LIVE--; break; }
    return __real_fclose(f);
}

FILE *__wrap_fopen(const char *p, const char *m)
{
    OPENS++;
    if (FOPEN_FAIL_PATH && strcmp(p, FOPEN_FAIL_PATH) == 0 && (++FOPEN_PATH_N == FOPEN_FAIL_NTH || !FOPEN_FAIL_NTH)) {
        errno = FOPEN_FAIL_ERR ? FOPEN_FAIL_ERR : EACCES;
        return NULL;
    }
    if (RERR_OPEN && OPENS == RERR_OPEN) {
        RR = __real_fopen(p, m);
        if (!RR) return NULL;
        RLEFT = RERR_BYTES;
        cookie_io_functions_t io = { .read = rr_read, .write = NULL, .seek = NULL, .close = rr_close };
        return live_add(fopencookie(NULL, "r", io));
    }
    return live_add(__real_fopen(p, m));
}

/* ── тела прошивки (malloc/free учитываются) ── */
#define malloc(n) (ML_OK ? (ALLOCS++, malloc(n)) : NULL)
#define free(p)   (FREES++, free(p))
#include "ws_ext.inc"
#undef malloc
#undef free
#include "rs_ext.inc"

/* ── проверка ── */
static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
    else         { printf("ok: %s\n", msg); } \
} while (0)

/* ── помощники ── */
static int out_has(const char *s)
{
    size_t sl = strlen(s);
    if (sl > OUTN) return 0;
    return memmem(OUT, OUTN, s, sl) != NULL;
}

static void wfile(const char *path, const char *s, size_t n)
{
    FILE *f = __real_fopen(path, "wb");
    if (f) { fwrite(s, 1, n, f); fclose(f); }
}

static char *rfile(const char *path, size_t *n)
{
    FILE *f = __real_fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = 0;
    *n = rd;
    return buf;
}

static char *csv_build(const char *hdr, int n, long long base_ts, int big) {
    size_t cap = strlen(hdr) + (size_t)n * 64;
    char *s = malloc(cap);
    if (!s) return NULL;
    size_t off = strlen(hdr);
    memcpy(s, hdr, off);
    for (int i = 0; i < n; i++) {
        long long ts = base_ts + (long long)i * 3600;
        double v = big ? (50.0 + (i * 37 % 400) / 3.0) : (100.0 + i * 12.5);
        int w = snprintf(s + off, cap - off, "%lld,%.2f,%.2f,24.0,50,1,0,r\n", ts, v, v);
        if (w < 0) { free(s); return NULL; }
        off += (size_t)w;
    }
    return s;
}

int main(void) {
    /* --- файлы данных --- */
    {
        char *s = csv_build("time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n", 3, 1788463052LL, 0);
        if (s) { wfile("/tmp/two_small.csv", s, strlen(s)); free(s); }
    }
    {
        char *s = csv_build("time,radon,radon_avg,temp,hum,n\n", 2500, 1788463052LL, 1);
        if (s) { wfile("/tmp/two_big.csv", s, strlen(s)); free(s); }
    }

    httpd_req_t req = {0};

    /* ожидаемое тело выгрузки two_big: канонический заголовок + файл после первого '\n' */
    const char *canon = "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n";
    size_t exp_len = 0;
    char *expected = NULL;
    {
        size_t fn = 0;
        char *fd = rfile("/tmp/two_big.csv", &fn);
        if (fd) {
            const char *nl = memchr(fd, '\n', fn);
            if (nl && nl + 1 <= fd + fn) {
                size_t after = fn - (size_t)(nl - fd) - 1;
                exp_len = strlen(canon) + after;
                expected = malloc(exp_len);
                if (expected) {
                    memcpy(expected, canon, strlen(canon));
                    if (after > 0) memcpy(expected + strlen(canon), nl + 1, after);
                }
            }
            free(fd);
        }
    }

    /* 1. три режима памяти */
    {
        int body_ok = 1, heap_ok = 1, maxread_ok = 1;
        int modes[3][3] = {{1,1,0},{0,1,0},{0,0,1}};
        for (int m = 0; m < 3; m++) {
            reset();
            F_PATH = "/tmp/two_big.csv";
            PS_OK = modes[m][0];
            ML_OK = modes[m][1];
            CAP_READ = modes[m][2];
            esp_err_t rc = handle_export_body(&req, GEN);
            if (!(rc == ESP_OK && END_SEEN && expected && OUTN == exp_len
                  && memcmp(OUT, expected, exp_len) == 0)) body_ok = 0;
            if (m < 2) { if (!(ALLOCS == 1 && FREES == 1)) heap_ok = 0; }
            else {
                if (!(ALLOCS == 0 && FREES == 0)) heap_ok = 0;
                if (!(MAXREAD <= 1024)) maxread_ok = 0;
            }
        }
        CHECK(body_ok, "выгрузка через обработчик: три режима памяти — байты как в файле (заголовок канонический), завершающий чанк");
        CHECK(heap_ok, "выгрузка через обработчик: буфер блока освобождён — выделений столько же, сколько освобождений (PSRAM, malloc, запасной)");
        CHECK(maxread_ok, "выгрузка через обработчик: запасной статический буфер 1 КиБ — чтение не больше 1024 Б за раз");
    }

    /* 2. смена поколения */
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        GENAT = 1;
        esp_err_t rc = handle_export_body(&req, GEN);
        CHECK(rc != ESP_OK && !END_SEEN, "выгрузка: смена поколения во время отдачи — ESP_FAIL, без завершающего чанка");
    }

    /* 3. график max=1000 */
    unsigned nok = 0;
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=1000";
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc == ESP_OK && END_SEEN && OUTN > 9
              && memcmp(OUT, "{\"total\":", 9) == 0
              && out_has("],\"n\":") && OUT[OUTN - 1] == '}',
              "график через обработчик: весь файл — JSON закрыт, завершающий чанк");
        nok = NC;
        printf("  график max=1000: вызовов отправки %u\n", nok);
    }

    /* 4. FAILAT=1 */
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=1000";
        FAILAT = 1;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC == 1 && !END_SEEN, "график: отказ отправки — ESP_FAIL, после отказа ни одной отправки");
    }

    /* 5. FAILAT=nok-1 */
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=1000";
        FAILAT = nok - 1;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(nok > 2 && rc != ESP_OK && NC == nok - 1 && !END_SEEN,
              "график: отказ отправки хвоста JSON — ESP_FAIL, завершающий чанк не отправляется");
    }

    /* 6. ошибка чтения в первом проходе */
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=300";
        RERR_OPEN = 1;
        RERR_BYTES = 20000;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC == 0, "график: ошибка чтения в первом проходе — ESP_FAIL, ни одной отправки");
    }

    /* 7. ошибка чтения во втором проходе */
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=300";
        RERR_OPEN = 2;
        RERR_BYTES = 20000;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && !END_SEEN && !out_has("],\"n\":"),
              "график: ошибка чтения во втором проходе — ESP_FAIL, JSON не закрыт, без завершающего чанка");
    }

    /* opt2 (П-6): смена поколения в графике — ответ ≤1 КиБ: ни байта; ответ длиннее: незакрытый JSON */
    {
        reset();
        F_PATH = "/tmp/two_small.csv";
        QUERY = "max=50";
        GEN_BUMP = 1;   /* поколение сменилось до сверки; gen0 = GEN */
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC == 0, "график: смена поколения, ответ ≤1 КиБ — ESP_FAIL, не отправлено ни байта (соединение закрывается)");
    }
    {
        reset();
        F_PATH = "/tmp/two_big.csv";
        QUERY = "max=1000";
        GENAT = 1;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC >= 1 && !END_SEEN && !out_has("],\"n\":"), "график: смена поколения, ответ длиннее 1 КиБ — ESP_FAIL, JSON не закрыт, без завершающего чанка");
    }

    /* Ошибка чтения в начале файла и в середине — до первой строки интервала / до первой точки (порчи R2, R5) */
    size_t big_n = 0; char *bd = rfile("/tmp/two_big.csv", &big_n); if (bd) free(bd);
    long mid = (long)(big_n / 2);
    char from_q[64]; snprintf(from_q, sizeof(from_q), "from=%lld&max=300", 1788463052LL + 2000LL * 3600LL);

    {
        reset(); F_PATH = "/tmp/two_big.csv"; QUERY = "max=300"; RERR_OPEN = 1; RERR_BYTES = 0;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC == 0, "график: ошибка чтения в первом проходе на смещении 0 — ESP_FAIL, ни одной отправки");
    }
    {
        reset(); F_PATH = "/tmp/two_big.csv"; QUERY = from_q; RERR_OPEN = 1; RERR_BYTES = mid;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && NC == 0, "график: ошибка чтения в первом проходе в середине файла, до первой строки интервала — ESP_FAIL, ни одной отправки");
    }
    {
        reset(); F_PATH = "/tmp/two_big.csv"; QUERY = "max=300"; RERR_OPEN = 2; RERR_BYTES = 0;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && !END_SEEN && !out_has("],\"n\":"), "график: ошибка чтения во втором проходе на смещении 0 — ESP_FAIL, JSON не закрыт, без завершающего чанка");
    }
    {
        reset(); F_PATH = "/tmp/two_big.csv"; QUERY = from_q; RERR_OPEN = 2; RERR_BYTES = mid;
        esp_err_t rc = handle_history_range_body(&req, GEN);
        CHECK(rc != ESP_OK && !END_SEEN && !out_has("],\"n\":"), "график: ошибка чтения во втором проходе в середине файла, до первой точки — ESP_FAIL, JSON не закрыт, без завершающего чанка");
    }
    /* Каждый файл, открытый обработчиками в случаях 1–7г, закрыт (порчи R9, R10) */
    {
        printf("  незакрытых файлов после обработчиков: %d\n", LIVE);
        CHECK(LIVE == 0, "файлы истории: всё, что открыли обработчики выгрузки и графика, закрыто (fopen = fclose), в том числе на путях ошибок");
    }
    /* 8. файл есть, но не открылся */
    {
        char *s = csv_build("time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n", 3, 1788463052LL, 0);
        if (s) { wfile("/tmp/two_tail.csv", s, strlen(s)); free(s); }
        reset();
        FOPEN_FAIL_PATH = "/tmp/two_tail.csv";
        char tb[128]; size_t got = 0; long sz = 0;
        int r = hist_tail_read("/tmp/two_tail.csv", tb, sizeof(tb), &got, &sz);
        bool fx = rs_fix_tail("/tmp/two_tail.csv");
        CHECK(r == -1 && !fx, "хвост файла: файл есть, но не открылся — ошибка (-1), починка хвоста отказывает");
    }

    /* 9. оборванная строка отсечена */
    {
        char *a = csv_build("time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n", 6, 1788463052LL, 0);
        if (a) {
            size_t alen = strlen(a);
            const char *frag = "1788999999,12.5";
            size_t fl = strlen(frag);
            char *full = malloc(alen + fl);
            if (full) {
                memcpy(full, a, alen);
                memcpy(full + alen, frag, fl);
                wfile("/tmp/two_fix.csv", full, alen + fl);
                free(full);
            }
            reset();
            bool ok = rs_fix_tail("/tmp/two_fix.csv");
            size_t n = 0;
            char *data = rfile("/tmp/two_fix.csv", &n);
            CHECK(ok && n == alen && data && memcmp(data, a, alen) == 0,
                  "хвост файла: оборванная строка отсечена — файл короче ровно на обрывок, остальное на месте");
            if (data) free(data);
            free(a);
        }
    }

    /* 10. последняя строка two_small */
    {
        reset();
        int64_t ts = 0; float v = 0;
        bool b1 = rs_last_row("/tmp/two_small.csv", &ts, &v);
        CHECK(b1 && ts == 1788470252 && fabsf(v - 125.0f) < 0.01f,
              "последняя строка: короткий файл — метка и значение последней строки");
    }

    /* 11. окно 256 Б посреди строки */
    {
        char *buf = malloc(567);
        if (buf) {
            size_t off = 0;
            memcpy(buf, "time,radon\n", 11); off += 11;
            memset(buf + off, 'x', 300); off += 300;
            memcpy(buf + off, "1700000123,7.50,", 16); off += 16;
            memset(buf + off, '0', 239); off += 239;
            buf[off++] = '\n';
            wfile("/tmp/two_cut.csv", buf, off);
            free(buf);
        }
        reset();
        int64_t ts = 0; float v = 0;
        bool b2 = rs_last_row("/tmp/two_cut.csv", &ts, &v);
        CHECK(!b2, "последняя строка: окно 256 Б начинается посреди строки — обрезанная строка не принимается");
    }

    /* 12. NVS доступно */
    {
        reset();
        NVS_OPEN_OK = 1; NV_CRL = 150; NV_UD = 25; NV_RESTR = 1;
        int32_t crl = 0, ud = 0; int8_t restr = 0;
        ws_assess_params(&crl, &ud, &restr);
        CHECK(crl == 150 && ud == 25 && restr == 1,
              "параметры оценки: значения из NVS (crl, ud, restr) доходят до вызывающего");
    }

    /* 13. NVS недоступно */
    {
        reset();
        NVS_OPEN_OK = 0;
        int32_t crl = 0, ud = 0; int8_t restr = 0;
        ws_assess_params(&crl, &ud, &restr);
        CHECK(crl == 200 && ud == 30 && restr == 0,
              "параметры оценки: NVS недоступно — дефолты 200/30/0");
    }

    /* 14. выгрузка и график: отказ открытия не выдаётся за «пусто»; 404 и пустой график — только при подтверждённом ENOENT */
    {
        remove("/tmp/two_absent_v145.csv");
        reset(); F_PATH = "/tmp/two_absent_v145.csv";
        handle_export_body(&req, GEN);
        CHECK(HTTP_STATUS == 404 && out_has("история пока пуста"), "выгрузка: файла нет (ENOENT) — 404, история пока пуста");
        reset(); F_PATH = "/tmp/two_small.csv"; FOPEN_FAIL_PATH = "/tmp/two_small.csv";
        handle_export_body(&req, GEN);
        CHECK(HTTP_STATUS == 503 && !out_has("time,radon"), "выгрузка: файл есть, но не открылся (EACCES) — 503, не 404 и не «пусто»");
        reset(); F_PATH = "/tmp/two_absent_v145.csv"; MOUNT_ERR = -1;
        handle_export_body(&req, GEN);
        CHECK(HTTP_STATUS == 503, "выгрузка: хранилище не смонтировано — 503 даже при ENOENT");
        reset(); F_PATH = "/tmp/two_absent_v145.csv";
        handle_history_range_body(&req, GEN);
        CHECK(HTTP_STATUS != 503 && out_has("\"points\":[]"), "график: файла нет (ENOENT) — пустой ответ 200");
        reset(); F_PATH = "/tmp/two_small.csv"; FOPEN_FAIL_PATH = "/tmp/two_small.csv";
        handle_history_range_body(&req, GEN);
        CHECK(HTTP_STATUS == 503 && out_has("storage_unavailable") && !out_has("\"points\":[]"), "график: файл не открылся — 503, не пустой график");
        reset(); F_PATH = "/tmp/two_absent_v145.csv"; MOUNT_ERR = -1;
        handle_history_range_body(&req, GEN);
        CHECK(HTTP_STATUS == 503, "график: хранилище не смонтировано — 503");
        /* второй проход графика: файл открылся для подсчёта строк, повторное открытие отказало */
        reset();
        F_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_NTH = 2;
        handle_history_range_body(&req, GEN);
        CHECK(FOPEN_PATH_N == 2 && HTTP_STATUS == 503 &&
              out_has("{\"error\":\"storage_unavailable\"}") &&
              !out_has("\"points\""),
              "график: второе открытие отказало (EACCES) — 503 storage_unavailable, не пустой график");
        reset();
        F_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_NTH = 2;
        FOPEN_FAIL_ERR = ENOENT;
        MOUNT_ERR = -1;
        handle_history_range_body(&req, GEN);
        CHECK(FOPEN_PATH_N == 2 && HTTP_STATUS == 503,
              "график: второе открытие ENOENT при несмонтированном хранилище — 503");
        reset();
        F_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_PATH = "/tmp/two_small.csv";
        FOPEN_FAIL_NTH = 2;
        FOPEN_FAIL_ERR = ENOENT;
        handle_history_range_body(&req, GEN);
        CHECK(FOPEN_PATH_N == 2 && HTTP_STATUS != 503 &&
              out_has("\"points\":[]"),
              "график: второе открытие ENOENT (файл убран) — пустой ответ 200");
    }

    reset();
    if (expected) free(expected);
    printf("test_ws_out: %d fail(s)\n", fails);
    return fails;
}
