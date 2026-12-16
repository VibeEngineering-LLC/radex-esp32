#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <sys/types.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "xh.h"
#include "xlog.h"
#include "radon_stats.h"
#include "xh_it.h"

static const char *TAG = "xh";

static xhc_t s_c;
static SemaphoreHandle_t s_mx;

static xh_row_t *s_imp;
static uint32_t s_imp_n;
static bool s_imp_on;
static int64_t s_imp_first, s_imp_last;

static bool s_bulk;   /* В6: идёт пакет (загрузка, импорт, синхронизация) — строки сортируются один раз в конце */
#define XH_IMP_MAX 65536u

/* ── блокировка ── */
void xh_lock(void)
{
    if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY);
}
void xh_unlock(void)
{
    if (s_mx) xSemaphoreGive(s_mx);
}

/* ── init ── */
bool xh_init(void)
{
    if (s_mx == NULL) {
        s_mx = xSemaphoreCreateMutex();
        if (s_mx == NULL) {
            ESP_LOGE(TAG, "mutex alloc fail");
            return false;
        }
    }
    if (s_c.r != NULL) return true;

    uint32_t cap = XLOG_CAP;
    s_c.r = (xh_row_t *)heap_caps_malloc((size_t)cap * sizeof(xh_row_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_c.r == NULL) {
        cap /= 2;
        s_c.r = (xh_row_t *)heap_caps_malloc((size_t)cap * sizeof(xh_row_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_c.r == NULL) {
        s_c.cap = 0;
        ESP_LOGE(TAG, "PSRAM alloc fail cap=%u", (unsigned)cap);
        return false;
    }
    s_c.cap = cap;
    s_c.n = 0;
    ESP_LOGI(TAG, "cap=%u", (unsigned)cap);
    return true;
}

bool xh_ready(void) { return s_c.cap > 0; }
uint32_t xh_rows(void) { return s_c.n; }
uint32_t xh_cap(void) { return s_c.cap; }

void xh_clear(void)
{
    xh_lock();
    s_c.n = 0;
    s_c.pend = 0;   /* строки открытого пакета тоже отбрасываем: иначе xh_bulk_end вернёт неполную копию */
    xh_unlock();
    radon_stats_bump_generation();
}

void xh_load_rec(const uint8_t rec[32])
{
    xh_lock();
    if (s_bulk) xhc_bulk_rec(&s_c, rec);
    else xhc_load_rec(&s_c, rec);
    xh_unlock();
}

void xh_add_rec(const uint8_t rec[32])
{
    xh_lock();
    bool bulk = s_bulk;
    int r = bulk ? xhc_bulk_rec(&s_c, rec) : xhc_load_rec(&s_c, rec);
    xh_unlock();
    if (r == 0 && !bulk) radon_stats_bump_generation();
}

/* Пакеты не вкладываются: конец любого пакета упорядочивает всё накопленное, дальше строки идут вставкой. */
void xh_bulk_begin(void)
{
    xh_lock();
    s_bulk = true;
    xh_unlock();
}

void xh_bulk_end(void)
{
    xh_lock();
    s_bulk = false;
    uint32_t add = xhc_bulk_end(&s_c);
    xh_unlock();
    if (add > 0) radon_stats_bump_generation();
}
void xh_evict(void *u, const uint8_t *sec)
{
    (void)u;
    xh_lock();
    int removed = xhc_evict_sector(&s_c, sec);
    xh_unlock();
    if (removed > 0) radon_stats_bump_generation();
}

uint32_t xh_arch_min_ts(void)
{
    xh_lock();
    uint32_t res = 0;
    for (uint32_t i = 0; i < s_c.n; i++) {
        if (s_c.r[i].src == 'a') { res = s_c.r[i].ts; break; }
    }
    xh_unlock();
    return res;
}

bool xh_first_ge(int64_t ts, xh_row_t *out)
{
    xh_lock();
    bool ok = false;
    uint32_t v = (ts < 0) ? 0u : ((uint64_t)ts > 0xFFFFFFFFull ? UINT32_MAX : (uint32_t)ts);
    uint32_t i = xhc_lb(&s_c, v);
    if (i < s_c.n) { *out = s_c.r[i]; ok = true; }
    xh_unlock();
    return ok;
}

bool xh_last(xh_row_t *out)
{
    xh_lock();
    bool ok = false;
    if (s_c.n > 0) { *out = s_c.r[s_c.n - 1]; ok = true; }
    xh_unlock();
    return ok;
}

uint32_t xh_count(int64_t from, int64_t to)
{
    xh_lock();
    uint32_t cnt = 0;
    if (s_c.n > 0) {
        uint32_t lo = (from < 0) ? 0u : ((uint64_t)from > 0xFFFFFFFFull ? UINT32_MAX : (uint32_t)from);
        uint32_t hi = (to < 0) ? 0u : ((uint64_t)to > 0xFFFFFFFFull ? UINT32_MAX : (uint32_t)to);
        uint32_t i0 = xhc_lb(&s_c, lo);
        uint32_t i1 = xhc_ub(&s_c, hi);
        cnt = (i1 > i0) ? (i1 - i0) : 0;
    }
    xh_unlock();
    return cnt;
}

/* ── CSV stream ── */
typedef struct { xhs_t s; char line[160]; int len, off; } xh_cookie_t;

/* сигнатура — из esp_libc/platform_include/stdio.h (CONFIG_LIBC_PICOLIBC_NEWLIB_COMPATIBILITY) */
static int xh_read(void *ck, char *buf, int n)
{
    xh_cookie_t *c = (xh_cookie_t *)ck;
    if (n <= 0) return 0;

    if (c->off >= c->len) {
        xh_lock();
        c->len = xhs_next(&c->s, &s_c, radon_stats_generation(), c->line, sizeof c->line);
        c->off = 0;
        xh_unlock();
        if (c->len <= 0) return 0;
    }

    size_t rem = (size_t)(c->len - c->off);
    size_t cp = ((size_t)n < rem) ? (size_t)n : rem;
    memcpy(buf, c->line + c->off, cp);
    c->off += (int)cp;
    return (int)cp;
}

static int xh_close(void *ck)
{
    free(ck);
    return 0;
}

FILE *xh_open(int64_t from, int64_t to)
{
    if (!xh_ready()) { errno = ENOMEM; return NULL; }

    xh_cookie_t *c = (xh_cookie_t *)heap_caps_malloc(sizeof(*c), MALLOC_CAP_8BIT);
    if (c == NULL) { errno = ENOMEM; return NULL; }

    xhs_init(&c->s, from, to);
    c->len = 0;
    c->off = 0;

    FILE *f = funopen(c, xh_read, NULL, NULL, xh_close);
    if (f == NULL) {
        free(c);
        errno = ENOMEM;
        return NULL;
    }
    return f;
}

/* строки без CSV — для range/assess/stats (xh_it.h) */
bool xh_it_next(void *it, radon_row_t *out)
{
    xh_lock();
    const xh_row_t *p = xhs_row((xhs_t *)it, &s_c, radon_stats_generation());
    xh_row_t x = p ? *p : (xh_row_t){0};
    xh_unlock();
    if (p) xhc_to_row(&x, out);
    return p != NULL;
}

/* ── stats ── */
int xh_stats_json(char *buf, size_t n)
{
    xh_lock();
    uint32_t rows = s_c.n;
    uint32_t cap = s_c.cap;
    uint32_t amin = 0;
    for (uint32_t i = 0; i < s_c.n; i++) {
        if (s_c.r[i].src == 'a') { amin = s_c.r[i].ts; break; }
    }
    xh_unlock();
    return snprintf(buf, n, "\"xh_rows\":%u,\"xh_cap\":%u,\"arch_min_ts\":%u", (unsigned)rows, (unsigned)cap, (unsigned)amin);
}

/* ── import ── */
static uint32_t s_imp_want;      /* сколько строк commit собирался записать */
static bool s_imp_partial;       /* commit остановился на отказе записи: записана только часть */

bool xh_imp_partial(uint32_t *want) { if (want) *want = s_imp_want; return s_imp_partial; }

bool xh_imp_begin(void)
{
    if (s_imp_on) return false;
    s_imp_partial = false;
    s_imp_want = 0;
    s_imp = (xh_row_t *)heap_caps_malloc((size_t)XH_IMP_MAX * sizeof(xh_row_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_imp == NULL) {
        ESP_LOGE(TAG, "imp PSRAM alloc fail");
        return false;
    }
    s_imp_n = 0;
    s_imp_first = 0;
    s_imp_last = 0;
    s_imp_on = true;
    return true;
}

bool xh_imp_active(void) { return s_imp_on; }
uint32_t xh_imp_staged(void) { return s_imp_on ? s_imp_n : 0; }

void xh_imp_abort(void)
{
    free(s_imp);
    s_imp = NULL;
    s_imp_n = 0;
    s_imp_on = false;
}

bool xh_imp_add(int64_t ts, float radon, float avg, float temp, float hum)
{
    if (!s_imp_on) return false;

    if (ts < 1700000000LL || ts > 0x7FFFFFFFLL) return true; /* игнор; верхняя граница — int32 записи журнала (xlog_imp_t.ts) */

    if (s_imp_n == 0) { s_imp_first = ts; s_imp_last = ts; }
    else {
        if (ts < s_imp_first) s_imp_first = ts;
        if (ts > s_imp_last) s_imp_last = ts;
    }

    if (s_imp_n == XH_IMP_MAX) return false;

    xh_row_t *r = &s_imp[s_imp_n];
    r->ts = (uint32_t)ts;
    r->t2000 = 0;
    r->oa = radon;
    r->avg = avg;
    r->t10 = isnan(temp) ? XLOG_T10_NONE : xlog_t10_dev((int32_t)lroundf(temp * 10.0f));
    r->rh = isnan(hum) ? XLOG_RH_NONE : xlog_rh_dev((uint32_t)lroundf(hum));
    r->src = 'i';
    s_imp_n++;
    return true;
}

int xh_imp_commit(int64_t *first, int64_t *last)
{
    if (!s_imp_on) return -1;

    if (first) *first = s_imp_first;
    if (last) *last = s_imp_last;

    uint32_t amin = xh_arch_min_ts();

    xh_lock();
    uint32_t k = xhc_imp_filter(s_imp, s_imp_n, amin, &s_c);
    xh_unlock();

    xh_bulk_begin();   /* В6: одна сортировка на весь импорт */
    uint32_t batch = (uint32_t)time(NULL);
    int added = 0;

    for (uint32_t i = 0; i < k; i++) {
        uint8_t rec[32];
        xlog_imp_t m;
        m.ts = (int32_t)s_imp[i].ts;
        m.radon = s_imp[i].oa;
        m.avg = s_imp[i].avg;
        m.t10 = s_imp[i].t10;
        m.rh = s_imp[i].rh;
        m.batch = batch;
        xlog_imp_pack(rec, &m);

        if (xlog_append_rec(rec) != 0) {
            ESP_LOGE(TAG, "imp commit: log append fail at %u/%u", (unsigned)i, (unsigned)k);
            xh_bulk_end();
            s_imp_partial = true;   /* границы — только по записанным строкам (s_imp отсортирован и сжат фильтром) */
            s_imp_want = k;
            if (first) *first = added > 0 ? (int64_t)s_imp[0].ts : 0;
            if (last) *last = added > 0 ? (int64_t)s_imp[added - 1].ts : 0;
            free(s_imp);
            s_imp = NULL;
            s_imp_n = 0;
            s_imp_on = false;
            int res = (added > 0) ? added : -1;
            ESP_LOGI(TAG, "imp commit: %d/%u added (abort)", res, (unsigned)k);
            return res;
        }

        xh_add_rec(rec);
        added++;
    }

    xh_bulk_end();
    free(s_imp);
    s_imp = NULL;
    s_imp_n = 0;
    s_imp_on = false;
    ESP_LOGI(TAG, "imp commit: %d/%u added", added, (unsigned)k);
    return added;
}

/* ── замеры в NVS ── */
#include "nvs.h"
#include "label_utf8.h"

#define XH_TESTS_MAX 32

typedef struct {
    int64_t start;
    int64_t end;
    char label[48];
} xh_test_t;

_Static_assert(sizeof(xh_test_t) == 64, "xh_test_t must be 64 bytes");

static xh_test_t s_recs[XH_TESTS_MAX];

/* ── NVS helpers ─────────────────────────────────────────────────────── */

static int tst_load(xh_test_t *t, int max)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("rtests", NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND)
        return 0;
    if (err != ESP_OK)
        return 0;

    uint8_t n = 0;
    if (nvs_get_u8(h, "n", &n) != ESP_OK) {
        nvs_close(h);
        return 0;
    }
    if ((int)n > max)
        n = (uint8_t)max;

    int cnt = 0;
    for (int i = 0; i < (int)n; i++) {
        char key[8];
        snprintf(key, sizeof(key), "t%02u", (unsigned)i);
        size_t len = sizeof(xh_test_t);
        if (nvs_get_blob(h, key, &t[i], &len) != ESP_OK || len != sizeof(xh_test_t))
            break;
        cnt = i + 1;
    }
    nvs_close(h);
    return cnt;
}

static bool tst_save_one(nvs_handle_t h, int i, const xh_test_t *t)
{
    char key[8];
    snprintf(key, sizeof(key), "t%02u", (unsigned)i);
    return nvs_set_blob(h, key, t, sizeof(xh_test_t)) == ESP_OK;
}

static bool tst_store(const xh_test_t *t, int n)
{
    nvs_handle_t h;
    if (nvs_open("rtests", NVS_READWRITE, &h) != ESP_OK)
        return false;

    for (int i = 0; i < n; i++) {
        if (!tst_save_one(h, i, &t[i])) {
            nvs_close(h);
            return false;
        }
    }

    if (nvs_set_u8(h, "n", (uint8_t)n) != ESP_OK) {
        nvs_close(h);
        return false;
    }

    char key[8];
    snprintf(key, sizeof(key), "t%02u", (unsigned)n);
    esp_err_t err = nvs_erase_key(h, key);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(h);
        return false;
    }

    if (nvs_commit(h) != ESP_OK) {
        nvs_close(h);
        return false;
    }
    nvs_close(h);
    return true;
}

/* ── Window helper ───────────────────────────────────────────────────── */

static void tst_win(const xh_test_t *t, uint32_t *lo, uint32_t *hi)
{
    *lo = (uint32_t)t->start;
    *hi = (t->end > 0) ? (uint32_t)t->end : UINT32_MAX;
}

/* ── Public API ──────────────────────────────────────────────────────── */

int xh_test_upsert(int64_t start, int64_t end)
{
    if (start <= 0)
        return -1;

    int n = tst_load(s_recs, XH_TESTS_MAX);

    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            idx = i;
            break;
        }
    }

    if (idx >= 0) {
        if (s_recs[idx].end == 0 && end != 0) {
            s_recs[idx].end = end;
            if (!tst_store(s_recs, n))
                return -1;
            radon_stats_bump_generation();
        }
        return 0;
    }

    if (n >= XH_TESTS_MAX)
        return -2;

    s_recs[n].start = start;
    s_recs[n].end = end;
    s_recs[n].label[0] = '\0';
    n++;

    if (!tst_store(s_recs, n))
        return -1;
    radon_stats_bump_generation();
    return 0;
}

bool xh_test_close(int64_t start, int64_t end)
{
    if (start <= 0)
        return false;

    int n = tst_load(s_recs, XH_TESTS_MAX);

    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            idx = i;
            break;
        }
    }

    if (idx < 0) {
        if (n >= XH_TESTS_MAX)
            return false;
        s_recs[n].start = start;
        s_recs[n].end = end;
        s_recs[n].label[0] = '\0';
        n++;
    } else {
        s_recs[idx].end = end;
    }

    if (!tst_store(s_recs, n))
        return false;
    radon_stats_bump_generation();
    return true;
}

bool xh_test_find(int64_t start, int64_t *end)
{
    int n = tst_load(s_recs, XH_TESTS_MAX);
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            if (end)
                *end = s_recs[i].end;
            return true;
        }
    }
    return false;
}

bool xh_test_del(int64_t start)
{
    int n = tst_load(s_recs, XH_TESTS_MAX);

    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return false;

    memmove(&s_recs[idx], &s_recs[idx + 1], (size_t)(n - idx - 1) * sizeof(xh_test_t));
    n--;

    if (!tst_store(s_recs, n))
        return false;
    radon_stats_bump_generation();
    return true;
}

int xh_test_label_get(int64_t start, char *out, size_t n)
{
    int cnt = tst_load(s_recs, XH_TESTS_MAX);
    for (int i = 0; i < cnt; i++) {
        if (s_recs[i].start == start) {
            size_t len = strlen(s_recs[i].label);
            if (out && n > 0) {
                size_t copy = (len < n - 1) ? len : (n - 1);
                memcpy(out, s_recs[i].label, copy);
                out[copy] = '\0';
            }
            return (int)len;
        }
    }
    return 0;
}

bool xh_test_label_set(int64_t start, const char *label)
{
    int n = tst_load(s_recs, XH_TESTS_MAX);

    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return false;

    char buf[49];
    (void)radex_label_sanitize(label, buf, sizeof(buf));

    size_t len = strlen(buf);
    if (len >= 48)
        len = 47;
    memcpy(s_recs[idx].label, buf, len);
    s_recs[idx].label[len] = '\0';

    if (!tst_store(s_recs, n))
        return false;
    radon_stats_bump_generation();
    return true;
}

int xh_tests_list_json(char *buf, size_t len, int64_t active)
{
    if (len == 0)
        return -1;

    int n = tst_load(s_recs, XH_TESTS_MAX);
    size_t pos = 0;
    int need;

    need = snprintf(buf + pos, len - pos, "[");
    if (need < 0 || (size_t)need >= len - pos)
        return -1;
    pos += (size_t)need;

    for (int i = 0; i < n; i++) {
        uint32_t lo, hi;
        tst_win(&s_recs[i], &lo, &hi);

        uint32_t points = 0;
        uint32_t span = 0;
        xh_lock();
        uint32_t lb = xhc_lb(&s_c, lo);
        uint32_t ub = xhc_ub(&s_c, hi);
        if (ub < lb) ub = lb;   /* конец замера раньше начала (часы платы ушли назад) — точек нет */
        points = ub - lb;
        if (points >= 2)
            span = s_c.r[ub - 1].ts - s_c.r[lb].ts;
        xh_unlock();

        bool is_active = (s_recs[i].start == active && active > 0);

        char esc[RADEX_LABEL_MAX_BYTES + 1];
        if (radex_json_escape(s_recs[i].label, esc, sizeof(esc)) < 0)
            esc[0] = '\0';

        if (i > 0) {
            need = snprintf(buf + pos, len - pos, ",");
            if (need < 0 || (size_t)need >= len - pos)
                return -1;
            pos += (size_t)need;
        }

        need = snprintf(buf + pos, len - pos,
                        "{\"start\":%lld,\"points\":%u,\"span_sec\":%u,\"active\":%s,\"label\":\"%s\"}",
                        (long long)s_recs[i].start,
                        (unsigned)points,
                        (unsigned)span,
                        is_active ? "true" : "false",
                        esc);
        if (need < 0 || (size_t)need >= len - pos)
            return -1;
        pos += (size_t)need;
    }

    need = snprintf(buf + pos, len - pos, "]");
    if (need < 0 || (size_t)need >= len - pos)
        return -1;
    pos += (size_t)need;

    return (int)pos;
}

int xh_test_points_json(int64_t start, char *buf, size_t len)
{
    if (len == 0)
        return -1;

    int n = tst_load(s_recs, XH_TESTS_MAX);
    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (s_recs[i].start == start) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return -1;

    uint32_t lo, hi;
    tst_win(&s_recs[idx], &lo, &hi);

    size_t pos = 0;
    int need;

    xh_lock();
    uint32_t lb = xhc_lb(&s_c, lo);
    uint32_t ub = xhc_ub(&s_c, hi);
    if (ub < lb) ub = lb;
    uint32_t rows = ub - lb;

    need = snprintf(buf + pos, len - pos, "{\"total\":%lu", (unsigned long)rows);
    if (need < 0 || (size_t)need >= len - pos) {
        xh_unlock();
        return -1;
    }
    pos += (size_t)need;

    if (rows == 0) {
        need = snprintf(buf + pos, len - pos, ",\"step\":1,\"points\":[],\"n\":0}");
        if (need < 0 || (size_t)need >= len - pos) {
            xh_unlock();
            return -1;
        }
        pos += (size_t)need;
        xh_unlock();
        return (int)pos;
    }

    int step = (rows > 1000) ? (int)(rows / 1000) : 1;

    need = snprintf(buf + pos, len - pos, ",\"step\":%d,\"points\":[", step);
    if (need < 0 || (size_t)need >= len - pos) {
        xh_unlock();
        return -1;
    }
    pos += (size_t)need;

    int written = 0;
    for (uint32_t k = 0; k < rows; k++) {
        bool keep = (k == 0) || (k == rows - 1) || (rows <= 1000) || (k % (uint32_t)step == 0);
        if (!keep)
            continue;

        const xh_row_t *row = &s_c.r[lb + k];

        if (written > 0) {
            need = snprintf(buf + pos, len - pos, ",");
            if (need < 0 || (size_t)need >= len - pos) {
                xh_unlock();
                return -1;
            }
            pos += (size_t)need;
        }

        const char *r_str;
        char r_buf[16];
        if (isnan(row->oa) || row->oa < 0.0) {
            r_str = "null";
        } else {
            snprintf(r_buf, sizeof(r_buf), "%.2f", row->oa);
            r_str = r_buf;
        }

        const char *c_str;
        char c_buf[16];
        if (row->t10 == XLOG_T10_NONE) {
            c_str = "null";
        } else {
            snprintf(c_buf, sizeof(c_buf), "%.1f", (double)row->t10 / 10.0);
            c_str = c_buf;
        }

        const char *h_str;
        char h_buf[16];
        if (row->rh == XLOG_RH_NONE) {
            h_str = "null";
        } else {
            snprintf(h_buf, sizeof(h_buf), "%u", (unsigned)row->rh);
            h_str = h_buf;
        }

        need = snprintf(buf + pos, len - pos,
                        "{\"t\":%lld,\"r\":%s,\"c\":%s,\"h\":%s,\"w\":1}",
                        (long long)row->ts, r_str, c_str, h_str);
        if (need < 0 || (size_t)need >= len - pos) {
            xh_unlock();
            return -1;
        }
        pos += (size_t)need;
        written++;
    }

    xh_unlock();

    need = snprintf(buf + pos, len - pos, "],\"n\":%d}", written);
    if (need < 0 || (size_t)need >= len - pos)
        return -1;
    pos += (size_t)need;

    return (int)pos;
}
