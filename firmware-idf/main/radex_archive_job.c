// задание «загрузить весь архив прибора по USB в историю платы».
// 
// Выполняется в задаче radex_usb (radex_archive_run() из её главного цикла), поэтому веб-сервер не блокируется, а шина
// принадлежит заданию: обычный опрос на это время приостановлен и возобновляется сам после (следующий 0x0BC2 — сразу).
// Порядок: заголовок -> чтение ВСЕГО (или последних N) архива в промежуточный буфер в PSRAM (16 байт на запись) ->
// анализ файла истории (порядок, наибольшая метка) и дедуп с ним (±180 с) -> план записи -> проверка ёмкости ДО записи ->
// запись: дописать в конец, если все новые строки не старше хвоста и файл в порядке, иначе СЛИЯНИЕ по времени во временный
// файл с заменой (hist_merge.c; так же чинится уже нарушенный порядок, даже когда новых записей нет) -> то же для файла
// идущего замера. Ничего не пишется, пока архив не прочитан целиком и проверен: отмена, обрыв USB, нарушение порядка,
// нехватка места — чистый отказ без порчи истории; слияние до замены исходный файл не трогает. Пока задание правит файл,
// живые точки копятся в очереди платы (radon_stats_hold) и дописываются после. Файл идущего замера сверяется с
// собственным содержимым (±180 с) и освобождается от сглаженных дублей первой сборки (r3, hist_merge.h).
// Внутренняя RAM: задание своей памяти не берёт, все буферы — PSRAM; стек — задачи radex_usb (в конце задания в лог
// пишется его минимальный запас).
#include "sdkconfig.h"
#include "radex_archive_job.h"
#include "radex_archive.h"
#include "radex_usb_internal.h"
#include "radex_link.h"
#include "hist_space.h"
#include "hist_merge.h"
#include "journal_calib.h"
#include "radon_stats.h"
#include "dev_clock.h"
#include <sdkconfig.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "radex_arch";

#define BATCH_ROWS 64
#ifdef CONFIG_RADEX_USB_POLL_PERIOD_S
#define POLL_S CONFIG_RADEX_USB_POLL_PERIOD_S   // период опроса платы: живая точка истории привязана ко времени опроса
#else
#define POLL_S 600
#endif
#define REQ_START_TIMEOUT_US (20LL * 1000000LL)   // запрос принят, а задача radex_usb не взяла его за это время

typedef enum { AS_IDLE = 0, AS_PREVIEW, AS_PREVIEW_OK, AS_READ, AS_DEDUP, AS_WRITE, AS_DONE, AS_ERR, AS_CANCELLED } as_t;
static const char *const AS_NAME[] = { "idle", "preview", "preview_ok", "read", "dedup", "write", "done", "err", "cancelled" };
static const char *const MODE_NAME[] = { "none", "append", "merge" };

typedef struct {
    as_t     state;
    char     err[12];
    uint32_t total, want, cap, read, novel, dup, bad, bad_val, added, pages, eta_s;
    uint32_t t_add, t_fix;   // файл идущего замера: добавлено строк / убрано сглаженных дублей
    uint32_t hist_bytes, fs_free;
    uint16_t sessions;
    bool     chain_ok;
    bool     fixed;    // порядок в файле истории был нарушен и восстановлен
    uint8_t  mode;     // 0 — не писали, 1 — дописано в конец, 2 — слияние по времени
    uint8_t  kind;     // 0 — загрузка (дописать/слить), 1 — замена участка архивом
    int64_t  rlo, rhi; // замена участка: границы (метки первой и последней годной записи архива), unix
    uint32_t hdel, hadd, hsame;   // замена: история — убрать / добавить / уже лежит точно такой же строкой
    uint32_t tdel, tnew, tsame;   // замена: файл идущего замера — то же
    int64_t  newest;   // время новейшей записи, unix; 0 — неизвестно
} st_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static st_t s_st;
static volatile int s_req;
static volatile uint32_t s_req_max;
static volatile int64_t s_req_us;
static volatile bool s_cancel;
static hist_tail_t s_tail;   // : колонки строк архива — часы прибора (одна поправка на набор), tsrc «a»
static volatile bool s_running;

static void st_get(st_t *o)
{
    portENTER_CRITICAL(&s_mux);
    *o = s_st;
    portEXIT_CRITICAL(&s_mux);
}

static void st_state(as_t s, const char *err)
{
    char e[12];
    snprintf(e, sizeof(e), "%s", err ? err : "");
    portENTER_CRITICAL(&s_mux);
    s_st.state = s;
    memcpy(s_st.err, e, sizeof(e));
    portEXIT_CRITICAL(&s_mux);
}

static void *psram(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static const char *rc_code(int rc)
{
    switch (rc) {
    case RADEX_ARCH_ERR_IO:      return "usb";
    case RADEX_ARCH_ERR_SEQ:     return "seq";
    case RADEX_ARCH_ERR_CANCEL:  return "cancel";
    case RADEX_ARCH_ERR_HEADER:  return "header";
    case RADEX_ARCH_ERR_EMPTY:   return "empty";
    case RADEX_ARCH_ERR_SHORT:   return "short";
    case RADEX_ARCH_ERR_CAP:     return "mem";
    case RADEX_ARCH_ERR_FULL:    return "full";
    case RADEX_ARCH_ERR_TIMEOUT: return "timeout";
    case RADEX_ARCH_ERR_NOCLOCK: return "noclock";
    case RADEX_ARCH_ERR_CHAIN:   return "chain";
    case RADEX_ARCH_ERR_PARTIAL: return "partial";
    case RADEX_ARCH_ERR_HOLE:    return "hole";
    default:                     return "fail";
    }
}

static void fail(int rc)
{
    ESP_LOGE(TAG, "загрузка архива: %s (код %d), в историю записано %u", rc_code(rc), rc, (unsigned)s_st.added);
    st_state(AS_ERR, rc_code(rc));
}

typedef struct {
    uint32_t pages;
    int64_t  t0_us;
    int64_t  hdr_board;   // часы платы, снятые сразу после последнего обмена 0x0BC2/0x0C04/0x0C0D
    uint32_t hdr_dclk;    // часы прибора из того же 0x0BC2, с от 2000-01-01
    bool     have_clk;    // часы прибора прочитаны
} ctx_t;

// Пара «часы платы — часы прибора» снимается на КАЖДОМ чтении заголовка; поправка для абсолютного времени записей берётся из
// последней пары. Часы прибора идут целыми секундами, часы платы читаются уже после обмена (десятые доли секунды), поэтому
// поправка при разных загрузках округляется по-разному (±1 с): одна и та же запись получает метку t или t+1.
static bool io_header(void *c, radex_arch_hdr_t *h)
{
    ctx_t *x = c;
    bool ok = usbi_get_header(h);
    if (ok) {
        x->hdr_board = (int64_t)time(NULL);
        x->have_clk = usbi_dev_clock(&x->hdr_dclk);
    }
    return ok;
}
static bool io_seek(void *c, uint16_t g) { (void)c; return usbi_seek(g); }

// Пауза между страницами: >= 100 мс; после 0x0C05 пауза внутри usbi_seek (150 мс).
static int io_page(void *c, radex_arch_rec_t *out, int max)
{
    ctx_t *x = c;
    if (x->pages > 0) vTaskDelay(pdMS_TO_TICKS(RADEX_ARCH_PAGE_GAP_MS));
    x->pages++;
    return usbi_page(out, max);
}

static bool io_cancel(void *c)
{
    (void)c;
    return s_cancel || !usbi_alive();
}

static void io_progress(void *c, uint32_t read, uint32_t want)
{
    ctx_t *x = c;
    uint32_t el = (uint32_t)((esp_timer_get_time() - x->t0_us) / 1000);
    uint32_t eta = radex_arch_eta_s(x->pages, el, (want + RADEX_ARCH_PAGE_RECS - 1u) / RADEX_ARCH_PAGE_RECS);
    portENTER_CRITICAL(&s_mux);
    s_st.read = read;
    s_st.want = want;
    s_st.pages = x->pages;
    s_st.eta_s = eta;
    portEXIT_CRITICAL(&s_mux);
}

static const radex_arch_io_t IO = { io_header, io_seek, io_page, io_cancel, io_progress };

#if CONFIG_RADEX_VARIANT_USB
#include "xlog.h"
#include "xlog_sync.h"
#include "xh.h"
#include "nvs.h"

static int64_t  s_sync_next_us;
static int64_t  s_sync_last;      /* unix */
static int      s_sync_rc;
static uint32_t s_sync_n;
static uint32_t s_dev_total;
static uint32_t s_sync_rescan;
static xsync_anchor_t s_anchor;
static bool     s_anchor_ok;
static uint8_t  s_sync_min;       /* 0 = not loaded */

static unsigned sync_min(void)
{
    if (s_sync_min) return s_sync_min;
    unsigned v = 10;
    nvs_handle_t h;
    if (nvs_open("radon", NVS_READONLY, &h) == ESP_OK) {
        uint8_t b;
        if (nvs_get_u8(h, "sync_min", &b) == ESP_OK) v = b;
        nvs_close(h);
    }
    if (v < 10) v = 10;
    if (v > 60) v = 60;
    s_sync_min = (uint8_t)v;
    return v;
}

typedef struct { ctx_t x; radex_arch_hdr_t *h; radex_arch_info_t info; } sy_t;

static int sy_header(void *u, uint16_t *last, uint32_t *total, int64_t *off)
{
    sy_t *s = (sy_t *)u;
    s->x.pages = 0;
    s->x.t0_us = esp_timer_get_time();
    int rc = radex_arch_header(&IO, &s->x, s->h, &s->info);
    rc = xsync_hdr_fix(rc, s->h, &s->info);   /* В3: больше 26 сеансов, кольцо перезаписано */
    if (rc != 0) return -1;
    if (!s->x.have_clk || time(NULL) < 1700000000) return 1;
    *last = s->info.last_gidx;
    *total = s->info.total;
    *off = s->x.hdr_board - (int64_t)s->x.hdr_dclk;
    return 0;
}

static int sy_read(void *u, uint32_t want, radex_arch_pt_t *pts, uint32_t *got)
{
    sy_t *s = (sy_t *)u;
    radex_arch_info_t i2 = s->info;
    if (want > i2.total) {   /* В3: полное кольцо при неполной цепочке сеансов */
        i2.total = want;
        i2.ring = true;
    }
    int rc = radex_arch_read_body(&IO, &s->x, s->h, pts, XSYNC_RING, want, &i2);
    if (rc != 0) return -1;
    *got = i2.read;
    return 0;
}

static int sy_append(void *u, const uint8_t rec[32])
{
    (void)u;
    int rc = xlog_append_rec(rec);
    if (rc == 0) xh_add_rec(rec);
    return rc;
}

static int sy_iter(void *u, int (*cb)(void *, const uint8_t[32]), void *c)
{
    (void)u;
    return xlog_iter_all(cb, c);
}

static void job_sync(void)
{
    if (!xlog_usb_ready()) {
        s_sync_rc = -5;
        st_state(AS_ERR, "notready");
        s_sync_next_us = esp_timer_get_time() + 60 * 1000000LL;
        return;
    }
    if (!s_anchor_ok)
        s_anchor_ok = xlog_anchor_get(&s_anchor);

    sy_t sy = {0};
    sy.h = (radex_arch_hdr_t *)psram(sizeof(radex_arch_hdr_t));
    radex_arch_pt_t *pts = (radex_arch_pt_t *)psram(XSYNC_RING * sizeof(radex_arch_pt_t));
    xsync_key_t *keys = (xsync_key_t *)psram(XSYNC_RING * sizeof(xsync_key_t));
    if (!sy.h || !pts || !keys) {
        free(sy.h);
        free(pts);
        free(keys);
        s_sync_rc = -6;
        s_sync_next_us = esp_timer_get_time() + 60 * 1000000LL;
        st_state(AS_ERR, "alloc");
        return;
    }

    st_state(AS_READ, NULL);
    xsync_io_t io = { sy_header, sy_read, sy_append, sy_iter, &sy, pts, keys, POLL_S };
    xsync_res_t res = {0};
    xh_bulk_begin();   /* В6: одна сортировка на всю синхронизацию */
    int rc = xsync_run(&io, &s_anchor, time(NULL), &res);
    xh_bulk_end();

    free(sy.h);
    free(pts);
    free(keys);

    portENTER_CRITICAL(&s_mux);
    s_st.total = res.total;
    s_st.read  = res.read;
    s_st.added = res.written;
    s_st.dup   = res.dup;
    portEXIT_CRITICAL(&s_mux);

    s_sync_rc = rc;
    if (rc == 0) {
        s_sync_last   = time(NULL);
        s_sync_n      = res.written;
        s_dev_total   = res.total;
        s_sync_rescan += res.rescan;
    }
    st_state(rc == 0 || rc == 1 ? AS_DONE : AS_ERR,
             rc == 0 ? "" : rc == 1 ? "noclock" : "sync");

    if (rc == -4 || rc == -5)
        s_sync_next_us = esp_timer_get_time() + 60 * 1000000LL;
    else
        s_sync_next_us = esp_timer_get_time() + (int64_t)sync_min() * 60 * 1000000LL;

    ESP_LOGI(TAG, "sync rc=%d read=%u written=%u dup=%u rescan=%u",
             rc, (unsigned)res.read, (unsigned)res.written, (unsigned)res.dup, (unsigned)res.rescan);
}

static bool sync_due(void)
{
    uint32_t d;
    return usbi_dev_clock(&d) && esp_timer_get_time() >= s_sync_next_us;
}

int radex_sync_json(char *buf, size_t n)
{
    return snprintf(buf, n,
        "\"sync_last\":%lld,\"sync_rc\":%d,\"sync_n\":%u,\"dev_total\":%u,\"sync_min\":%u,\"sync_rescan\":%u",
        (long long)s_sync_last, s_sync_rc, (unsigned)s_sync_n, (unsigned)s_dev_total, sync_min(), (unsigned)s_sync_rescan);
}
#endif
#if !CONFIG_RADEX_VARIANT_USB   /* Э2.7: загрузка, предпросмотр и замена — только BLE-вариант */
static int cmp_hp(const void *a, const void *b)
{
    int64_t x = ((const hist_pt_t *)a)->ts, y = ((const hist_pt_t *)b)->ts;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static int cmp_row_ts(const void *a, const void *b)
{
    int64_t x = ((const radon_arch_row_t *)a)->ts, y = ((const radon_arch_row_t *)b)->ts;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void job_preview(void)
{
    radex_arch_hdr_t *h = psram(sizeof(*h));
    if (!h) { fail(RADEX_ARCH_ERR_CAP); return; }
    radex_arch_info_t info;
    ctx_t x = { .pages = 0, .t0_us = esp_timer_get_time() };
    int rc = radex_arch_header(&IO, &x, h, &info);
    free(h);
    if (rc != RADEX_ARCH_OK) { fail(rc); return; }
    radon_hist_space_t sp;
    radon_stats_hist_space(&sp);
    // Предпросмотр считает по меньшей из двух схем (дописать в конец / слияние): что поместится в худшем случае, с учётом
    // файла идущего замера (строки идут и в него; замер сливается через временный файл).
    uint32_t cap = hist_append_cap_rows(sp.file_bytes, sp.test_start > 0 ? sp.test_bytes : 0, sp.fs_total, sp.fs_used);
    int32_t mcap = hist_merge_cap_rows(sp.file_bytes, sp.test_start > 0 ? sp.test_bytes : 0, sp.fs_total, sp.fs_used);
    if (mcap < 0) mcap = 0;
    if ((uint32_t)mcap < cap) cap = (uint32_t)mcap;
    uint32_t dclk = 0;
    int64_t newest = 0;
    if (usbi_dev_clock(&dclk)) newest = (int64_t)info.newest_t + ((int64_t)time(NULL) - (int64_t)dclk);
    portENTER_CRITICAL(&s_mux);
    s_st.total = info.total;
    s_st.want = info.total < cap ? info.total : cap;
    s_st.cap = cap;
    s_st.sessions = info.n_sess;
    s_st.chain_ok = info.chain_ok;
    s_st.newest = newest;
    s_st.hist_bytes = (uint32_t)sp.file_bytes;
    s_st.fs_free = (uint32_t)hist_avail(sp.fs_total, sp.fs_used);
    portEXIT_CRITICAL(&s_mux);
    st_state(AS_PREVIEW_OK, NULL);
    ESP_LOGI(TAG, "предпросмотр архива: записей %u, сессий %u, в историю поместится до %u", (unsigned)info.total,
             (unsigned)info.n_sess, (unsigned)cap);
}

// Записать строки в файл (path == NULL — radon.csv) по плану: дописать пачками или слить по времени.
// Возврат: 0 — записано; иначе код ошибки для страницы. *added — сколько строк записано (при дописывании — по пачкам).
static const char *write_plan(const char *path, int plan, radon_arch_row_t *rows, uint32_t nn, uint32_t gen, size_t expect,
                              uint32_t *added, bool *cancelled)
{
    if (plan == RADEX_ARCH_PLAN_APPEND) {
        for (uint32_t k = 0; k < nn; k += BATCH_ROWS) {
            uint32_t n = nn - k < BATCH_ROWS ? nn - k : BATCH_ROWS;
            int w = radon_stats_hist_append(path, rows + k, n, gen, &expect, &s_tail);
            if (w == -2) return "changed";
            if (w < 0) return "write";
            *added += n;
            portENTER_CRITICAL(&s_mux);
            s_st.added = *added;
            portEXIT_CRITICAL(&s_mux);
            vTaskDelay(pdMS_TO_TICKS(20));
            if (s_cancel) {
                *cancelled = true;
                return NULL;
            }
        }
        return NULL;
    }
    hist_stat_t hs;
    int mrc = radon_stats_hist_merge(path, rows, nn, gen, NULL, io_cancel, NULL, &hs, &s_tail);
    if (mrc == HIST_ERR_CANCEL) {
        *cancelled = true;
        return NULL;
    }
    if (mrc == HIST_ERR_CHANGED) return "changed";
    if (mrc == HIST_ERR_MEM) return "mem";
    if (mrc != HIST_OK) return "merge";
    *added += hs.new_rows;
    portENTER_CRITICAL(&s_mux);
    s_st.added = *added;
    portEXIT_CRITICAL(&s_mux);
    return NULL;
}

static void job_load(uint32_t max_rows)
{
    radex_arch_hdr_t *h = psram(sizeof(*h));
    radex_arch_pt_t *pts = NULL;
    hist_pt_t *ex = NULL;
    uint8_t *used = NULL;
    radon_arch_row_t *rows = NULL;
    radex_arch_info_t info;
    radex_arch_mark_t mk;
    radon_hist_space_t sp;
    radon_hist_scan_t sc, tsc;
    ctx_t x = { .pages = 0, .t0_us = esp_timer_get_time() };
    radon_arch_row_t *trows = NULL;
    uint32_t want, tmin, tmax, ex_cap, cap = 0, nn = 0, nt = 0, added = 0;
    int lag;
    int64_t offset;
    time_t now;
    bool trunc = false, cancelled = false;
    int rc, m = -2, plan;
    const char *werr;
    char tf[48] = "";
    if (!h) { fail(RADEX_ARCH_ERR_CAP); return; }
    if (!radon_stats_hold_try()) {   // историю уже держит другое задание (сохранение журнала)
        free(h);
        st_state(AS_ERR, "busy");
        return;
    }
    // ДО чтения архива: живые точки не должны попасть в файл между анализом и записью (очередь освобождается в конце)
    rc = radex_arch_header(&IO, &x, h, &info);
    if (rc != RADEX_ARCH_OK) { fail(rc); goto out; }
    if (!x.have_clk) { fail(RADEX_ARCH_ERR_NOCLOCK); goto out; }   // без часов прибора абсолютное время записей неизвестно
    want = info.total;
    if (max_rows != 0 && max_rows < want) want = max_rows;
    portENTER_CRITICAL(&s_mux);
    s_st.total = info.total;
    s_st.want = want;
    s_st.sessions = info.n_sess;
    s_st.chain_ok = info.chain_ok;
    portEXIT_CRITICAL(&s_mux);
    pts = psram((size_t)want * sizeof(*pts));
    if (!pts) { fail(RADEX_ARCH_ERR_CAP); goto out; }

    // 1. Чтение всего в промежуточный буфер (в историю пока ничего не пишется).
    x.pages = 0;
    x.t0_us = esp_timer_get_time();
    rc = radex_arch_read_body(&IO, &x, h, pts, want, want, &info);   // по заголовку, уже показанному в предпросмотре
    if (rc != RADEX_ARCH_OK) {
        if (rc == RADEX_ARCH_ERR_CANCEL && s_cancel) st_state(AS_CANCELLED, "");
        else fail(rc);
        goto out;
    }

    // 2. Анализ файла истории и дедуп: абсолютное время, дубли ±180 с. Файл могут пересобрать (импорт, сжатие) —
    //    тогда чтение повторяется (до 3 раз).
    st_state(AS_DEDUP, NULL);
    now = time(NULL);
    // Поправка «часы платы − часы прибора» — из пары, снятой при последнем чтении заголовка (io_header): часы платы читаются
    // сразу после обмена 0x0BC2/0x0C04/0x0C0D, часы прибора — из того же 0x0BC2. Часов прибора нет — задание отклонено выше.
    offset = x.hdr_board - (int64_t)x.hdr_dclk;
    s_tail = (hist_tail_t){ true, offset - (radex_s2000_epoch(x.hdr_dclk) - (int64_t)x.hdr_dclk), "a" };
    lag = radex_arch_lag_s(pts, info.read, POLL_S);
    tmin = tmax = pts[0].t;
    for (uint32_t i = 1; i < info.read; i++) {
        if (pts[i].t < tmin) tmin = pts[i].t;
        if (pts[i].t > tmax) tmax = pts[i].t;
    }
    radon_stats_hist_space(&sp);
    ex_cap = (uint32_t)(sp.file_bytes / 24u) + 4096u;
    ex = psram((size_t)ex_cap * sizeof(*ex));
    if (!ex) { fail(RADEX_ARCH_ERR_CAP); goto out; }
    for (int attempt = 0; attempt < 3 && m == -2; attempt++) {
        m = radon_stats_hist_scan(NULL, (int64_t)tmin + offset - RADEX_ARCH_DEDUP_WINDOW_S,
                                  (int64_t)tmax + offset + lag, ex, ex_cap, &trunc, &sc, io_cancel, NULL);
    }
    if (m < 0) {
        if (s_cancel) st_state(AS_CANCELLED, "");
        else st_state(AS_ERR, m == -2 ? "changed" : "hist");
        goto out;
    }
    if (trunc) { st_state(AS_ERR, "hist"); goto out; }
    qsort(ex, (size_t)m, sizeof(*ex), cmp_hp);
    used = psram((size_t)m + 1u);
    if (!used) { fail(RADEX_ARCH_ERR_CAP); goto out; }
    radex_arch_mark(pts, info.read, offset, (int64_t)now, ex, used, (uint32_t)m, RADEX_ARCH_DEDUP_WINDOW_S, lag, &mk);
    free(ex);
    free(used);
    ex = NULL;
    used = NULL;

    // 3. Строки истории по возрастанию времени и план записи.
    nn = mk.novel;
    if (nn > 0) {
        rows = psram((size_t)nn * sizeof(*rows));
        if (!rows) { fail(RADEX_ARCH_ERR_CAP); goto out; }
        uint32_t k = 0;
        for (int64_t i = (int64_t)info.read - 1; i >= 0; i--) {
            if (!pts[i].skip) radex_arch_pt_to_row(&pts[i], offset, &rows[k++]);
        }
        qsort(rows, nn, sizeof(*rows), cmp_row_ts);   // часы прибора могли быть переставлены между сессиями
    }
    plan = radex_arch_plan_write(&sc.an, nn > 0 ? rows[0].ts : 0, nn);
    radon_stats_hist_space(&sp);
    if (plan == RADEX_ARCH_PLAN_APPEND) {
        cap = hist_append_cap_rows(sp.file_bytes, sp.test_start > 0 ? sp.test_bytes : 0, sp.fs_total, sp.fs_used);
        rc = radex_arch_fit(nn, cap);
    } else if (plan == RADEX_ARCH_PLAN_MERGE) {
        int32_t mc = hist_merge_cap_rows(sp.file_bytes, sp.test_start > 0 ? sp.test_bytes : 0, sp.fs_total, sp.fs_used);
        cap = mc < 0 ? 0 : (uint32_t)mc;
        rc = mc < 0 ? RADEX_ARCH_ERR_FULL : radex_arch_fit(nn, cap);
    } else {
        rc = RADEX_ARCH_OK;
    }
    portENTER_CRITICAL(&s_mux);
    s_st.novel = mk.novel;
    s_st.dup = mk.dup_existing + mk.dup_self;
    s_st.bad = mk.bad_time;
    s_st.bad_val = mk.bad_val;
    s_st.cap = cap;
    s_st.mode = (uint8_t)plan;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "архив прочитан: %u записей, новых %u, дублей %u, вне времени %u, плохих значений %u, ёмкость %u, план %d, "
             "файл в порядке %d (первый обратный шаг: строка %u)", (unsigned)info.read, (unsigned)mk.novel,
             (unsigned)(mk.dup_existing + mk.dup_self), (unsigned)mk.bad_time, (unsigned)mk.bad_val, (unsigned)cap, plan,
             (int)sc.an.sorted, (unsigned)sc.an.first_inv);
    if (rc != RADEX_ARCH_OK) { fail(rc); goto out; }   // ничего не записано

    // 4. Запись в radon.csv: дописать в конец или слить по времени (заодно упорядочить нарушенный файл).
    //    plan == NONE: в radon.csv писать нечего и он в порядке — идём к файлу замера.
    st_state(AS_WRITE, NULL);
    if (plan != RADEX_ARCH_PLAN_NONE) {
        werr = write_plan(NULL, plan, rows, nn, sc.gen, sc.bytes, &added, &cancelled);
        if (werr) { st_state(AS_ERR, werr); goto out; }
        if (cancelled) { st_state(AS_CANCELLED, plan == RADEX_ARCH_PLAN_APPEND ? "partial" : ""); goto out; }
        if (!sc.an.sorted) {
            portENTER_CRITICAL(&s_mux);
            s_st.fixed = true;
            portEXIT_CRITICAL(&s_mux);
        }
    }

    // 5. Файл идущего замера. Кандидаты — ВСЕ годные записи архива не старше начала замера (и новые для истории, и уже
    //    бывшие в ней): история и файл замера могут расходиться (прореживание, импорт, сохранённые строки), поэтому
    //    сверка идёт с СОБСТВЕННЫМ содержимым файла замера (±180 с), а не с множеством «новых для истории».
    //    Заодно из файла убираются сглаженные дубли первой сборки (пара «сглаженная t + сырая t+1»): остаётся сырая.
    radon_stats_hist_space(&sp);
    if (sp.test_start > 0) {
        radon_stats_test_file(sp.test_start, tf, sizeof(tf));
        trows = psram((size_t)(info.read + 1u) * sizeof(*trows));
        if (!trows) { st_state(AS_ERR, "test"); goto out; }
        for (int64_t i = (int64_t)info.read - 1; i >= 0; i--) {
            if (pts[i].skip == 1 || pts[i].skip == 3) continue;
            if ((int64_t)pts[i].t + offset < (int64_t)sp.test_start) continue;
            radex_arch_pt_to_row(&pts[i], offset, &trows[nt++]);
        }
        qsort(trows, nt, sizeof(*trows), cmp_row_ts);
        m = -2;
        for (int attempt = 0; attempt < 3 && m == -2; attempt++) {
            m = radon_stats_hist_scan(tf, 1, 0, NULL, 0, NULL, &tsc, io_cancel, NULL);
        }
        if (m < 0) {
            if (s_cancel) st_state(AS_CANCELLED, "partial");
            else st_state(AS_ERR, "test");
            goto out;
        }
        if (!hist_merge_fits(sp.test_bytes, nt, sp.fs_total, sp.fs_used)) {
            ESP_LOGW(TAG, "файл замера %s: места на временный файл слияния нет (файл %u Б, строк %u) — сверка пропущена",
                     tf, (unsigned)sp.test_bytes, (unsigned)nt);
            if (nt > 0) { st_state(AS_ERR, "test"); goto out; }
        } else {
            const hist_recon_t rcn = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, lag, NULL };
            hist_stat_t tst;
            int mrc = radon_stats_hist_merge(tf, trows, nt, tsc.gen, &rcn, io_cancel, NULL, &tst, &s_tail);
            if (mrc == HIST_ERR_CANCEL) { st_state(AS_CANCELLED, "partial"); goto out; }
            if (mrc != HIST_OK) { st_state(AS_ERR, "test"); goto out; }
            ESP_LOGI(TAG, "файл замера %s: добавлено %u, уже было %u, убрано сглаженных дублей %u%s", tf,
                     (unsigned)tst.new_rows, (unsigned)tst.skipped, (unsigned)tst.dropped,
                     tst.unchanged ? " (файл не менялся)" : "");
            portENTER_CRITICAL(&s_mux);
            s_st.t_add = tst.new_rows;
            s_st.t_fix = tst.dropped;
            if (!tsc.an.sorted) s_st.fixed = true;
            portEXIT_CRITICAL(&s_mux);
        }
    }
    st_state(AS_DONE, "");
    ESP_LOGI(TAG, "загрузка архива завершена: добавлено %u", (unsigned)added);
out:
    radon_stats_hold(false);
    free(h);
    free(pts);
    free(ex);
    free(used);
    free(rows);
    free(trows);
}

// ── v1.14.1: замена участка архивом ─────────────────────────────────────────────────────────────────────────────────────
// ЯВНАЯ операция (POST /api/archive/start?mode=replace): в границах архива [метка первой годной записи, метка последней] из
// истории и из файла идущего замера убираются ВСЕ строки, которых нет в архиве (живые точки, сглаженные строки, сдвинутые
// копии), и вставляются записи архива (сырая ОА в radon, остальное как при загрузке); вне границ ничего не трогается, кроме
// живой точки последнего цикла (hist_merge.c, replace_plan). Условия безопасности проверяются ДО записи (chain_ok, часы
// прибора, весь архив без дыр и негодных записей внутри границ — radex_arch_replace_check; нумерацию и число записей по
// заголовку проверяет чтение), иначе отказ без записи. dry == true — «предпросмотр»: архив читается целиком, считается,
// что будет убрано и добавлено (hdel/hadd/tdel/tnew), и задание кончается состоянием preview_ok; страница спрашивает
// подтверждение и запускает замену повторным чтением. Замена — hist_swap (.bak): при сбое питания на любом шаге файл цел
// или возвращается при старте; отмена оставляет файлы нетронутыми; повторная замена ничего не меняет и не переписывает.
static void job_replace(bool dry)
{
    radex_arch_hdr_t *h = psram(sizeof(*h));
    radex_arch_pt_t *pts = NULL;
    radon_arch_row_t *rows = NULL, *wrk = NULL, *trows = NULL;
    radex_arch_info_t info;
    radex_arch_mark_t mk;
    radon_hist_space_t sp;
    radon_hist_scan_t sc, tsc;
    hist_stat_t hs, tst;
    ctx_t x = { .pages = 0, .t0_us = esp_timer_get_time() };
    uint32_t nn = 0, nt = 0, total0 = 0;
    int lag, rc, m;
    int64_t offset;
    char tf[48] = "";
    memset(&hs, 0, sizeof(hs));
    memset(&tst, 0, sizeof(tst));
    if (!h) { fail(RADEX_ARCH_ERR_CAP); return; }
    if (!radon_stats_hold_try()) {
        free(h);
        st_state(AS_ERR, "busy");
        return;
    }
    rc = radex_arch_header(&IO, &x, h, &info);
    if (rc != RADEX_ARCH_OK) { fail(rc); goto out; }
    if (!x.have_clk) { fail(RADEX_ARCH_ERR_NOCLOCK); goto out; }
    if (!info.chain_ok) { fail(RADEX_ARCH_ERR_CHAIN); goto out; }
    portENTER_CRITICAL(&s_mux);
    s_st.total = info.total;
    s_st.want = info.total;
    s_st.sessions = info.n_sess;
    s_st.chain_ok = info.chain_ok;
    portEXIT_CRITICAL(&s_mux);
    pts = psram((size_t)info.total * sizeof(*pts));
    if (!pts) { fail(RADEX_ARCH_ERR_CAP); goto out; }
    x.pages = 0;
    x.t0_us = esp_timer_get_time();
    total0 = info.total;
    rc = radex_arch_read_body(&IO, &x, h, pts, info.total, 0, &info);   // тот же заголовок: второго запроса заголовка нет
    if (rc != RADEX_ARCH_OK) {
        if (rc == RADEX_ARCH_ERR_CANCEL && s_cancel) st_state(AS_CANCELLED, "");
        else fail(rc);
        goto out;
    }
    st_state(AS_DEDUP, NULL);
    offset = x.hdr_board - (int64_t)x.hdr_dclk;
    s_tail = (hist_tail_t){ true, offset - (radex_s2000_epoch(x.hdr_dclk) - (int64_t)x.hdr_dclk), "a" };
    lag = radex_arch_lag_s(pts, info.read, POLL_S);
    radex_arch_mark(pts, info.read, offset, (int64_t)time(NULL), NULL, NULL, 0, RADEX_ARCH_DEDUP_WINDOW_S, lag, &mk);
    rc = radex_arch_replace_check(pts, info.read, &info, total0);
    if (rc != RADEX_ARCH_OK) { fail(rc); goto out; }
    nn = mk.novel;
    rows = psram((size_t)nn * sizeof(*rows));
    wrk = psram((size_t)nn * sizeof(*wrk));
    trows = psram((size_t)(nn + 1u) * sizeof(*trows));
    if (!rows || !wrk || !trows) { fail(RADEX_ARCH_ERR_CAP); goto out; }
    uint32_t k = 0;
    for (int64_t i = (int64_t)radex_arch_replace_span(&info, h->sess[0].count) - 1; i >= 0; i--) {
        if (pts[i].skip == 0) radex_arch_pt_to_row(&pts[i], offset, &rows[k++]);
    }
    nn = k;
    if (nn == 0) { fail(RADEX_ARCH_ERR_EMPTY); goto out; }
    qsort(rows, nn, sizeof(*rows), cmp_row_ts);
    if (info.ring) {   // старее архива на плате остаются точки, которых в приборе уже нет — границу замены сдвигаем внутрь
        uint32_t cut = radex_arch_ring_trim(rows, nn, lag);
        nn -= cut;
        memmove(rows, rows + cut, (size_t)nn * sizeof(*rows));
    }
    portENTER_CRITICAL(&s_mux);
    s_st.rlo = rows[0].ts;
    s_st.rhi = rows[nn - 1].ts;
    s_st.novel = nn;
    s_st.dup = mk.dup_self;
    portEXIT_CRITICAL(&s_mux);

    // Подсчёт (без записи): история и файл идущего замера.
    radon_stats_hist_space(&sp);
    const hist_replace_t rp_dry = { lag, true };
    const hist_recon_t rc_dry = { .rep = &rp_dry };
    m = -2;
    for (int attempt = 0; attempt < 3 && m == -2; attempt++) {
        m = radon_stats_hist_scan(NULL, 1, 0, NULL, 0, NULL, &sc, io_cancel, NULL);
    }
    if (m < 0) {
        if (s_cancel) st_state(AS_CANCELLED, ""); else st_state(AS_ERR, "hist");
        goto out;
    }
    memcpy(wrk, rows, (size_t)nn * sizeof(*rows));
    rc = radon_stats_hist_merge(NULL, wrk, nn, sc.gen, &rc_dry, io_cancel, NULL, &hs, &s_tail);
    if (rc != HIST_OK) { st_state(AS_ERR, rc == HIST_ERR_MEM ? "mem" : "hist"); goto out; }
    if (sp.test_start > 0) {
        radon_stats_test_file(sp.test_start, tf, sizeof(tf));
        for (uint32_t i = 0; i < nn; i++) {
            if (rows[i].ts >= (int64_t)sp.test_start) trows[nt++] = rows[i];
        }
        if (nt > 0) {
            m = -2;
            for (int attempt = 0; attempt < 3 && m == -2; attempt++) {
                m = radon_stats_hist_scan(tf, 1, 0, NULL, 0, NULL, &tsc, io_cancel, NULL);
            }
            if (m < 0) { st_state(AS_ERR, "test"); goto out; }
            memcpy(wrk, trows, (size_t)nt * sizeof(*trows));
            rc = radon_stats_hist_merge(tf, wrk, nt, tsc.gen, &rc_dry, io_cancel, NULL, &tst, &s_tail);
            if (rc != HIST_OK) { st_state(AS_ERR, "test"); goto out; }
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_st.hdel = hs.dropped;
    s_st.hadd = hs.new_rows;
    s_st.hsame = hs.skipped;
    s_st.tdel = tst.dropped;
    s_st.tnew = tst.new_rows;
    s_st.tsame = tst.skipped;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "замена участка [%lld, %lld]: история — убрать %u, добавить %u, уже есть %u; замер — убрать %u, добавить %u, "
             "уже есть %u", (long long)rows[0].ts, (long long)rows[nn - 1].ts, (unsigned)hs.dropped, (unsigned)hs.new_rows,
             (unsigned)hs.skipped, (unsigned)tst.dropped, (unsigned)tst.new_rows, (unsigned)tst.skipped);
    if (!hist_replace_fits(sp.file_bytes, hs.new_rows, sp.test_start > 0 ? sp.test_bytes : 0, tst.new_rows, sp.fs_total, sp.fs_used)) {
        fail(RADEX_ARCH_ERR_FULL);
        goto out;
    }
    if (dry) {
        st_state(AS_PREVIEW_OK, NULL);
        goto out;
    }

    // Замена. История первой; файл замера — после (поколение файлов меняется при замене, замер читается заново).
    st_state(AS_WRITE, NULL);
    if (hs.dropped != 0 || hs.new_rows != 0 || !sc.an.sorted) {
        const hist_replace_t rp = { lag, false };
        const hist_recon_t rcr = { .rep = &rp };
        hist_stat_t hw;
        memcpy(wrk, rows, (size_t)nn * sizeof(*rows));
        rc = radon_stats_hist_merge(NULL, wrk, nn, sc.gen, &rcr, io_cancel, NULL, &hw, &s_tail);
        if (rc == HIST_ERR_CANCEL) { st_state(AS_CANCELLED, ""); goto out; }
        if (rc != HIST_OK) { st_state(AS_ERR, rc == HIST_ERR_CHANGED ? "changed" : (rc == HIST_ERR_MEM ? "mem" : "merge")); goto out; }
        portENTER_CRITICAL(&s_mux);
        s_st.added = hw.new_rows;
        portEXIT_CRITICAL(&s_mux);
    }
    if (sp.test_start > 0 && nt > 0 && (tst.dropped != 0 || tst.new_rows != 0 || !tsc.an.sorted)) {
        const hist_replace_t rp = { lag, false };
        const hist_recon_t rcr = { .rep = &rp };
        hist_stat_t tw;
        m = -2;
        for (int attempt = 0; attempt < 3 && m == -2; attempt++) {
            m = radon_stats_hist_scan(tf, 1, 0, NULL, 0, NULL, &tsc, io_cancel, NULL);
        }
        if (m < 0) { st_state(AS_ERR, "test"); goto out; }
        memcpy(wrk, trows, (size_t)nt * sizeof(*trows));
        rc = radon_stats_hist_merge(tf, wrk, nt, tsc.gen, &rcr, io_cancel, NULL, &tw, &s_tail);
        if (rc == HIST_ERR_CANCEL) { st_state(AS_CANCELLED, "partial"); goto out; }
        if (rc != HIST_OK) { st_state(AS_ERR, "test"); goto out; }
    }
    st_state(AS_DONE, "");
    ESP_LOGI(TAG, "замена участка завершена");
out:
    radon_stats_hold(false);
    free(h);
    free(pts);
    free(rows);
    free(wrk);
    free(trows);
}

#endif   /* !CONFIG_RADEX_VARIANT_USB */
// Запрос принят, а задача radex_usb его не взяла (нет прибора, задача занята): по таймауту запрос снимается, чтобы
// страница не ждала вечно, а чтение журнала (ble_radex_journal_busy) не считалось занятым.
static void req_expire(void)
{
    portENTER_CRITICAL(&s_mux);
    if (s_req != 0 && !s_running && esp_timer_get_time() - s_req_us > REQ_START_TIMEOUT_US) {
        s_req = 0;
        s_st.state = AS_ERR;
        memcpy(s_st.err, "timeout", 8);
    }
    portEXIT_CRITICAL(&s_mux);
}

// Прибор пропал (USB отключён): непринятый запрос снимается, устаревший предпросмотр сбрасывается.
void radex_archive_device_lost(void)
{
    #if CONFIG_RADEX_VARIANT_USB
    s_sync_next_us = 0;   /* прибор переподключится — синхронизация сразу */
#endif
    portENTER_CRITICAL(&s_mux);
    if (!s_running) {
        if (s_req != 0) {
            s_req = 0;
            s_st.state = AS_ERR;
            memcpy(s_st.err, "usb", 4);
        } else if (s_st.state == AS_PREVIEW_OK) {
            s_st.state = AS_IDLE;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

int radex_archive_request(int kind, uint32_t max_rows)
{
    if (radex_link_transport() != RADEX_TRANSPORT_USB) return 2;
    if (!radex_time_valid(time(NULL))) return 3;
    if (usbi_journal_busy() || radon_stats_hold_active()) return 4;   // чтение журнала или сохранение журнала в историю
    req_expire();
    bool busy;
    portENTER_CRITICAL(&s_mux);
    busy = (s_req != 0) || s_running;
    if (!busy) {
        s_req = kind;
        s_req_max = max_rows;
        s_req_us = esp_timer_get_time();
        s_cancel = false;
        memset(&s_st, 0, sizeof(s_st));
        s_st.state = (kind == RADEX_ARCH_KIND_PREVIEW) ? AS_PREVIEW : AS_READ;
        s_st.kind = (kind == RADEX_ARCH_KIND_REPLACE_DRY || kind == RADEX_ARCH_KIND_REPLACE) ? 1 : 0;
    }
    portEXIT_CRITICAL(&s_mux);
    return busy ? 1 : 0;
}

void radex_archive_cancel(void)
{
    s_cancel = true;
}

bool radex_archive_busy(void)
{
    req_expire();
    return s_req != 0 || s_running;
}

bool radex_archive_run(void)
{
    int kind;
    uint32_t max;
    portENTER_CRITICAL(&s_mux);
    kind = s_req;
    max = s_req_max;
    s_req = 0;
    if (kind) s_running = true;
    portEXIT_CRITICAL(&s_mux);
    #if CONFIG_RADEX_VARIANT_USB
    (void)max;
    if (!kind) {
        if (!sync_due()) return false;
        s_running = true;
        kind = RADEX_ARCH_KIND_LOAD;
    }
    if (kind == RADEX_ARCH_KIND_LOAD) job_sync();   /* Э2.5: POST /api/archive/start — синхронизация сейчас */
    else st_state(AS_ERR, "usb");
#else
    if (!kind) return false;
    if (kind == RADEX_ARCH_KIND_PREVIEW) job_preview();
    else if (kind == RADEX_ARCH_KIND_REPLACE_DRY) job_replace(true);
    else if (kind == RADEX_ARCH_KIND_REPLACE) job_replace(false);
    else job_load(max);
#endif
    s_running = false;
    unsigned hw = (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
    ESP_LOGI(TAG, "задание завершено, минимальный запас стека radex_usb: %u Б; живых точек очереди потеряно за всё время: %u", hw,
             (unsigned)radon_stats_hold_lost());
    if (hw < 1536u) ESP_LOGW(TAG, "запас стека radex_usb меньше 1536 Б (%u Б): увеличить размер стека задачи в radex_usb.c", hw);
    return true;
}

int radex_archive_json(char *buf, size_t len)
{
    st_t s;
    req_expire();
    st_get(&s);
    return snprintf(buf, len,
        "{\"state\":\"%s\",\"err\":\"%s\",\"total\":%lu,\"want\":%lu,\"cap\":%lu,\"sessions\":%u,\"chain_ok\":%s,"
        "\"read\":%lu,\"new\":%lu,\"dup\":%lu,\"bad\":%lu,\"badv\":%lu,\"added\":%lu,\"pages\":%lu,\"eta_s\":%lu,"
        "\"mode\":\"%s\",\"fixed\":%s,\"tadd\":%lu,\"tfix\":%lu,\"kind\":\"%s\",\"rlo\":%lld,\"rhi\":%lld,"
        "\"hdel\":%lu,\"hadd\":%lu,\"hsame\":%lu,\"tdel\":%lu,\"tnew\":%lu,\"tsame\":%lu,"
        "\"newest\":%lld,\"hist_bytes\":%lu,\"fs_free\":%lu}",
        AS_NAME[s.state], s.err, (unsigned long)s.total, (unsigned long)s.want, (unsigned long)s.cap,
        (unsigned)s.sessions, s.chain_ok ? "true" : "false", (unsigned long)s.read, (unsigned long)s.novel,
        (unsigned long)s.dup, (unsigned long)s.bad, (unsigned long)s.bad_val, (unsigned long)s.added,
        (unsigned long)s.pages, (unsigned long)s.eta_s, MODE_NAME[s.mode < 3 ? s.mode : 0], s.fixed ? "true" : "false",
        (unsigned long)s.t_add, (unsigned long)s.t_fix, s.kind ? "replace" : "append", (long long)s.rlo, (long long)s.rhi,
        (unsigned long)s.hdel, (unsigned long)s.hadd, (unsigned long)s.hsame, (unsigned long)s.tdel, (unsigned long)s.tnew,
        (unsigned long)s.tsame, (long long)s.newest, (unsigned long)s.hist_bytes, (unsigned long)s.fs_free);
}
