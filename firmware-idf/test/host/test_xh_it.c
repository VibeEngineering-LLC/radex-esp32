#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#include <sys/types.h>
typedef struct { void *ck; int (*rd)(void*, char*, int); int (*cl)(void*); } fo_t;
static ssize_t fo_rd(void *p, char *b, size_t n) { fo_t *o = p; return o->rd(o->ck, b, (int)n); }
static int fo_cl(void *p) { fo_t *o = p; int r = o->cl(o->ck); free(o); return r; }
static FILE *funopen(void *ck, int (*rd)(void*, char*, int), void *w, void *s, int (*cl)(void*)) {
    (void)w; (void)s; fo_t *o = malloc(sizeof *o); o->ck = ck; o->rd = rd; o->cl = cl;
    cookie_io_functions_t io = { fo_rd, NULL, NULL, fo_cl }; return fopencookie(o, "r", io);
}
static long C_mktime, C_sscanf;
#define mktime(x) (C_mktime++, (mktime)(x))
#define sscanf(...) (C_sscanf++, sscanf(__VA_ARGS__))
static time_t t_fixed(time_t *p) { static time_t T; if (!T) T = (time)(NULL); if (p) *p = T; return T; }   /* ключ агрегата содержит now */
#include "idf_stubs.h"
#define time(p) t_fixed(p)
#define xSemaphoreCreateMutex() xSemaphoreCreateRecursiveMutex()
#include "xh_it.h"
#define xh_test_find xh_test_find_unused
#define TAG TAG_xh
#include "xh.c"
#undef TAG
#undef xh_test_find
#include "radon_stats.c"
#include "hist_out.h"
int xlog_append_rec(const uint8_t rec[32]) { (void)rec; return 0; }
net_time_source_t net_time_source(void) { return TIME_SRC_NONE; }
bool ota_verify_pending(void) { return false; }
static int64_t T_START, T_END;
bool xh_test_find(int64_t start, int64_t *end) { if (start != T_START) return false; if (end) *end = T_END; return true; }

static const char *Q;
static char OUT[1 << 20];
static size_t ON;
static int BUMP;

int httpd_req_get_url_query_str(httpd_req_t *r, char *b, size_t n) {
    (void)r;
    if (Q && n > 0) { size_t l = strlen(Q); if (l >= n) l = n - 1; memcpy(b, Q, l); b[l] = 0; }
    else if (n > 0) b[0] = 0;
    return ESP_OK;
}
int httpd_query_key_value(const char *q, const char *key, char *val, size_t n) {
    if (!q || !key || !val || n == 0) return ESP_FAIL;
    const char *p = q;
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *eq = memchr(p, '=', amp ? (size_t)(amp - p) : strlen(p));
        if (eq) {
            size_t klen = (size_t)(eq - p);
            if (klen == strlen(key) && memcmp(p, key, klen) == 0) {
                const char *vs = eq + 1;
                size_t vl = amp ? (size_t)(amp - vs) : strlen(vs);
                if (vl >= n) vl = n - 1;
                memcpy(val, vs, vl); val[vl] = 0;
                return ESP_OK;
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    return ESP_FAIL;
}
int httpd_resp_set_type(httpd_req_t *r, const char *t) {
    (void)r; ON += (size_t)snprintf(OUT + ON, sizeof(OUT) - ON, "%s|", t); return ESP_OK;
}
int httpd_resp_set_status(httpd_req_t *r, const char *s) {
    (void)r; ON += (size_t)snprintf(OUT + ON, sizeof(OUT) - ON, "%s|", s); return ESP_OK;
}
int httpd_resp_send(httpd_req_t *r, const char *b, long n) {
    (void)r;
    if (n < 0) n = (long)strlen(b);
    if (ON + (size_t)n <= sizeof(OUT)) { memcpy(OUT + ON, b, (size_t)n); ON += (size_t)n; }
    return ESP_OK;
}
int httpd_resp_send_chunk(httpd_req_t *r, const char *b, long n) {
    (void)r;
    if (!b) { ON += (size_t)snprintf(OUT + ON, sizeof(OUT) - ON, "<END>"); }
    else {
        if (ON + (size_t)n <= sizeof(OUT)) { memcpy(OUT + ON, b, (size_t)n); ON += (size_t)n; }
        if (BUMP) radon_stats_bump_generation();
    }
    return ESP_OK;
}

#include "body.inc"
#undef CONFIG_RADEX_VARIANT_USB
#define CONFIG_RADEX_VARIANT_USB 0
#define ws_send_chunk ws_send_chunk_old
#define handle_history_range_body range_old
#define radon_stats_assess_src_locked assess_old
#define rs_agg_get agg_old
#include "body.inc"
#include "rs.inc"
#undef ws_send_chunk
#undef handle_history_range_body
#undef radon_stats_assess_src_locked
#undef rs_agg_get

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while(0)

static int run_range(const char *query, int is_new, char *dst) {
    Q = query; ON = 0;
    int gen0 = radon_stats_generation();
    esp_err_t rc;
    if (is_new) rc = handle_history_range_body(NULL, gen0);
    else rc = range_old(NULL, gen0);
    ON += (size_t)snprintf(OUT + ON, sizeof(OUT) - ON, "rc=%d", (int)rc);
    int len = (int)ON;
    memcpy(dst, OUT, (size_t)len);
    return len;
}

int main(void) {
    int64_t now = (int64_t)time(NULL);
    int64_t N = 12000;
    int64_t CAP = 20000;
    s_c.cap = (int)CAP;
    s_c.n = (int)N;
    s_c.r = (xh_row_t *)malloc((size_t)CAP * sizeof(xh_row_t));

    static const float oa_cyc[] = {0.125f,2.375f,0.375f,37.0f,123.456f,0.005f,-0.001f,-3.5f,NAN,99999.995f,250000.3f,0};
    static const int t10_cyc[] = {XLOG_T10_NONE,-123,0,215};
    static const int rh_cyc[] = {XLOG_RH_NONE,0,47,100};

    for (int64_t i = 0; i < N; i++) {
        s_c.r[i].ts = now - 12000 * 600 + i * 600;
        if (i > 0 && i % 97 == 0) s_c.r[i].ts = s_c.r[i - 1].ts;
        if (i < 3000) { s_c.r[i].src = 'i'; s_c.r[i].t2000 = 0; }
        else { s_c.r[i].src = 'a'; s_c.r[i].t2000 = s_c.r[i].ts - 946684800; }
        int idx = (int)(i % 12);
        s_c.r[i].oa = (idx == 11) ? (float)i * 0.0137f : oa_cyc[idx];
        s_c.r[i].avg = s_c.r[i].oa * 0.7f;
        int ti = (int)(i % 5);
        s_c.r[i].t10 = (ti == 4) ? (int)(i % 400) : t10_cyc[ti];
        int ri = (int)(i % 5);
        s_c.r[i].rh = (ri == 4) ? (int)(i % 90) : rh_cyc[ri];
    }

    char *buf_old = (char *)malloc(1 << 20);
    char *buf_new = (char *)malloc(1 << 20);

    const char *queries[] = {
        "", "max=1000", "from=0&max=50", "from=4000000000",
    };
    char q5[256], q6[256], q7[256], q8[256];
    snprintf(q5, sizeof q5, "from=%lld&to=%lld&max=1000", (long long)s_c.r[5000].ts, (long long)s_c.r[5100].ts);
    int64_t dup_i = 97;
    snprintf(q6, sizeof q6, "from=%lld&max=300", (long long)s_c.r[dup_i].ts);
    snprintf(q7, sizeof q7, "from=%lld&max=1000", (long long)(now - 21600));
    snprintf(q8, sizeof q8, "to=%lld&max=300", (long long)s_c.r[2999].ts);
    const char *all_q[] = { queries[0], queries[1], queries[2], queries[3], q5, q6, q7, q8 };
    int nq = 8;

    for (int qi = 0; qi < nq; qi++) {
        int lo = run_range(all_q[qi], 0, buf_old);
        int ln = run_range(all_q[qi], 1, buf_new);
        CHECK(lo == ln, "range length mismatch");
        CHECK(memcmp(buf_old, buf_new, (size_t)lo) == 0, "range bytes mismatch");
        printf("ok range %s bytes=%d\n", all_q[qi], lo);
    }

    /* counters: range */
    C_mktime = 0; C_sscanf = 0;
    run_range("from=0&max=300", 0, buf_old);
    printf("range before: mktime=%ld sscanf=%ld\n", C_mktime, C_sscanf);
    C_mktime = 0; C_sscanf = 0;
    run_range("from=0&max=300", 1, buf_new);
    printf("range after: mktime=%ld sscanf=%ld\n", C_mktime, C_sscanf);
    CHECK(C_mktime == 0, "new range called mktime");
    CHECK(C_sscanf == 0, "new range called sscanf");

    /* counters: assess */
    radon_assess_t a_old, a_new;
    C_mktime = 0; C_sscanf = 0;
    assess_old("/data/radon.csv", 0, 0, 0.0f, 0.0f, false, &a_old);
    printf("assess before: mktime=%ld sscanf=%ld\n", C_mktime, C_sscanf);
    C_mktime = 0; C_sscanf = 0;
    radon_stats_assess_src_locked("/data/radon.csv", 0, 0, 0.0f, 0.0f, false, &a_new);
    printf("assess after: mktime=%ld sscanf=%ld\n", C_mktime, C_sscanf);
    CHECK(C_mktime == 0, "new assess called mktime");
    CHECK(C_sscanf == 0, "new assess called sscanf");

    /* единое правило годной строки (rc15): USB-числа не берут NaN и отрицательные; прежняя файловая ветка (эталон) берёт — сравниваем на годных данных */
    for (int64_t i = 0; i < N; i++) if (isnan(s_c.r[i].oa) || s_c.r[i].oa < 0) { s_c.r[i].oa = 55.5f; s_c.r[i].avg = 55.5f * 0.7f; }

    /* assess comparison */
    T_START = s_c.r[4000].ts;
    char tpath[64]; snprintf(tpath, sizeof tpath, "/data/test_%lld.csv", (long long)T_START);
    const char *srcs[] = { "/data/radon.csv",
        tpath, "/data/test_5.csv" };
    time_t t_ends[] = { 0, (time_t)s_c.r[8000].ts };
    time_t froms[] = { 0, (time_t)s_c.r[6000].ts, 0, (time_t)s_c.r[4500].ts, 4000000000 };
    time_t tos[]   = { 0, 0, (time_t)s_c.r[6500].ts, (time_t)s_c.r[4600].ts, 0 };

    for (int si = 0; si < 3; si++) {
        for (int ei = 0; ei < 2; ei++) {
            T_END = (int64_t)t_ends[ei];
            for (int fi = 0; fi < 5; fi++) {
                radon_assess_t ao, an;
                memset(&ao, 0, sizeof ao); memset(&an, 0, sizeof an);
                assess_old(srcs[si], froms[fi], tos[fi], 0.0f, 0.0f, false, &ao);
                radon_stats_assess_src_locked(srcs[si], froms[fi], tos[fi], 0.0f, 0.0f, false, &an);
                CHECK(memcmp(&ao, &an, sizeof ao) == 0, "assess mismatch");
            }
        }
    }

    /* assess with NaN→55.5f */
    {
        float saved[12000];
        for (int64_t i = 0; i < N; i++) { saved[i] = s_c.r[i].oa; if (isnan(s_c.r[i].oa)) { s_c.r[i].oa = 55.5f; s_c.r[i].avg = 55.5f * 0.7f; } }
        T_START = s_c.r[4000].ts; T_END = s_c.r[8000].ts;
        for (int si = 0; si < 3; si++)
            for (int fi = 0; fi < 5; fi++) {
                radon_assess_t ao, an;
                memset(&ao, 0, sizeof ao); memset(&an, 0, sizeof an);
                assess_old(srcs[si], froms[fi], tos[fi], 0.0f, 0.0f, false, &ao);
                radon_stats_assess_src_locked(srcs[si], froms[fi], tos[fi], 0.0f, 0.0f, false, &an);
                CHECK(memcmp(&ao, &an, sizeof ao) == 0, "assess finite mismatch");
            }
        for (int64_t i = 0; i < N; i++) { s_c.r[i].oa = saved[i]; s_c.r[i].avg = saved[i] * 0.7f; }
    }

    /* agg comparison */
    {
        time_t tfs[] = { 0, (time_t)s_c.r[7000].ts };
        for (int ai = 0; ai < 2; ai++) {
            s_agg_ok = false; memset(&s_agg, 0, sizeof s_agg);
            const hist_agg_t *ro = agg_old(tfs[ai], 0);
            hist_agg_t cp; memset(&cp, 0, sizeof cp);
            if (ro) memcpy(&cp, ro, sizeof cp);
            s_agg_ok = false; memset(&s_agg, 0, sizeof s_agg);
            const hist_agg_t *rn = rs_agg_get(tfs[ai], 0);
            CHECK(ro != NULL, "agg old NULL");
            CHECK(rn != NULL, "agg new NULL");
            if (ro && rn) CHECK(memcmp(&cp, rn, sizeof *rn) == 0, "agg mismatch");
        }
    }

    /* xh_r2 */
    {
        uint32_t xs = 0x12345678u;
        int stop = 0;
        for (int iter = 0; iter < 2000000 && !stop; iter++) {
            xs ^= xs << 13; xs ^= xs >> 17; xs ^= xs << 5;
            uint32_t u = xs;
            float x;
            memcpy(&x, &u, 4);
            if (isfinite(x) && fabsf(x) < 300000.0f) {
                char b[64];
                snprintf(b, sizeof b, "%.2f", x);
                float e = strtof(b, NULL);
                float g = xh_r2(x);
                if (memcmp(&e, &g, 4) != 0) { printf("FAIL: xh_r2 x=%f\n", (double)x); fails++; stop = 1; }
            }
            float x2 = (float)((int)(u % 2000000u) - 1000000) / 1000.0f;
            if (isfinite(x2) && fabsf(x2) < 300000.0f) {
                char b2[64];
                snprintf(b2, sizeof b2, "%.2f", x2);
                float e2 = strtof(b2, NULL);
                float g2 = xh_r2(x2);
                if (memcmp(&e2, &g2, 4) != 0) { printf("FAIL: xh_r2 x2=%f\n", (double)x2); fails++; stop = 1; }
            }
        }
    }

    /* generation change mid-read */
    {
        FILE *f = xh_open(INT64_MIN, INT64_MAX);
        xhs_t it;
        xh_it_open(NULL, INT64_MIN, INT64_MAX, &it);
        setvbuf(f, NULL, _IONBF, 0);
        char line[512];
        if (fgets(line, sizeof line, f)) { /* skip header */ }
        int64_t ts_csv[200], ts_it[200];
        int cnt_csv = 0, cnt_it = 0;
        radon_row_t row;
        int ok_read = 1;
        for (int i = 0; i < 100 && ok_read; i++) {
            if (fgets(line, sizeof line, f)) { radon_csv_parse(line, &row); ts_csv[cnt_csv++] = row.ts; }
            else ok_read = 0;
            if (xh_it_next(&it, &row)) ts_it[cnt_it++] = row.ts;
        }
        CHECK(cnt_csv == 100 && cnt_it == 100, "midread 100 count");
        CHECK(memcmp(ts_csv, ts_it, 100 * sizeof ts_csv[0]) == 0, "midread 100 ts");

        /* insert + bump */
        xh_row_t ins; memset(&ins, 0, sizeof ins);
        ins.ts = s_c.r[0].ts - 10;
        ins.src = 'i'; ins.t2000 = 0;
        ins.oa = 1.0f; ins.avg = 0.7f;
        ins.t10 = XLOG_T10_NONE; ins.rh = XLOG_RH_NONE;
        xhc_insert(&s_c, &ins);
        radon_stats_bump_generation();

        int64_t r_csv, r_it;
        r_csv = 0; r_it = 0;
        int match = 1;
        while (1) {
            int got_c = 0, got_i = 0;
            if (fgets(line, sizeof line, f)) { radon_csv_parse(line, &row); got_c = 1; }
            int64_t tc = got_c ? (int64_t)row.ts : 0;
            if (xh_it_next(&it, &row)) got_i = 1;
            if (got_c && got_i) CHECK(tc == (int64_t)row.ts, "midread tail ts");
            if (!got_c && !got_i) break;
            CHECK(got_c == got_i, "midread end parity");
            r_csv += got_c; r_it += got_i;
            if (r_csv > 20000) break;
        }
        CHECK(r_csv == r_it, "midread end count");
        if (f) fclose(f);
    }

    /* generation change during range */
    BUMP = 1;
    {
        int lo = run_range("max=1000", 0, buf_old);
        int ln = run_range("max=1000", 1, buf_new);
        CHECK(lo == ln, "bump range length");
        CHECK(memcmp(buf_old, buf_new, (size_t)lo) == 0, "bump range bytes");
        CHECK(strstr(buf_old, "rc=-1") != NULL, "bump range rc=-1");
    }
    BUMP = 0;

    /* error: cap=0 */
    {
        int saved_cap = s_c.cap;
        s_c.cap = 0;
        {
            int lo = run_range("", 0, buf_old);
            int ln = run_range("", 1, buf_new);
            CHECK(lo == ln, "err range length");
            CHECK(memcmp(buf_old, buf_new, (size_t)lo) == 0, "err range bytes");
            CHECK(strstr(buf_old, "503") != NULL, "err range 503");
        }
        {
            radon_assess_t ao, an;
            memset(&ao, 0, sizeof ao); memset(&an, 0, sizeof an);
            assess_old("/data/radon.csv", 0, 0, 0.0f, 0.0f, false, &ao);
            radon_stats_assess_src_locked("/data/radon.csv", 0, 0, 0.0f, 0.0f, false, &an);
            CHECK(memcmp(&ao, &an, sizeof ao) == 0, "err assess");
        }
        {
            s_agg_ok = false; memset(&s_agg, 0, sizeof s_agg);
            const hist_agg_t *ro = agg_old(0, 0);
            int eo = s_agg_open_err;
            s_agg_ok = false; memset(&s_agg, 0, sizeof s_agg);
            const hist_agg_t *rn = rs_agg_get(0, 0);
            int en = s_agg_open_err;
            CHECK(ro == NULL, "err agg old NULL");
            CHECK(rn == NULL, "err agg new NULL");
            CHECK(eo == en, "err agg open_err");
        }
        s_c.cap = saved_cap;
    }

    free(buf_old);
    free(buf_new);
    free(s_c.r);
    printf("test_xh_it: fails=%d\n", fails);
    return fails != 0;
}
