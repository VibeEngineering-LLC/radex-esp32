#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <setjmp.h>
#include "idf_stubs.h"
#include "esp_ota_ops.h"

#define ESP_PARTITION_SUBTYPE_ANY 0xff
#define MALLOC_CAP_INTERNAL 0
#define heap_caps_free free
typedef void *QueueHandle_t;

static jmp_buf TJB;
static int Q_LEFT;
static int OTA_CONFIRM_AT = -1;
static void (*H_Q)(int left);   /* called on every pass of the task loop */

static void *xQueueCreate(int n, size_t s) { (void)n; (void)s; return (void *)&Q_LEFT; }
static void *xSemaphoreCreateMutex(void) { return (void *)&Q_LEFT; }
static int xQueueReceive(QueueHandle_t q, void *it, TickType_t t) {
    (void)q; (void)it; (void)t;
    if (OTA_CONFIRM_AT >= 0 && Q_LEFT == OTA_CONFIRM_AT)
        STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    if (H_Q) H_Q(Q_LEFT);
    if (Q_LEFT-- <= 0) longjmp(TJB, 1);
    STUB_US += 1000000;
    return pdFALSE;
}
static int xQueueSend(QueueHandle_t q, const void *it, TickType_t t) {
    (void)q; (void)it; (void)t;
    return pdFALSE;
}
static void vTaskDelete(void *h) { (void)h; longjmp(TJB, 2); }
#define xTaskCreate(f, n, s, a, p, h) pdPASS

static esp_err_t nvs_get_u16(nvs_handle_t h, const char *k, uint16_t *v) {
    int64_t x; esp_err_t r = nvs_get_i64(h, k, &x);
    if (r == ESP_OK) *v = (uint16_t)x;
    return r;
}
static esp_err_t nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v) {
    (void)h; stub_nvs_set(k, (int64_t)v); return ESP_OK;
}
static esp_err_t nvs_get_u32(nvs_handle_t h, const char *k, uint32_t *v) {
    int64_t x; esp_err_t r = nvs_get_i64(h, k, &x);
    if (r == ESP_OK) *v = (uint32_t)x;
    return r;
}
static esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v) {
    (void)h; stub_nvs_set(k, (int64_t)v); return ESP_OK;
}

#define esp_partition_register_external(...) ESP_FAIL

#define HTTPD_RESP_USE_STRLEN -1
#define HTTPD_403_FORBIDDEN 403
#define HTTPD_400_BAD_REQUEST 400
static inline esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s) { (void)r;(void)s; return ESP_OK; }
static inline esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *s) { (void)r;(void)s; return ESP_OK; }
static inline esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *a, const char *b) { (void)r;(void)a;(void)b; return ESP_OK; }
static inline esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, long n) { (void)r;(void)b;(void)n; return ESP_OK; }
static inline esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *b, long n) { (void)r;(void)b;(void)n; return ESP_OK; }
static inline esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *s) { (void)r;(void)s; return ESP_OK; }
static inline esp_err_t httpd_resp_send_500(httpd_req_t *r) { (void)r; return ESP_OK; }
static inline esp_err_t httpd_resp_send_err(httpd_req_t *r, int code, const char *s) { (void)r;(void)code;(void)s; return ESP_OK; }
static inline size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *s) { (void)r;(void)s; return 0; }
static inline int httpd_req_recv(httpd_req_t *r, char *b, long n) { (void)r;(void)b;(void)n; return 0; }

static uint8_t FL[0x400000], SN[0x400000];
static int F_BUDGET = -1;
static int F_NOERASE;
static int F_BAD = -1, F_BADN = -1;
static int F_RSECT = -1, F_RSKIP, F_RN;
static int F_C32;
static int F_PART;
static void (*H_ERASE)(void);
static esp_partition_t OD_PART;
static uint8_t OD[8192];
static int OD_FAIL;
static int LK, LK_RD, LK_RD_MAX, RD_RUN, RD_RUN_MAX;
static long CH_N, CH_DIFF, CH_FAIL_AT = -1;
static void (*H_CHUNK)(long n);
static char ST_STATUS[40], ST_BODY[200];

static esp_err_t t_send_chunk(httpd_req_t *r, const char *b, long n)
{
    (void)r;
    if (b == NULL || n <= 0)
        return ESP_OK;
    if (CH_N == CH_FAIL_AT)
        return ESP_FAIL;
    if (memcmp(b, SN + CH_N * 4096, 4096) != 0)
        CH_DIFF++;
    CH_N++;
    if (H_CHUNK)
        H_CHUNK(CH_N);
    return ESP_OK;
}

static esp_err_t t_set_status(httpd_req_t *r, const char *s)
{
    (void)r;
    snprintf(ST_STATUS, sizeof ST_STATUS, "%s", s);
    return ESP_OK;
}

static esp_err_t t_sendstr(httpd_req_t *r, const char *s)
{
    (void)r;
    snprintf(ST_BODY, sizeof ST_BODY, "%s", s);
    return ESP_OK;
}

static esp_err_t t_send(httpd_req_t *r, const char *b, long n)
{
    (void)r;
    (void)n;
    snprintf(ST_BODY, sizeof ST_BODY, "%s", b);
    return ESP_OK;
}

#define httpd_resp_send_chunk t_send_chunk
#define httpd_resp_set_status t_set_status
#define httpd_resp_sendstr t_sendstr
#define httpd_resp_send t_send

static void t_delay(TickType_t t)
{
    (void)t;
    RD_RUN = 0;
}

static BaseType_t t_take(void)
{
    LK = 1;
    LK_RD = 0;
    return pdTRUE;
}

static BaseType_t t_give(void)
{
    LK = 0;
    return pdTRUE;
}

#define vTaskDelay(t) t_delay(t)
#define xSemaphoreTake(h, t) ((void)(h), (void)(t), t_take())
#define xSemaphoreGive(h) ((void)(h), t_give())

static const esp_partition_t *t_find(esp_partition_type_t t, int st, const char *l)
{
    if (l == NULL)
        return &OD_PART;
    return esp_partition_find_first(t, (esp_partition_subtype_t)st, l);
}

#define esp_partition_find_first t_find

static esp_err_t fm_read(const esp_partition_t *p, size_t off, void *b, size_t n)
{
    if (p == &OD_PART) {
        if (OD_FAIL)
            return ESP_FAIL;
        memcpy(b, OD + off, n);
        return ESP_OK;
    }
    if (n == 32 && F_C32 > 0) {
        F_C32--;
        return ESP_FAIL;
    }
    if (n == 4096 && off / 4096 == (size_t)F_RSECT) {
        if (F_RSKIP > 0) {
            F_RSKIP--;
        } else if (F_RN > 0) {
            F_RN--;
            return ESP_FAIL;
        }
    }
    if (n == 4096) {
        RD_RUN++;
        if (RD_RUN > RD_RUN_MAX)
            RD_RUN_MAX = RD_RUN;
        if (LK) {
            LK_RD++;
            if (LK_RD > LK_RD_MAX)
                LK_RD_MAX = LK_RD;
        }
    }
    memcpy(b, FL + off, n);
    return ESP_OK;
}

static esp_err_t fm_write(const esp_partition_t *p, size_t off, const void *b, size_t n)
{
    const uint8_t *src = (const uint8_t *)b;
    size_t i;

    (void)p;
    for (i = 0; i < n; i++)
        FL[off + i] &= src[i];
    return ESP_OK;
}

static esp_err_t fm_erase(const esp_partition_t *p, size_t off, size_t n)
{
    (void)p;
    if (H_ERASE)
        H_ERASE();
    if (F_PART > 0) {
        F_PART--;
        memset(FL + off, 0xFF, n / 2);
        return ESP_FAIL;
    }
    if (F_NOERASE)
        return ESP_FAIL;
    if (off / 4096 == (size_t)F_BAD && F_BADN != 0) {
        if (F_BADN > 0)
            F_BADN--;
        return ESP_FAIL;
    }
    if (F_BUDGET == 0) {
        memset(FL + off, 0xFF, n / 2);
        longjmp(TJB, 3);
    }
    if (F_BUDGET > 0)
        F_BUDGET--;
    memset(FL + off, 0xFF, n);
    return ESP_OK;
}

#define esp_partition_read fm_read
#define esp_partition_write fm_write
#define esp_partition_erase_range fm_erase
#include "../../main/xlog.c"

static xh_row_t ROWS[XLOG_CAP];
static xhc_t C = { ROWS, 0, XLOG_CAP, 0 };
bool xh_init(void) { return true; }
void xh_clear(void) { C.n = 0; }
void xh_load_rec(const uint8_t rec[32]) { xhc_bulk_rec(&C, rec); }
void xh_bulk_begin(void) {}
void xh_bulk_end(void) { xhc_bulk_end(&C); }
uint32_t xh_rows(void) { return C.n; }
void xh_evict(void *u, const uint8_t *sec) { (void)u; xhc_evict_sector(&C, sec); }
int xh_stats_json(char *b, size_t n) { (void)b; (void)n; return 0; }
void radon_stats_bump_generation(void) {}
bool http_io_gate_enter_wait_or_503(httpd_req_t *r, uint32_t ms) { (void)r; (void)ms; return true; }
void http_io_gate_leave(void) {}

static int fails;
#define CHECK(cond, msg) do { \
    if (cond) { printf("ok: %s\n", msg); } \
    else { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
} while (0)

static int run(int passes) {
    s_part = &STUB_PART;
    s_ops = (xlog_ops_t){ x_read, x_write, x_erase, NULL };
    s_mx = xSemaphoreCreateMutex();
    s_q = xQueueCreate(16, 1);
    memset(&s_ring, 0, sizeof s_ring);
    s_err_us = 0;
    s_format_req = 0;
    C.n = 0;
    C.pend = 0;
    s_starting = 1;
    Q_LEFT = passes;
    volatile int j = setjmp(TJB);
    if (j == 0) xlog_task(NULL);
    return (int)j;
}

static uint8_t MKB[4096];
static uint32_t live_n, arch_n;
static int cnt_cb(void *u, const uint8_t rec[32]) {
    (void)u;
    int c = xlog_classify(rec);
    if (c == XR_LIVE) live_n++;
    else if (c == XR_ARCH) arch_n++;
    return 0;
}

static int scan(void) {
    live_n = arch_n = 0;
    static xlog_ring_t T;
    static uint8_t tb[4096];
    int st = xlog_ring_open(&T, &s_ops, tb, 0);
    if (st == XS_OK)
        xlog_ring_iter(&s_ops, tb, T.head, T.head_seq, T.pos, cnt_cb, NULL);
    return st;
}

static void mk_usb(uint32_t n) {
    memset(FL, 0xFF, sizeof FL);
    xlog_ring_t T2;
    xlog_ring_open(&T2, &s_ops, MKB, 0);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t rec[32];
        xlog_arch_t a = {0};
        a.sess = 1;
        a.idx = i + 1;
        a.gidx = i % 10000;
        a.t2000 = 818000000u + 600u * i;
        a.ts = 1764684800u + 600u * i;
        a.oa = 100.0f + (float)(i % 50);
        a.avg = a.oa;
        a.t10 = 200;
        a.rh = 40;
        xlog_arch_pack(rec, &a);
        xlog_ring_append(&T2, rec);
    }
}

static void meta1(uint32_t off) {
    xlog_put16(FL + off + 8, 1u);
    xlog_put32(FL + off + 60, xlog_crc32(0u, FL + off, 60u));
}

static void mk_ble(uint32_t n) {
    memset(FL, 0xFF, sizeof FL);
    xlog_ring_t T2;
    xlog_ring_open(&T2, &s_ops, MKB, 0);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t rec[32];
        xlog_live_pack(rec, 1, 1765000000 + (int64_t)i * 600, 'n', (uint32_t)i, 100.0f, 50.0f, 0, 21.5f, 45.0f, 1);
        xlog_ring_append(&T2, rec);
    }
    meta1(0);
    meta1(8192);
}

static void t_load_fail(void) {
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    mk_usb(300);
    F_RSECT = 5; F_RSKIP = 1; F_RN = 1;
    run(1);
    CHECK(F_RN == 0, "U4: the read failure was hit");
    CHECK(!xlog_usb_ready() && C.n == 0, "U4a: load failed -> not ready, no partial history");
    mk_usb(300);
    F_RSECT = 5; F_RSKIP = 1; F_RN = 1;
    run(100);
    CHECK(xlog_usb_ready() && C.n == 300, "U4b: retry loads the whole history");
    xsync_anchor_t an;
    CHECK(xlog_anchor_get(&an) && an.have == 1 && an.idx == 300 && an.check == 1, "U4c: anchor is the last record, marked for the check against the journal");
    F_RSECT = -1;
}

static void t_format_cut(void) {
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    mk_ble(1300);
    memcpy(SN, FL, sizeof FL);
    int bad = 0, cuts = 0;
    for (int b = 0; b < 40; b++) {
        memcpy(FL, SN, sizeof FL);
        F_BUDGET = b;
        int j = run(3);
        F_BUDGET = -1;
        if (j != 3) break;
        cuts++;
        int j2 = run(3);
        int st = scan();
        if (j2 != 1 || !xlog_usb_ready() || st != XS_OK || live_n != 0) bad++;
    }
    printf("  cuts=%d bad=%d\n", cuts, bad);
    CHECK(cuts >= 10, "U6a: power loss was modelled inside the format");
    CHECK(bad == 0, "U6b: format cut by power loss is resumed and completed");
}

static void t_format_fail(void) {
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    stub_nvs_clear();
    mk_ble(300);
    F_NOERASE = 1;
    run(3);
    uint32_t v = 0;
    nvs_get_u32(1, "xl_rst", &v);
    CHECK(!xlog_usb_ready() && v == 0, "U6c: erase fails -> journal not ready, reset is not counted");
    F_NOERASE = 0;
    run(100);
    nvs_get_u32(1, "xl_rst", &v);
    CHECK(xlog_usb_ready() && v == 1 && scan() == XS_OK && live_n == 0, "U6d: erase works again -> format completed, counted once");
}

static void t_format_bad_sector(void)
{
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    stub_nvs_clear();
    mk_ble(1300);

    F_BAD = 6;
    run(3);
    CHECK(!xlog_usb_ready() &&
          xlog_meta_fmt(FL) == 1u &&
          xlog_meta_fmt(FL + 8192) == 1u,
          "U6e: one sector is not erased -> old format marks are kept, journal not ready");

    F_BAD = -1;
    run(3);
    CHECK(xlog_usb_ready() && scan() == XS_OK && live_n == 0,
          "U6f: next power-on completes the format");

    mk_ble(1300);
    F_BAD = 6;
    F_BADN = 1;
    run(100);
    F_BAD = -1;
    F_BADN = -1;
    CHECK(xlog_usb_ready() && scan() == XS_OK && live_n == 0,
          "U6g: retry in the same power-on completes the format");
}
static void t_pending(void) {
    mk_ble(300);
    memcpy(SN, FL, sizeof FL);
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    run(50);
    CHECK(!xlog_usb_ready() && memcmp(SN, FL, sizeof FL) == 0, "U7a: image not confirmed -> foreign journal untouched");
    OTA_CONFIRM_AT = 50;
    run(100);
    OTA_CONFIRM_AT = -1;
    CHECK(xlog_usb_ready() && scan() == XS_OK && live_n == 0, "U7b: image confirmed -> format is done");
    mk_usb(300);
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    run(2);
    CHECK(xlog_usb_ready() && C.n == 300, "U7c: journal of the same format is read before confirmation");
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
}

static httpd_req_t RQ;
static int RC_APP;

static int untouched(void)
{
    return !xlog_usb_ready() && memcmp(SN, FL, sizeof FL) == 0;
}

static int formatted(void)
{
    return xlog_usb_ready() && scan() == XS_OK && live_n == 0;
}

static void mkrec(uint32_t i, uint8_t rec[32])
{
    xlog_arch_t a;
    memset(&a, 0, sizeof a);
    a.sess = 1;
    a.idx = (uint16_t)(i + 1);
    a.gidx = (uint16_t)(i % 10000u);
    a.t2000 = 818000000u + 600u * i;
    a.ts = 1764684800u + 600u * i;
    a.oa = 100.0f + (float)(i % 50u);
    a.avg = a.oa;
    a.t10 = 200;
    a.rh = 40;
    xlog_arch_pack(rec, &a);
}

static void nested(int passes)
{
    jmp_buf save;
    memcpy(save, TJB, sizeof save);
    int keep = Q_LEFT;
    Q_LEFT = passes;
    if (setjmp(TJB) == 0)
        xlog_task(NULL);
    memcpy(TJB, save, sizeof save);
    Q_LEFT = keep;
}

static void q_notfound(int left)
{
    if (left == 40)
        STUB_OTA_ERR = ESP_ERR_NOT_FOUND;
}

static void q_append(int left)
{
    if (left == 90) {
        uint8_t rec[32];
        mkrec(300u, rec);
        F_C32 = 3;
        RC_APP = xlog_append_rec(rec);
    }
}

static void q_erase(int left)
{
    if (left == 90) {
        uint8_t rec[32];
        mkrec((uint32_t)XLOG_CAP, rec);
        F_PART = 2;
        RC_APP = xlog_append_rec(rec);
    }
}

static void ch_confirm(long n)
{
    if (n == 2) {   /* the BLE journal of 1300 records takes sectors 0..14: confirmation before they are sent */
        STUB_OTA_STATE = ESP_OTA_IMG_VALID;
        nested(5);
    }
}

static void er_raw(void)
{
    H_ERASE = NULL;
    CH_N = 0;
    (void)xlog_http_raw(&RQ);
}

static void t_image_state(void)
{
    mk_ble(300);
    memcpy(SN, FL, sizeof FL);
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    STUB_OTA_ERR = ESP_FAIL;
    run(50);
    CHECK(untouched(), "U8a: image state unreadable -> foreign journal untouched");

    STUB_OTA_ERR = ESP_ERR_NOT_FOUND;
    OD_FAIL = 1;
    run(50);
    CHECK(untouched(), "U8b: no state record, otadata unreadable -> untouched");

    OD_FAIL = 0;
    memset(OD, 0xFF, sizeof OD);
    {
        esp_ota_select_entry_t e;
        memset(&e, 0xFF, sizeof e);
        e.ota_seq = 2;
        e.ota_state = ESP_OTA_IMG_PENDING_VERIFY;
        memcpy(OD + 4096, &e, sizeof e);
    }
    run(50);
    CHECK(untouched(), "U8c: no state record, otadata copy is pending -> untouched");

    memset(OD, 0xFF, sizeof OD);
    run(50);
    CHECK(formatted(), "U8d: no state record, otadata blank (flashed by cable) -> formatted");

    mk_ble(300);
    memcpy(SN, FL, sizeof FL);
    STUB_OTA_ERR = ESP_OK;
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    H_Q = q_notfound;
    run(50);
    H_Q = NULL;
    CHECK(untouched(), "U8e: image pending, then the state record vanishes -> untouched");

    STUB_OTA_ERR = ESP_OK;
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    run(50);
    CHECK(formatted(), "U8f: image confirmed -> formatted");
}

static void t_raw_format(void)
{
    mk_ble(1300);
    memcpy(SN, FL, sizeof FL);
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    run(2);

    CH_N = 0;
    CH_DIFF = 0;
    H_CHUNK = ch_confirm;
    (void)xlog_http_raw(&RQ);
    H_CHUNK = NULL;
    printf("  raw chunks=%ld differ=%ld\n", CH_N, CH_DIFF);
    CHECK(CH_N == 1024 && CH_DIFF == 0,
          "U9a: image confirmed during raw download -> download complete and unchanged");

    run(5);
    CHECK(formatted(), "U9b: after the download the format is done");

    mk_ble(1300);
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    H_ERASE = er_raw;
    run(5);
    H_ERASE = NULL;
    CHECK(CH_N == 0 && formatted(),
          "U9c: raw requested during the format -> refused, format completed");

    mk_ble(1300);
    memcpy(SN, FL, sizeof FL);
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    run(2);

    CH_N = 0;
    CH_FAIL_AT = 5;
    (void)xlog_http_raw(&RQ);
    CH_FAIL_AT = -1;
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    run(5);
    CHECK(formatted(), "U9d: download broken off -> the format is not blocked");
}

static void t_format_request(void)
{
    mk_ble(300);
    STUB_OTA_STATE = ESP_OTA_IMG_PENDING_VERIFY;
    run(2);

    ST_STATUS[0] = 0;
    ST_BODY[0] = 0;
    (void)xlog_http_format(&RQ);
    CHECK(strstr(ST_STATUS, "409") != NULL &&
          strstr(ST_BODY, "wait_image_confirm") != NULL,
          "U10: format request in USB is refused with its own reason");
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
}

static void t_yield(void)
{
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    mk_usb((uint32_t)XLOG_CAP);
    RD_RUN = 0;
    RD_RUN_MAX = 0;
    run(2);
    printf("  load: rows=%u max sector reads between yields=%d\n",
           (unsigned)C.n, RD_RUN_MAX);
    CHECK(C.n == (uint32_t)XLOG_CAP && RD_RUN_MAX <= 16,
          "U11a: full journal load yields every 16 sector reads at most");

    RD_RUN = 0;
    RD_RUN_MAX = 0;
    LK_RD_MAX = 0;
    live_n = 0;
    arch_n = 0;
    int n = xlog_iter_all(cnt_cb, NULL);
    printf("  sync pass: records=%d max reads between yields=%d max reads under one lock=%d\n",
           n, RD_RUN_MAX, LK_RD_MAX);
    CHECK(n == (int)XLOG_CAP && arch_n == (uint32_t)XLOG_CAP &&
          RD_RUN_MAX <= 16 && LK_RD_MAX <= 1,
          "U11b: full journal pass for sync yields every 16 sector reads, the lock is held for one read");
}

static void t_retry_reload(void)
{
    STUB_OTA_STATE = ESP_OTA_IMG_VALID;
    mk_usb(300);
    RC_APP = 0;
    H_Q = q_append;
    run(100);
    H_Q = NULL;
    CHECK(RC_APP != 0 && xlog_usb_ready() && C.n == 301u,
          "U12: write outcome unknown -> after the retry the record is in the copy");

    mk_usb((uint32_t)XLOG_CAP);
    RC_APP = 0;
    H_Q = q_erase;
    run(100);
    H_Q = NULL;
    uint32_t rows = C.n;
    (void)scan();
    printf("  partial erase: copy=%u journal=%u\n",
           (unsigned)rows, (unsigned)arch_n);
    CHECK(RC_APP != 0 && xlog_usb_ready() && rows == arch_n,
          "U13: erase partly done and failed -> after the retry the copy matches the journal");
}
int main(void) {
    s_part = &STUB_PART;
    s_ops = (xlog_ops_t){ x_read, x_write, x_erase, NULL };
    t_load_fail();
    t_format_cut();
    t_format_fail();
    t_format_bad_sector();
    t_pending();
    t_image_state();
    t_raw_format();
    t_format_request();
    t_yield();
    t_retry_reload();
    printf("test_xlog_usb: %d fail(s)\n", fails);
    return fails;
}
