/* xlog.c — журнал: flash-раздел, FreeRTOS-таск, NVS, HTTP-обвязка */
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_http_server.h"
#include "http_io_gate.h"
#include "net_time.h"
#include "journal_calib.h"
#include "xlog_part.h"
#include "xlog_ring.h"
#include "xlog.h"

#include "sdkconfig.h"
#if CONFIG_RADEX_VARIANT_USB
#include "esp_ota_ops.h"
#include "xh.h"
#include "xlog_sync.h"
#include "radon_stats.h"

static uint8_t *s_ibuf;
static uint32_t s_xl_rst;
static xsync_anchor_t s_anchor;
static volatile int64_t s_err_us;
static volatile int s_raw;   /* rc15 D3: идёт выгрузка raw */
#endif
static const char *TAG = "xlog";
static const esp_partition_t *s_part;
static xlog_ring_t s_ring;
static xlog_ops_t s_ops;
static QueueHandle_t s_q;
static SemaphoreHandle_t s_mx;          /* краткая блокировка полей s_ring */
static volatile int s_starting;         /* 1 от xlog_start до конца ring_open в таске */
static volatile uint32_t s_q_drop, s_off_drop;
static volatile int s_format_req;

typedef struct {
    int64_t ts;
    int64_t dev;
    float radon, avg, temp, hum;
    uint32_t up;
    char src;
    uint8_t valid;
} xlog_item_t;

/* ── ops для xlog_part_open ─────────────────────────────────────── */

static const void *x_find(void *ctx, const char *label)
{
    (void)ctx;
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_ANY, label);
}

static int x_reg(void *ctx, uint32_t off, uint32_t size,
                 const char *label, int subtype, const void **out)
{
    (void)ctx;
    const esp_partition_t *p = NULL;
    esp_err_t err = esp_partition_register_external(
                        NULL, off, size, label,
                        ESP_PARTITION_TYPE_DATA,
                        (esp_partition_subtype_t)subtype, &p);
    *out = p;
    return (int)err;
}

/* ── ops для xlog_ring (чтение/запись/стирание flash) ──────────── */

static void ring_lock(void);
static void ring_unlock(void);

#if CONFIG_RADEX_VARIANT_USB
/* rc15 R1: проход по журналу отдаёт процессор каждые XL_YIELD_SECT чтений сектора: 16 секторов — до 2032 записей, около 150 мс по замеру 737 мс на 10 010 записей; сторож задач — 10 с */
#define XL_YIELD_SECT 16u
static uint32_t s_yield_n;

static void xl_yield(size_t n)
{
    if (n == XLOG_SECTOR) {
        s_yield_n++;
        if ((s_yield_n % XL_YIELD_SECT) == 0u) {
            /* тик, не 0: idle-задача сбрасывает сторож */
            vTaskDelay(1);
        }
    }
}
#endif

static int x_read(void *ctx, uint32_t off, void *buf, size_t n)
{
    (void)ctx;
    int rc = esp_partition_read(s_part, off, buf, n) == ESP_OK ? 0 : -1;
#if CONFIG_RADEX_VARIANT_USB
    if (s_starting) {
        /* открытие и загрузка: запись в это время отклоняется */
        xl_yield(n);
    }
#endif
    return rc;
}

#if CONFIG_RADEX_VARIANT_USB
/* rc15 R1: обход для синхронизации — замок журнала только на время чтения одного куска, между кусками журнал пишется */
static int x_read_lk(void *ctx, uint32_t off, void *buf, size_t n)
{
    (void)ctx;
    ring_lock();
    int rc = esp_partition_read(s_part, off, buf, n) == ESP_OK ? 0 : -1;
    ring_unlock();
    xl_yield(n);
    return rc;
}
#endif
static int x_write(void *ctx, uint32_t off, const void *buf, size_t n)
{
    (void)ctx;
    return esp_partition_write(s_part, off, buf, n) == ESP_OK ? 0 : -1;
}

static int x_erase(void *ctx, uint32_t off, size_t n)
{
    (void)ctx;
    return esp_partition_erase_range(s_part, off, n) == ESP_OK ? 0 : -1;
}

/* ── NVS: один ключ "boot" (u16) ────────────────────────────────── */

static uint16_t nvs_boot_get(void)
{
    nvs_handle_t h;
    uint16_t v = 0;
    if (nvs_open("xlog", NVS_READONLY, &h) != ESP_OK) return 0;
    esp_err_t e = nvs_get_u16(h, "boot", &v);
    nvs_close(h);
    return (e == ESP_OK) ? v : 0;
}

static void nvs_boot_put(uint16_t v)
{
    nvs_handle_t h;
    if (nvs_open("xlog", NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t e = nvs_set_u16(h, "boot", v);
    if (e != ESP_OK) ESP_LOGW(TAG, "NVS xlog/boot: %s", esp_err_to_name(e));
    e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) ESP_LOGW(TAG, "nvs_commit: %s", esp_err_to_name(e));
}

/* ── вспомогательные ────────────────────────────────────────────── */

static void ring_lock(void)   { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void ring_unlock(void) { xSemaphoreGive(s_mx); }

static const char *state_name(int st)
{
    if (s_starting) return "start";
    switch (st) {
        case XS_OFF:     return "off";
        case XS_OK:      return "ok";
        case XS_FOREIGN: return "foreign";
        case XS_FULL:    return "full";
        case XS_ERROR:   return "error";
        default:         return "?";
    }
}

#if CONFIG_RADEX_VARIANT_USB

static void xl_rst_load_inc(int inc)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("radon", inc ? NVS_READWRITE : NVS_READONLY, &h);
    if (err != ESP_OK) {
        s_xl_rst = 0;
        return;
    }
    uint32_t v = 0;
    err = nvs_get_u32(h, "xl_rst", &v);
    if (err != ESP_OK)
        v = 0;
    s_xl_rst = v;
    if (inc) {
        s_xl_rst++;
        nvs_set_u32(h, "xl_rst", s_xl_rst);
        nvs_commit(h);
    }
    nvs_close(h);
}

static int xl_load_cb(void *u, const uint8_t rec[32])
{
    (void)u;
    xh_load_rec(rec);
    xlog_arch_t a;
    if (xlog_arch_unpack(rec, &a))
        xsync_anchor_load(&s_anchor, &a);
    return 0;
}


static bool s_img_seen;   /* rc15 D5: в этом запуске образ был «на проверке»; признак снимает только явный VALID */

/* rc15: образ после обновления ещё не подтверждён — возможен откат на прежнюю прошивку, её журнал не стирать.
   D5: неясный ответ — «не подтверждён», повтор через секунду в цикле задачи. ESP_ERR_NOT_FOUND (esp_ota_ops.c:1294-1309) — и нет записи,
   и otadata не прочитана; записи нет штатно только при чистой otadata (обе копии 0xFF, прошивка кабелем без записи загрузчика). */
static bool xl_image_pending(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run == NULL) {
        return true;
    }

    esp_ota_img_states_t st;
    esp_err_t e = esp_ota_get_state_partition(run, &st);
    if (e == ESP_OK) {
        if (st == ESP_OTA_IMG_PENDING_VERIFY) {
            s_img_seen = true;
        } else if (st == ESP_OTA_IMG_VALID) {
            s_img_seen = false;
        }
        return s_img_seen;
    }

    if (e == ESP_ERR_NOT_SUPPORTED) {
        return false;   /* не OTA-раздел: откатывать некуда */
    }

    if (e != ESP_ERR_NOT_FOUND || s_img_seen) {
        return true;
    }

    const esp_partition_t *od = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    if (od == NULL) {
        return true;
    }

    for (size_t i = 0; i < 2; ++i) {
        esp_ota_select_entry_t s;
        esp_err_t re = esp_partition_read(od, (size_t)i * XLOG_SECTOR, &s, sizeof(s));   /* копии otadata — по сектору, как read_otadata в esp_ota_ops.c */
        if (re != ESP_OK) {
            return true;
        }
        if (s.ota_seq != UINT32_MAX &&
            (s.ota_state == (uint32_t)ESP_OTA_IMG_PENDING_VERIFY ||
             s.ota_state == (uint32_t)ESP_OTA_IMG_NEW)) {
            return true;
        }
    }

    return false;
}
/* rc15: сектора 0..3 с метками формата стираются последними — пока цела чужая метка, открытие даёт XS_FOREIGN и прерванное
   стирание продолжается после перезапуска. Каждое стирание проверяется чтением; отказ — -1, повтор через 60 с. */
static int xl_format_all(uint8_t *buf)
{
    for (uint32_t k = 0; k < XLOG_NSECT; k++) {
        uint32_t i = (k + XLOG_RING_FIRST) % XLOG_NSECT;
        size_t off = (size_t)i * XLOG_SECTOR;
        esp_err_t err = esp_partition_read(s_part, off, buf, XLOG_SECTOR);
        if (err != ESP_OK || !xlog_blank(buf, XLOG_SECTOR)) {
            err = esp_partition_erase_range(s_part, off, XLOG_SECTOR);
            if (err == ESP_OK)
                err = esp_partition_read(s_part, off, buf, XLOG_SECTOR);
            if (err != ESP_OK || !xlog_blank(buf, XLOG_SECTOR)) {
                ESP_LOGE(TAG, "формат: сектор %u не стёрт", (unsigned)i);
                return -1;
            }
        }
        if ((k & 15u) == 15u)
            vTaskDelay(1);   /* тик, не 0: иначе idle-задача не получает время (TWDT) */
    }
    return 0;
}

static void xl_usb_after_open(uint8_t *buf)
{
    xl_rst_load_inc(0);

    if (xsync_open_policy(s_ring.state == XS_OK, s_ring.state == XS_FOREIGN) == XSYNC_OPEN_FORMAT) {
        if (xl_image_pending()) {
            ESP_LOGW(TAG, "журнал другого варианта прошивки: формат отложен до подтверждения образа");
            return;
        }
        ESP_LOGW(TAG, "журнал %s (не журнал формата %u) — переформатирую: переход с другого варианта прошивки",
                 state_name(s_ring.state), (unsigned)XLOG_FMT);
        ring_lock();
        int busy = s_raw;   /* rc15 D3: идёт выгрузка raw — формат после неё, цикл задачи повторит */
        if (!busy)
            s_ring.state = XS_OFF;
        ring_unlock();
        if (busy)
            return;
        /* повтор — веткой ошибки открытия, через 60 с */
        if (xl_format_all(buf) != 0) {
            ring_lock();
            s_ring.state = XS_ERROR;
            ring_unlock();
            return;
        }
        uint16_t nb = nvs_boot_get();
        ring_lock();
        xlog_ring_open(&s_ring, &s_ops, buf, nb);
        if (s_ring.state == XS_OK)
            xlog_ring_count(&s_ring);
        ring_unlock();
        if (s_ring.state == XS_OK) {
            nvs_boot_put(s_ring.boot);
            xl_rst_load_inc(1);
        }
    }

    if (s_ring.state != XS_OK)
        return;

    ring_lock();
    s_ring.evict = xh_evict;
    s_ring.evict_u = NULL;
    ring_unlock();

    xh_clear();
    memset(&s_anchor, 0, sizeof s_anchor);
    xh_bulk_begin();   /* В6: одна сортировка на всю загрузку */
    int64_t t0 = esp_timer_get_time();
    /* rc15 R1: без замка журнала — пока s_starting, запись отклоняется; x_read отдаёт процессор каждые XL_YIELD_SECT секторов */
    int k = xlog_ring_iter(&s_ops, buf, s_ring.head, s_ring.head_seq, s_ring.pos, xl_load_cb, NULL);
    xh_bulk_end();
    if (k < 0) {
        /* rc15: журнал прочитан не весь — неполная копия и якорь не публикуются, открытие и загрузка повторятся через 60 с */
        xh_clear();
        memset(&s_anchor, 0, sizeof s_anchor);
        ring_lock();
        s_ring.state = XS_ERROR;
        ring_unlock();
        ESP_LOGE(TAG, "загрузка истории: отказ чтения журнала, повтор через 60 с");
        return;
    }
    radon_stats_bump_generation();
    ESP_LOGI(TAG, "копия истории: %d записей журнала, %u строк, %lld мс",
             k, (unsigned)xh_rows(), (long long)((esp_timer_get_time() - t0) / 1000));
}
#endif
static void ring_open_now(uint8_t *buf)
{
    uint16_t nb = nvs_boot_get();
    ring_lock();
    xlog_ring_open(&s_ring, &s_ops, buf, nb);
    if (s_ring.state == XS_OK)
        xlog_ring_count(&s_ring);
    ring_unlock();
    if (s_ring.state == XS_OK)
        nvs_boot_put(s_ring.boot);   /* до первой записи записей */
    ESP_LOGI(TAG, "ring: state=%s boot=%u head=%d pos=%u records=%u torn=%u created=%d meta_rebuilt=%d",
             state_name(s_ring.state), (unsigned)s_ring.boot, (int)s_ring.head,
             (unsigned)s_ring.pos, (unsigned)s_ring.records,
             (unsigned)s_ring.torn, (int)s_ring.created, (int)s_ring.meta_rebuilt);
}

/* ── фоновый таск ───────────────────────────────────────────────── */

static void xlog_task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_malloc(XLOG_SECTOR, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "не удалось выделить буфер сектора");
        s_ring.state = XS_OFF;
        s_starting = 0;
        vTaskDelete(NULL);
    }

    ring_open_now(buf);
    #if CONFIG_RADEX_VARIANT_USB
    xl_usb_after_open(buf);   /* Э2.3: формат, копия, якорь */
#endif
    s_starting = 0;

    /* разбор М3: ошибка при открытии тоже повторяется через 60 с (открытием заново) */
    int open_err = (s_ring.state == XS_ERROR);
    int64_t err_us = open_err ? (esp_timer_get_time() | 1) : 0;
    for (;;) {
        xlog_item_t it;
        BaseType_t got = xQueueReceive(s_q, &it, pdMS_TO_TICKS(1000));

        /* запрос форматирования */
        if (s_format_req) {
#if !CONFIG_RADEX_VARIANT_USB   /* rc15: в USB чужой журнал форматирует xl_usb_after_open, после подтверждения образа */
            if (s_ring.state == XS_FOREIGN) {
                ESP_LOGW(TAG, "format: стираем журнал");
                ring_lock(); s_ring.state = XS_OFF; ring_unlock();   /* М4: raw/format во время стирания — 409 */
                for (uint32_t i = 0; i < XLOG_NSECT; i++) {
                    if (esp_partition_erase_range(s_part, i * XLOG_SECTOR, XLOG_SECTOR) != ESP_OK) {
                        ESP_LOGE(TAG, "erase sector %u failed", (unsigned)i);
                        break;
                    }
                    if ((i & 0xF) == 0) vTaskDelay(1);
                }
                ring_open_now(buf);
            }
#endif
            s_format_req = 0;
        }

        #if CONFIG_RADEX_VARIANT_USB
    if (s_err_us != 0) {
        err_us = s_err_us;
        s_err_us = 0;
        open_err = 1;   /* rc15 D1, D2: исход записи или стирания неясен — повтор открывает журнал заново и перечитывает копию */
    }
        if (s_ring.state == XS_FOREIGN && !s_raw && !xl_image_pending()) {   /* rc15: образ подтверждён — отложенный формат */
            s_starting = 1;
            xl_usb_after_open(buf);
            s_starting = 0;
            open_err = (s_ring.state == XS_ERROR);
            err_us = open_err ? (esp_timer_get_time() | 1) : 0;
        }
#endif
        /* повтор после XS_ERROR, выдержка 60 с */
        if (s_ring.state == XS_ERROR && err_us != 0 &&
            esp_timer_get_time() - err_us >= 60000000LL) {
            if (open_err) {
#if CONFIG_RADEX_VARIANT_USB
                uint32_t wf = s_ring.wr_fail;   /* rc15: счётчик отказов записи переживает повторное открытие */
                s_starting = 1;   /* синхронизация ждёт загрузки копии */
                ring_open_now(buf);
                xl_usb_after_open(buf);   /* В4: после удачного повтора — копия; чужой журнал — формат */
                s_ring.wr_fail += wf;
                s_starting = 0;
#else
                ring_open_now(buf);
#endif
                open_err = (s_ring.state == XS_ERROR);
            } else {
                ring_lock();
                s_ring.state = XS_OK;
                ring_unlock();
            }
            err_us = open_err ? (esp_timer_get_time() | 1) : 0;
            ESP_LOGW(TAG, "retry after write error");
        }

        if (got != pdTRUE) continue;
        if (s_ring.state != XS_OK) { s_off_drop++; continue; }

        uint8_t rec[32];
        xlog_live_pack(rec, it.valid, it.ts, it.src, it.up,
                       it.radon, it.avg, it.dev, it.temp, it.hum,
                       s_ring.boot);

        ring_lock();
        int rc = xlog_ring_append(&s_ring, rec);
        int st = s_ring.state;
        ring_unlock();

        if (rc != 0) {
            if (st == XS_ERROR) {
                err_us = esp_timer_get_time();
                if (err_us == 0) err_us = 1;
                ESP_LOGE(TAG, "write failed, retry in 60 s");
            } else if (st == XS_FULL) {
                ESP_LOGE(TAG, "journal full");
            }
        }
    }
}

/* ── публичный API ──────────────────────────────────────────────── */

void xlog_start(void)
{
    xlog_part_ops_t po = { .find = x_find, .reg = x_reg, .ctx = NULL };
    const void *out = NULL;
    int rc = xlog_part_open(&po, "radexlog", XLOG_OFF, XLOG_SIZE, XLOG_SUBTYPE, &out);
    if (rc != 0 || out == NULL) {
        ESP_LOGW(TAG, "partition open failed: %s", esp_err_to_name((esp_err_t)rc));
        s_ring.state = XS_OFF;
        return;
    }
    s_part = (const esp_partition_t *)out;

    s_ops = (xlog_ops_t){ x_read, x_write, x_erase, NULL };
    s_mx  = xSemaphoreCreateMutex();
    s_q   = xQueueCreate(16, sizeof(xlog_item_t));
    if (s_mx == NULL || s_q == NULL) {
        ESP_LOGE(TAG, "mutex/queue alloc failed");
        s_ring.state = XS_OFF;
        s_q = NULL;
        return;
    }

    #if CONFIG_RADEX_VARIANT_USB
    xh_init();   /* Э2.4: копия истории в PSRAM до открытия журнала */
#endif
    s_starting = 1;
    if (xTaskCreate(xlog_task, "xlog", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        s_starting = 0;
        s_ring.state = XS_OFF;
    }
}

#if !CONFIG_RADEX_VARIANT_USB   /* Э2.2: LIVE пишет только BLE-вариант */
void xlog_add_live(time_t now, int64_t dev, float radon,
                   float radon_avg, float temp, float hum)
{
    if (s_q == NULL || (!s_starting && s_ring.state != XS_OK)) {
        s_off_drop++;
        return;
    }

    xlog_item_t it;
    it.ts    = (int64_t)now;
    it.dev   = dev;
    it.radon = radon;
    it.avg   = radon_avg;
    it.temp  = temp;
    it.hum   = hum;
    it.up    = (uint32_t)(esp_timer_get_time() / 1000000);
    it.valid = radex_time_valid(now) ? 1 : 0;

    net_time_source_t src = net_time_source();
    switch (src) {
        case TIME_SRC_SNTP:    it.src = 'n'; break;
        case TIME_SRC_BROWSER: it.src = 'b'; break;
        case TIME_SRC_MANUAL:  it.src = 'm'; break;
        default:               it.src = 'u'; break;
    }

    if (xQueueSend(s_q, &it, 0) != pdTRUE)
        s_q_drop++;
}

#endif   /* !CONFIG_RADEX_VARIANT_USB */
int xlog_stats_json(char *buf, size_t n)
{
    unsigned free_val = 0;
    if (!s_starting && s_ring.state != XS_OFF && s_ring.state != XS_FOREIGN)
        free_val = (unsigned)xlog_ring_free(&s_ring);

    return snprintf(buf, n,
        "\"xlog_state\":\"%s\","
        "\"xlog_n\":%u,"
        "\"xlog_torn\":%u,"
        "\"xlog_wr_fail\":%u,"
        "\"xlog_q_drop\":%u,"
        "\"xlog_off_drop\":%u,"
        "\"xlog_free\":%u,"
        "\"xlog_head\":%d,"
        "\"xlog_boot\":%u,"
        "\"xlog_meta_rebuilt\":%d",
        state_name(s_ring.state),
        (unsigned)s_ring.n,
        (unsigned)s_ring.torn,
        (unsigned)s_ring.wr_fail,
        (unsigned)s_q_drop,
        (unsigned)s_off_drop,
        free_val,
        (int)s_ring.head,
        (unsigned)s_ring.boot,
        (int)s_ring.meta_rebuilt);
}

#if CONFIG_RADEX_VARIANT_USB

int xlog_append_rec(const uint8_t rec[32])
{
    if (s_q == NULL || s_starting)   /* rc15 R1: открытие и загрузка идут без замка журнала */
        return -1;
    ring_lock();
    int rc;
    if (!s_starting && s_ring.state == XS_OK)
        rc = xlog_ring_append(&s_ring, rec);
    else
        rc = -1;
    int st = s_ring.state;
    ring_unlock();
    if (rc != 0 && st == XS_ERROR)
        s_err_us = esp_timer_get_time() | 1;
    return rc;
}

int xlog_iter_all(int (*cb)(void *c, const uint8_t rec[32]), void *c)
{
    static const xlog_ops_t lk_ops = { x_read_lk, NULL, NULL, NULL };   /* rc15 R1: замок на чтение одного куска */
    if (s_ibuf == NULL)
        s_ibuf = heap_caps_malloc(XLOG_SECTOR, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ibuf == NULL || s_starting || s_ring.state != XS_OK)
        return -1;
    ring_lock();
    int head = s_ring.head;
    uint32_t head_seq = s_ring.head_seq;
    uint32_t pos = s_ring.pos;
    ring_unlock();
    int k = xlog_ring_iter(&lk_ops, s_ibuf, head, head_seq, pos, cb, c);
    return k < 0 ? -1 : k;
}
bool xlog_usb_ready(void)
{
    return !s_starting && s_q != NULL && s_ring.state == XS_OK;
}

bool xlog_anchor_get(xsync_anchor_t *a)
{
    if (s_starting)
        return false;
    *a = s_anchor;
    return true;
}

int xlog_usb_json(char *buf, size_t n)
{
    int k = snprintf(buf, n, "\"xlog_fmt\":%u,\"xl_rst\":%u,", (unsigned)XLOG_FMT, (unsigned)s_xl_rst);
    if (k <= 0 || (size_t)k >= n)
        return -1;
    int m = xh_stats_json(buf + k, n - (size_t)k);
    if (m < 0)
        return -1;
    return k + m;
}

#endif
/* ── HTTP-хелпер ────────────────────────────────────────────────── */

static __attribute__((unused)) esp_err_t send_409(httpd_req_t *req)
{
    char body[64];
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    (void)snprintf(body, sizeof(body),
                   "{\"error\":\"state\",\"xlog_state\":\"%s\"}",
                   state_name(s_ring.state));
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

typedef struct { httpd_req_t *req; size_t len; int err; char out[1024]; } csv_ctx_t;

static int csv_row(void *u, const uint8_t rec[32])
{
    csv_ctx_t *c = (csv_ctx_t *)u;
    xlog_live_t o;
    if (!xlog_live_unpack(rec, &o)) return 0;

    char tb[12] = "", eb[12] = "", hb[8] = "", db[12] = "";

    if (o.flags & XLOG_F_TS_OK)
        snprintf(tb, sizeof tb, "%u", (unsigned)o.ts);
    if (o.t10 != XLOG_T10_NONE)
        snprintf(eb, sizeof eb, "%.1f", o.t10 / 10.0);
    if (o.rh != XLOG_RH_NONE)
        snprintf(hb, sizeof hb, "%u", (unsigned)o.rh);
    if (o.flags & XLOG_F_DEV_OK)
        snprintf(db, sizeof db, "%u", (unsigned)o.dev);

    char line[128];
    int k = snprintf(line, sizeof line,
                     "%u,%u,%s,%c,%.2f,%.2f,%s,%s,%s,%u\n",
                     (unsigned)o.boot, (unsigned)o.up, tb,
                     o.tsrc ? o.tsrc : 'u',
                     (double)o.radon, (double)o.avg,
                     eb, hb, db, (unsigned)o.flags);
    if (k <= 0 || k >= (int)sizeof line) return 0;

    if (c->len + (size_t)k > sizeof c->out) {
        if (httpd_resp_send_chunk(c->req, c->out, c->len) != ESP_OK) {
            c->err = 1;
            return 1;
        }
        c->len = 0;
    }
    memcpy(c->out + c->len, line, (size_t)k);
    c->len += (size_t)k;
    return 0;
}

esp_err_t xlog_http_csv(httpd_req_t *req)
{
    if (s_starting || s_q == NULL ||
        s_ring.state == XS_OFF || s_ring.state == XS_FOREIGN)
        return send_409(req);

    if (!http_io_gate_enter_wait_or_503(req, 3000)) return ESP_OK;

    int head;
    uint32_t hs, pos;
    ring_lock();
    head = s_ring.head;
    hs   = s_ring.head_seq;
    pos  = s_ring.pos;
    ring_unlock();

    uint8_t *sb = (uint8_t *)heap_caps_malloc(XLOG_SECTOR, MALLOC_CAP_8BIT);
    csv_ctx_t *c = (csv_ctx_t *)heap_caps_malloc(sizeof *c, MALLOC_CAP_8BIT);
    if (sb == NULL || c == NULL) {
        heap_caps_free(sb);
        heap_caps_free(c);
        http_io_gate_leave();
        return httpd_resp_send_500(req);
    }

    c->req = req;
    c->len = 0;
    c->err = 0;

    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"journal.csv\"");

    esp_err_t rc = httpd_resp_send_chunk(req,
        "boot,up,time,tsrc,radon,radon_avg,temp,hum,dev_time,flags\n",
        HTTPD_RESP_USE_STRLEN);

    if (rc == ESP_OK) {
        int k = xlog_ring_iter(&s_ops, sb, head, hs, pos, csv_row, c);
        if (k >= 0 && !c->err && c->len > 0)
            rc = httpd_resp_send_chunk(req, c->out, c->len);
        if (k < 0 || c->err)
            rc = ESP_FAIL;
    }

    if (rc == ESP_OK) {
        rc = httpd_resp_send_chunk(req, NULL, 0);
    } else {
        ESP_LOGW(TAG, "journal.csv: отказ чтения или отправки");
    }

    heap_caps_free(sb);
    heap_caps_free(c);
    http_io_gate_leave();
    return rc;
}


esp_err_t xlog_http_raw(httpd_req_t *req)
{
    if (s_part == NULL || s_starting || s_ring.state != XS_FOREIGN)
        return send_409(req);

    if (!http_io_gate_enter_wait_or_503(req, 3000)) return ESP_OK;

    uint8_t *b = (uint8_t *)heap_caps_malloc(XLOG_SECTOR, MALLOC_CAP_8BIT);
    if (b == NULL) {
        http_io_gate_leave();
        return httpd_resp_send_500(req);
    }
#if CONFIG_RADEX_VARIANT_USB
    /* rc15 D3: выгрузка и смена формата исключают друг друга; признак ставится под замком журнала, где формат меняет состояние */
    ring_lock();
    int busy = s_starting || s_ring.state != XS_FOREIGN;
    if (!busy)
        s_raw = 1;
    ring_unlock();
    if (busy) {
        heap_caps_free(b);
        http_io_gate_leave();
        return send_409(req);
    }
#endif

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"radexlog.bin\"");

    esp_err_t rc = ESP_OK;
    for (uint32_t off = 0; off < XLOG_SIZE && rc == ESP_OK; off += XLOG_SECTOR) {
        if (esp_partition_read(s_part, off, b, XLOG_SECTOR) != ESP_OK) {
            rc = ESP_FAIL;
            break;
        }
        rc = httpd_resp_send_chunk(req, (const char *)b, XLOG_SECTOR);
    }

    if (rc == ESP_OK)
        rc = httpd_resp_send_chunk(req, NULL, 0);

#if CONFIG_RADEX_VARIANT_USB
    s_raw = 0;
#endif
    heap_caps_free(b);
    http_io_gate_leave();
    return rc;
}

esp_err_t xlog_http_format(httpd_req_t *req)
{
    if (s_part == NULL || s_starting || s_ring.state != XS_FOREIGN || s_format_req)
        return send_409(req);
#if CONFIG_RADEX_VARIANT_USB
    /* rc15 D4: в USB чужой журнал форматируется сам после подтверждения образа; ручной запрос — отказ со своей причиной */
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"error\":\"format_auto\",\"reason\":\"wait_image_confirm\",\"xlog_state\":\"foreign\"}");
#else
    /* М5: свой заголовок — простой межсайтовый POST из браузера его не пошлёт */
    if (httpd_req_get_hdr_value_len(req, "X-Radexlog-Erase") == 0)
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "header X-Radexlog-Erase required");

    if (!http_io_gate_enter_wait_or_503(req, 3000)) return ESP_OK;
    char b[32];
    int len = httpd_req_recv(req, b, sizeof(b) - 1);
    if (len <= 0) {
        http_io_gate_leave();
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    }

    b[len] = '\0';
    while (len > 0 && (b[len - 1] == '\r' || b[len - 1] == '\n'))
        b[--len] = '\0';

    if (strcmp(b, "ERASE-RADEXLOG") != 0) {
        http_io_gate_leave();
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body must be ERASE-RADEXLOG");
    }

    s_format_req = 1;
    ESP_LOGW(TAG, "format requested");
    http_io_gate_leave();

    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
#endif
}
