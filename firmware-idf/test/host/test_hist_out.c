// -opt1: потоковая выдача истории (main/hist_out.h) — побайтное совпадение с выдачей rc12, отказ отправки, ошибка
// чтения. Эталон — копия алгоритма rc12 (web_server.c handle_export_body), где каждая отправка дописывает в строку.
// Боевой вход: RADEX_EXPORT=<путь к export.csv> (выгрузка платы); без переменной — SKIP этой части.

#define _GNU_SOURCE   // opt2 (П-1): fopencookie — поток с ошибкой чтения
#include "hist_out.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct { char *b; size_t n, cap; unsigned calls; unsigned fail_at; } sink_t;

static int sink_send(void *ctx, const char *b, size_t n)
{
    sink_t *s = ctx;
    s->calls++;
    if (s->fail_at && s->calls >= s->fail_at) return 1;
    if (s->n + n > s->cap) {
        size_t nc = s->cap ? s->cap : 64;
        while (nc < s->n + n) nc *= 2;
        char *nb = (char *)realloc(s->b, nc);
        if (!nb) { s->n = s->cap = 0; s->b = NULL; return 1; }
        s->b = nb;
        s->cap = nc;
    }
    if (n) memcpy(s->b + s->n, b, n);
    s->n += n;
    return 0;
}

static void sink_reset(sink_t *s, unsigned fail_at)
{
    free(s->b);
    memset(s, 0, sizeof(*s));
    s->fail_at = fail_at;
}

static const char *HDR = "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n";
// строки боевого вида: 6 и 8 колонок, метки p/r, отрицательная метка, nan, вес 3
static const char *ROWS =
    "1788463052,0.00,0.00,nan,nan,1\n"
    "1788466658,100.00,100.00,25.3,52,1,1788466600,p\n"
    "1788470264,112.50,106.25,25.1,51,1,1788470200,r\n"
    "-3600,95.00,95.00,24.1,50,1,0,r\n"
    "1788473870,98.00,104.00,24.9,50,3,0,\n";

static void ref_export(FILE *f, sink_t *s)
{
    char chunk[1024];
    size_t bytes_read;
    if (fgets(chunk, sizeof(chunk), f) && strncmp(chunk, "time,", 5) == 0)
        sink_send(s, HDR, strlen(HDR));
    else
        rewind(f);
    while ((bytes_read = fread(chunk, 1, sizeof(chunk), f)) > 0)
        sink_send(s, chunk, bytes_read);
}

static FILE *mkfile(const char *path, const char *s, size_t n)
{
    FILE *w = fopen(path, "wb");
    if (w) { fwrite(s, 1, n, w); fclose(w); }
    return fopen(path, "r");
}

static int same_export(FILE *f, size_t cap, unsigned *new_calls, unsigned *ref_calls)
{
    sink_t A = {0}, B = {0};
    unsigned calls = 0;
    char *buf;
    int rc, ok;

    sink_reset(&A, 0);
    ref_export(f, &A);
    rewind(f);

    sink_reset(&B, 0);
    buf = (char *)malloc(cap);
    if (!buf) { sink_reset(&A, 0); return 0; }
    rc = hist_export_stream(f, buf, cap, HDR, sink_send, &B, &calls);
    ok = (rc == 0 && A.n == B.n && memcmp(A.b, B.b, A.n) == 0);
    if (new_calls) *new_calls = calls;
    if (ref_calls) *ref_calls = A.calls;
    free(buf);
    free(A.b);
    free(B.b);
    return ok;
}

static void t_export_samples(void)
{
    /* a) old 6-column header + ROWS */
    {
        static const char *old_hdr = "time,radon,radon_avg,temp,hum,n\n";
        size_t hl = strlen(old_hdr);
        size_t rl = strlen(ROWS);
        char content[4096];
        memcpy(content, old_hdr, hl);
        memcpy(content + hl, ROWS, rl);
        FILE *f = mkfile("/tmp/tho_a.csv", content, hl + rl);
        if (f) {
            CHECK(same_export(f, 4096, NULL, NULL), "выгрузка: старый заголовок (6 колонок) заменён каноническим, строки побайтно");
            rewind(f);
            CHECK(same_export(f, 1024, NULL, NULL), "выгрузка: старый заголовок (6 колонок) заменён каноническим, строки побайтно");
            fclose(f);
        }
    }

    /* b) HDR + ROWS */
    {
        size_t hl = strlen(HDR);
        size_t rl = strlen(ROWS);
        char content[4096];
        memcpy(content, HDR, hl);
        memcpy(content + hl, ROWS, rl);
        FILE *f = mkfile("/tmp/tho_b.csv", content, hl + rl);
        if (f) {
            CHECK(same_export(f, 4096, NULL, NULL), "выгрузка: 8-колоночный заголовок, строки побайтно");
            rewind(f);
            CHECK(same_export(f, 1024, NULL, NULL), "выгрузка: 8-колоночный заголовок, строки побайтно");
            fclose(f);
        }
    }

    /* c) ROWS without header */
    {
        size_t rl = strlen(ROWS);
        FILE *f = mkfile("/tmp/tho_c.csv", ROWS, rl);
        if (f) {
            CHECK(same_export(f, 4096, NULL, NULL), "выгрузка: файл без заголовка — с начала, побайтно");
            rewind(f);
            CHECK(same_export(f, 1024, NULL, NULL), "выгрузка: файл без заголовка — с начала, побайтно");
            fclose(f);
        }
    }

    /* d) empty file */
    {
        FILE *f = mkfile("/tmp/tho_d.csv", "", 0);
        if (f) {
            CHECK(same_export(f, 4096, NULL, NULL), "выгрузка: пустой файл — пусто");
            rewind(f);
            CHECK(same_export(f, 1024, NULL, NULL), "выгрузка: пустой файл — пусто");
            fclose(f);
        }
    }

    /* e) 4096 and 4097 bytes */
    {
        size_t target;
        for (target = 4096; target <= 4097; target++) {
            size_t hl = strlen(HDR);
            size_t rl = strlen(ROWS);
            size_t buf_sz = target + rl + 64;
            char *content = (char *)malloc(buf_sz);
            if (!content) return;
            memcpy(content, HDR, hl);
            size_t len = hl;
            while (len < target) {
                memcpy(content + len, ROWS, rl);
                len += rl;
            }
            len = target;
            const char *path = (target == 4096) ? "/tmp/tho_e.csv" : "/tmp/tho_f.csv";
            const char *msg = (target == 4096) ? "выгрузка: файл ровно 4096 Б" : "выгрузка: файл 4097 Б";
            FILE *f = mkfile(path, content, len);
            if (f) {
                CHECK(same_export(f, 4096, NULL, NULL), msg);
                rewind(f);
                CHECK(same_export(f, 1024, NULL, NULL), msg);
                fclose(f);
            }
            free(content);
        }
    }
}

/* первая строка «time,…» длиннее 1023 Б — как rc12: канонический заголовок и остаток строки   */
static void t_export_longhdr(void)
{
    size_t hl = 2050, rl = strlen(ROWS);
    char *content = (char *)malloc(hl + rl);
    if (!content) return;
    memcpy(content, "time,", 5);
    memset(content + 5, 'x', hl - 6);
    content[hl - 1] = '\n';
    memcpy(content + hl, ROWS, rl);
    FILE *f = mkfile("/tmp/tho_lh.csv", content, hl + rl);
    free(content);
    if (!f) return;
    CHECK(same_export(f, 4096, NULL, NULL), "выгрузка: первая строка длиннее 1023 Б — канонический заголовок и остаток строки, как rc12");
    rewind(f);
    CHECK(same_export(f, 1024, NULL, NULL), "выгрузка: первая строка длиннее 1023 Б — канонический заголовок и остаток строки, как rc12");
    fclose(f);
}

static void t_export_fail(void)
{
    size_t hl = strlen(HDR);
    size_t rl = strlen(ROWS);
    size_t total = hl + rl * 200;
    char *content = (char *)malloc(total);
    if (!content) return;
    memcpy(content, HDR, hl);
    size_t pos = hl;
    for (unsigned i = 0; i < 200; i++) {
        memcpy(content + pos, ROWS, rl);
        pos += rl;
    }
    FILE *f = mkfile("/tmp/tho_fail.csv", content, total);
    free(content);
    if (!f) return;

    char *buf = (char *)malloc(1024);
    if (!buf) { fclose(f); return; }

    sink_t s = {0};
    unsigned calls = 0;

    int all_k = 1;   // k = 1 — отказ на заголовке, 2..4 — на блоках данных; одна проверка на все k
    for (unsigned k = 1; k <= 4; k++) {
        sink_reset(&s, k);
        rewind(f);
        int rc = hist_export_stream(f, buf, 1024, HDR, sink_send, &s, &calls);
        if (!(rc == -1 && s.calls == k)) { printf("  отказ на вызове %u: rc %d, вызовов %u\n", k, rc, s.calls); all_k = 0; }
    }
    CHECK(all_k, "выгрузка: отказ отправки на k-м вызове (k = 1..4) — -1, дальше ни одного вызова");

    /* read error: /tmp is a directory */
    FILE *d = fopen("/tmp", "r");
    if (d != NULL) {
        sink_reset(&s, 0);
        int rc = hist_export_stream(d, buf, 1024, HDR, sink_send, &s, &calls);
        CHECK(rc == -2, "выгрузка: ошибка чтения (каталог) — -2, не «конец файла»");
        fclose(d);
    } else {
        printf("SKIP: /tmp не открывается как поток\n");
    }

    free(buf);
    fclose(f);
}

static void t_export_real(void)
{
    const char *p = getenv("RADEX_EXPORT");
    if (!p) {
        printf("SKIP: RADEX_EXPORT не задан — боевой export.csv не проверен\n");
        return;
    }
    FILE *f = fopen(p, "r");
    CHECK(f != NULL, "выгрузка боевая: файл открыт");
    if (!f) return;

    long fsz;
    fseek(f, 0, SEEK_END);
    fsz = ftell(f);
    fseek(f, 0, SEEK_SET);

    unsigned nc, rc2;
    CHECK(same_export(f, 4096, &nc, &rc2), "выгрузка боевая: побайтно как rc12");
    printf("выгрузка боевая: cap %u — вызовов отправки %u (rc12: %u), байт файла %ld\n", 4096u, nc, rc2, (long)fsz);

    rewind(f);
    CHECK(same_export(f, 1024, &nc, &rc2), "выгрузка боевая: побайтно как rc12");
    printf("выгрузка боевая: cap %u — вызовов отправки %u (rc12: %u), байт файла %ld\n", 1024u, nc, rc2, (long)fsz);

    fclose(f);
}

static bool tparse(const char *line, radon_row_t *out)
{
    if (!line || !out) return false;
    memset(out, 0, sizeof(*out));
    out->radon = NAN; out->radon_avg = NAN; out->temp = NAN; out->hum = NAN; out->w = 1;
    long long ts = 0; float radon = NAN, radon_avg = NAN, temp = NAN, hum = NAN; unsigned w = 1;
    int fields = sscanf(line, "%lld,%f,%f,%f,%f,%u", &ts, &radon, &radon_avg, &temp, &hum, &w);
    if (fields < 2) return false;
    if (fields < 6 || w == 0) w = 1;
    out->ts = (time_t)ts; out->radon = radon; out->radon_avg = radon_avg;
    out->temp = temp; out->hum = hum; out->w = w;
    return true;
}

static void send_empty(sink_t *s)
{
    static const char empty[] = "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}";
    sink_send(s, empty, sizeof(empty) - 1);
}

static int ref_range(const char *path, long long from, long long to, int max, sink_t *s)
{
    char line[128];
    radon_row_t row;
    FILE *f = fopen(path, "r");
    if (!f) { send_empty(s); return 1; }
    int rows = 0; long total = 0;
    while (fgets(line, sizeof(line), f)) {
        if (tparse(line, &row)) {
            if ((long long)row.ts >= from && (to == 0 || (long long)row.ts <= to)) {
                rows++; total += (long)row.w;
            }
        }
    }
    fclose(f);
    if (rows == 0) { send_empty(s); return 1; }
    int step = 1;
    if (rows > max) { step = rows / max; if (step < 1) step = 1; }
    f = fopen(path, "r");
    char chunk[1024];
    int chunk_len = snprintf(chunk, sizeof(chunk), "{\"total\":%ld,\"rows\":%d,\"step\":%d,\"points\":[", total, rows, step);
    sink_send(s, chunk, (size_t)chunk_len);
    int count = 0, sent = 0, send_first = 1;
    while (fgets(line, sizeof(line), f)) {
        if (sent >= rows) break;
        if (tparse(line, &row)) {
            long long ts = (long long)row.ts;
            float radon = row.radon, temp = row.temp, hum = row.hum;
            if (ts >= from && (to == 0 || ts <= to)) {
                if (rows > max && count % step != 0 && count != 0 && count != rows - 1) { count++; continue; }
                if (count == 0 || send_first) { send_first = 0; }
                else if (rows > max && count % step != 0) { count++; continue; }
                float r_f = radon, c_f = temp, h_f = hum;
                if (isnan(radon)) r_f = -1.0f;
                if (isnan(temp)) c_f = -100.0f;
                if (isnan(hum) || hum == 255.0f) h_f = -1.0f;
                char rs[16], cs[16], hs[16];
                if (r_f < 0 || isnan(r_f)) snprintf(rs, sizeof(rs), "null");
                else snprintf(rs, sizeof(rs), "%.2f", (double)r_f);
                if (c_f < -90 || isnan(c_f)) snprintf(cs, sizeof(cs), "null");
                else snprintf(cs, sizeof(cs), "%.1f", (double)c_f);
                if (h_f < 0 || h_f > 100 || isnan(h_f)) snprintf(hs, sizeof(hs), "null");
                else snprintf(hs, sizeof(hs), "%.0f", (double)h_f);
                int point_len = snprintf(chunk, sizeof(chunk), "{\"t\":%lld,\"r\":%s,\"c\":%s,\"h\":%s,\"w\":%u}", ts, rs, cs, hs, (unsigned)row.w);
                if (sent > 0) sink_send(s, ",", (size_t)1);
                sink_send(s, chunk, (size_t)point_len);
                sent++; count++;
            }
        }
    }
    fclose(f);
    chunk_len = snprintf(chunk, sizeof(chunk), "],\"n\":%d}", sent);
    sink_send(s, chunk, (size_t)chunk_len);
    return 0;
}

static int new_range(const char *path, long long from, long long to, int max, sink_t *s, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) { send_empty(s); return 1; }
    long total = 0;
    char line[128];
    int rows = hist_range_count(f, line, sizeof(line), tparse, from, to, &total);
    fclose(f);
    if (rows < 0) return -1;   // opt2 (П-1): ошибка чтения
    if (rows == 0) { send_empty(s); return 1; }
    int step = hist_range_step(rows, max);
    f = fopen(path, "r");
    if (!f) return -1;
    char *buf = malloc(cap);
    if (!buf) { fclose(f); return -1; }
    char pt[128];
    hout_t o;
    hout_init(&o, sink_send, s, buf, cap);
    int sent = hist_range_emit(f, line, sizeof(line), tparse, from, to, max, rows, total, step, &o, pt, sizeof(pt));
    fclose(f);
    int rc = sent < 0 ? -1 : hist_range_tail(&o, pt, sizeof(pt), sent);
    free(buf);
    return rc;
}

static int same_range(const char *path, long long from, long long to, int max, unsigned *nc, unsigned *rc_calls)
{
    sink_t A = {0}, B = {0};
    sink_reset(&A, 0);
    sink_reset(&B, 0);
    int ref_rc = ref_range(path, from, to, max, &A);
    int new_rc = new_range(path, from, to, max, &B, 1024);
    int ok = 0;
    if (ref_rc == new_rc) {
        if (A.n == B.n) {
            ok = 1;
            if (A.n > 0) {
                if (A.b == NULL || B.b == NULL || memcmp(A.b, B.b, A.n) != 0)
                    ok = 0;
            }
        }
    }
    if (nc) *nc = B.calls;
    if (rc_calls) *rc_calls = A.calls;
    free(A.b);
    free(B.b);
    return ok;
}

static void t_range_samples(void)
{
    const char *path = "/tmp/tho_r.csv";
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
    for (int i = 0; i < 2500; i++) {
        long long ts = 1788463052LL + (long long)i * 3600LL;
        double radon_val = 50.0 + (double)(i * 37 % 400) / 3.0;
        unsigned w = (i % 25 == 0) ? 3u : 1u;
        if (i % 10 == 0) {
            fprintf(f, "%lld,%.2f,%.2f,", ts, radon_val, radon_val);
            if (i % 97 == 0) fprintf(f, "nan,");
            else fprintf(f, "%.1f,", 20.0 + (double)(i % 70) / 10.0);
            if (i % 89 == 0) fprintf(f, "255");
            else if (i % 91 == 0) fprintf(f, "nan");
            else fprintf(f, "%d", 30 + i % 50);
            fprintf(f, ",%u\n", w);
        } else {
            fprintf(f, "%lld,%.2f,%.2f,", ts, radon_val, radon_val);
            if (i % 97 == 0) fprintf(f, "nan,");
            else fprintf(f, "%.1f,", 20.0 + (double)(i % 70) / 10.0);
            if (i % 89 == 0) fprintf(f, "255,");
            else if (i % 91 == 0) fprintf(f, "nan,");
            else fprintf(f, "%d,", 30 + i % 50);
            fprintf(f, "%u,", w);
            if (i % 2 == 0) fprintf(f, "%lld,p\n", ts - 60);
            else fprintf(f, "0,r\n");
        }
        if (i == 100) {
            fprintf(f, "-7200,90.00,90.00,24.0,50,1,0,r\n");
            fprintf(f, "-7200,90.00,90.00,24.0,50,1,0,r\n");
            fprintf(f, "-7200,90.00,90.00,24.0,50,1,0,r\n");
        }
    }
    fclose(f);

    unsigned nc, rc_calls;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 0, 0, 50, &nc, &rc_calls),
          "график: весь файл, max=50 — побайтно как rc12");
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 0, 0, 300, &nc, &rc_calls),
          "график: весь файл, max=300 — побайтно как rc12");
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 0, 0, 1000, &nc, &rc_calls),
          "график: весь файл, max=1000 — побайтно как rc12");
    printf("график: весь файл max=1000 — вызовов отправки %u (rc12: %u)\n", nc, rc_calls);

    long long last_ts = 1788463052LL + 2499LL * 3600LL;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, last_ts - 86400, 0, 300, &nc, &rc_calls),
          "график: последний день, max=300 — побайтно как rc12");

    long long ts500 = 1788463052LL + 500LL * 3600LL;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, ts500, ts500, 1000, &nc, &rc_calls),
          "график: один ряд (from=to), max=1000 — побайтно как rc12");

    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 1, 2, 1000, &nc, &rc_calls),
          "график: пустой интервал — оба дают пустой ответ");

    long long ts2400 = 1788463052LL + 2400LL * 3600LL;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, ts2400, 0, 1000, &nc, &rc_calls),
          "график: rows<=max (без прореживания), max=1000 — побайтно как rc12");
}

static void t_range_fail(void)
{
    const char *path = "/tmp/tho_r.csv";
    sink_t s = {0};
    int all_k = 1;   // одна проверка на все k
    for (unsigned k = 1; k <= 3; k++) {
        sink_reset(&s, k);
        int rc = new_range(path, 0, 0, 1000, &s, 1024);
        if (!(rc == -1 && s.calls == k)) { printf("  отказ на вызове %u: rc %d, вызовов %u\n", k, rc, s.calls); all_k = 0; }
    }
    CHECK(all_k, "график: отказ отправки на k-м вызове (k = 1..3) — -1, дальше ни одного вызова");

    sink_reset(&s, 0);
    char b[16];
    hout_t o;
    hout_init(&o, sink_send, &s, b, sizeof(b));
    hout_put(&o, "abcdefghij", 10);
    hout_put(&o, "0123456789", 10);
    CHECK(s.calls == 1 && s.n == 10,
          "график: накопитель — кусок не режется между отправками");

    char big[40];
    memset(big, 'X', sizeof(big));
    hout_put(&o, big, sizeof(big));
    CHECK(s.calls == 3,
          "график: кусок больше буфера — прямой отправкой после сброса накопленного");

    hout_flush(&o);
    CHECK(s.calls == 3 && s.n == 60,
          "график: flush при пустом буфере — нет лишнего вызова");

    char expected[61];
    memcpy(expected, "abcdefghij", 10);
    memcpy(expected + 10, "0123456789", 10);
    memcpy(expected + 20, big, 40);
    CHECK(s.n == 60 && s.b != NULL && memcmp(s.b, expected, 60) == 0,
          "график: содержимое sink совпадает с ожидаемым");

    sink_reset(&s, 0);
    char b20[20];
    hout_t o2;
    hout_init(&o2, sink_send, &s, b20, sizeof(b20));
    char fill20[20];
    memset(fill20, 'A', sizeof(fill20));
    hout_put(&o2, fill20, 20);
    CHECK(s.calls == 0,
          "график: буфер ровно заполнен — нет сброса до следующего куска");
    hout_put(&o2, "Z", 1);
    CHECK(s.calls == 1 && s.n == 20,
          "график: буфер ровно заполнен — сброс только при следующем куске");
    sink_reset(&s, 0);
}

static void t_range_real(void)
{
    const char *env = getenv("RADEX_EXPORT");
    if (!env || !*env) {
        printf("SKIP: RADEX_EXPORT не задан — боевой график не проверен\n");
        return;
    }
    const char *path = env;
    FILE *f = fopen(path, "r");
    if (!f) return;
    long long last_ts = 0;
    char line[256];
    radon_row_t row;
    while (fgets(line, sizeof(line), f)) {
        if (tparse(line, &row) && (long long)row.ts > last_ts)
            last_ts = (long long)row.ts;
    }
    fclose(f);
    if (last_ts <= 0) return;

    unsigned nc, rc_calls;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 0, 0, 300, &nc, &rc_calls),
          "график боевой: побайтно как rc12");
    printf("график боевой: max=300 весь файл — вызовов %u (rc12: %u)\n", nc, rc_calls);

    nc = 0; rc_calls = 0;
    CHECK(same_range(path, 0, 0, 1000, &nc, &rc_calls),
          "график боевой: побайтно как rc12");
    printf("график боевой: max=1000 весь файл — вызовов %u (rc12: %u)\n", nc, rc_calls);

    long long from7 = last_ts - 7LL * 86400LL;
    nc = 0; rc_calls = 0;
    CHECK(same_range(path, from7, 0, 300, &nc, &rc_calls),
          "график боевой: побайтно как rc12");
    printf("график боевой: max=300 7д — вызовов %u (rc12: %u)\n", nc, rc_calls);

    nc = 0; rc_calls = 0;
    CHECK(same_range(path, from7, 0, 1000, &nc, &rc_calls),
          "график боевой: побайтно как rc12");
    printf("график боевой: max=1000 7д — вызовов %u (rc12: %u)\n", nc, rc_calls);
}
/* ошибка чтения в графике — поток fopencookie, отказ после заданного числа байт   */
#include <errno.h>
#include <sys/types.h>

static FILE *rerr_real;
static long rerr_left;

static ssize_t rerr_read(void *c, char *b, size_t n)
{
    (void)c;
    if (rerr_left <= 0) {
        errno = EIO;
        return -1;
    }
    if ((long)n > rerr_left)
        n = (size_t)rerr_left;
    size_t got = fread(b, 1, n, rerr_real);
    rerr_left -= (long)got;
    return (ssize_t)got;
}

static int rerr_close(void *c)
{
    (void)c;
    if (rerr_real)
        fclose(rerr_real);
    rerr_real = NULL;
    return 0;
}

static FILE *rerr_open(const char *path, long ok_bytes)
{
    rerr_real = fopen(path, "r");
    if (!rerr_real)
        return NULL;
    rerr_left = ok_bytes;
    cookie_io_functions_t io = {
        .read = rerr_read,
        .write = NULL,
        .seek = NULL,
        .close = rerr_close,
    };
    return fopencookie(NULL, "r", io);
}

static void t_range_read_err(void)
{
    const char *path = "/tmp/tho_r.csv";
    char line[128];
    long total = 0;

    /* а) */
    FILE *f = rerr_open(path, 20000);
    if (!f) {
        printf("SKIP: поток с ошибкой чтения не открылся\n");
        return;
    }
    int rows = hist_range_count(f, line, sizeof(line), tparse, 0, 0, &total);
    fclose(f);
    CHECK(rows == -1, "график: ошибка чтения в первом проходе — -1, а не заниженное число строк");

    /* б) */
    FILE *g = fopen(path, "r");
    int rows_ok = hist_range_count(g, line, sizeof(line), tparse, 0, 0, &total);
    fclose(g);

    f = rerr_open(path, 20000);
    sink_t s = {0};
    sink_reset(&s, 0);
    char buf[1024];
    char pt[128];
    hout_t o;
    hout_init(&o, sink_send, &s, buf, sizeof(buf));
    int sent = hist_range_emit(f, line, sizeof(line), tparse, 0, 0, 300,
                               rows_ok, total, hist_range_step(rows_ok, 300),
                               &o, pt, sizeof(pt));
    fclose(f);

    int tail = sent >= 0 ? hist_range_tail(&o, pt, sizeof(pt), sent) : -1;

    char *copy = malloc(s.n + 1);
    if (s.n == 0) {
        copy[0] = '\0';
    } else {
        memcpy(copy, s.b, s.n);
        copy[s.n] = '\0';
    }
    bool found = (strstr(copy, "],\"n\":") != NULL);
    CHECK(sent == -2 && tail == -1 && !found,
          "график: ошибка чтения во втором проходе — -2, JSON не закрыт");
    free(copy);

    size_t n_before_reset = s.n;
    unsigned calls_before_reset = s.calls;
    sink_reset(&s, 0);
    printf("  ошибка чтения во втором проходе: отправлено %zu Б, вызовов %u\n",
           n_before_reset, calls_before_reset);
}
/* ошибка чтения на смещении 0 и в середине файла — до первой строки
   интервала / до первой точки (порчи R2, R5: ошибка, учтённая только при rows > 0 / sent > 0)   */
static void t_range_read_err_edges(void)
{
    const char *path = "/tmp/tho_r.csv";
    char line[128];
    long total = 0;

    /* размер файла и контрольный подсчёт по всему диапазону */
    FILE *g = fopen(path, "r");
    if (!g) { printf("SKIP: нет %s\n", path); return; }
    fseek(g, 0, SEEK_END);
    long mid = ftell(g) / 2;
    rewind(g);
    long total_all = 0;
    int rows_all = hist_range_count(g, line, sizeof(line), tparse, 0, 0, &total_all);
    fclose(g);

    /* контрольный подсчёт для интервала начиная с from_mid */
    long long from_mid = 1788463052LL + 2000LL * 3600LL;
    g = fopen(path, "r");
    long total_mid = 0;
    int rows_mid = hist_range_count(g, line, sizeof(line), tparse, from_mid, 0, &total_mid);
    fclose(g);

    /* первый проход: hist_range_count, ошибка на 0 и в середине */
    int ok1[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        long off = k == 0 ? 0 : mid;
        long long from = k == 0 ? 0 : from_mid;
        FILE *f = rerr_open(path, off);
        if (!f) { printf("SKIP: поток с ошибкой чтения не открылся\n"); return; }
        int rows = hist_range_count(f, line, sizeof(line), tparse, from, 0, &total);
        fclose(f);
        ok1[k] = (rows == -1);
    }
    CHECK(ok1[0], "график: ошибка чтения в первом проходе на смещении 0 — -1, а не пустой интервал");
    CHECK(ok1[1], "график: ошибка чтения в первом проходе в середине файла, до первой строки интервала — -1, а не пустой интервал");

    /* второй проход: hist_range_emit, ошибка на 0 и в середине */
    int ok2[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        long off = k == 0 ? 0 : mid;
        long long from = k == 0 ? 0 : from_mid;
        int rows = k == 0 ? rows_all : rows_mid;
        long tot  = k == 0 ? total_all : total_mid;
        FILE *f = rerr_open(path, off);
        if (!f) { printf("SKIP: поток с ошибкой чтения не открылся\n"); return; }
        sink_t s = {0};
        sink_reset(&s, 0);
        char buf[1024];
        char pt[128];
        hout_t o;
        hout_init(&o, sink_send, &s, buf, sizeof(buf));
        int sent = hist_range_emit(f, line, sizeof(line), tparse, from, 0, 300,
                                   rows, tot, hist_range_step(rows, 300),
                                   &o, pt, sizeof(pt));
        fclose(f);
        ok2[k] = (sent == -2 && rows > 0);
        sink_reset(&s, 0);
    }
    CHECK(ok2[0], "график: ошибка чтения во втором проходе на смещении 0 — -2, а не 0 точек в закрытом JSON");
    CHECK(ok2[1], "график: ошибка чтения во втором проходе в середине файла, до первой точки — -2, а не 0 точек в закрытом JSON");
}
/* (разбор opt1, порча I): отсечка второго прохода   */
static void t_range_cutoff(void)
{
    FILE *w = fopen("/tmp/tho_cut.csv", "w");
    fprintf(w, "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
    for (int i = 0; i < 5; i++)
        fprintf(w, "%lld,%.2f,%.2f,24.0,50,1,0,r\n",
                1788463052LL + (long long)i * 3600LL, 50.0 + (double)i, 50.0 + (double)i);
    fclose(w);

    FILE *f = fopen("/tmp/tho_cut.csv", "r");
    sink_t s = {0};
    sink_reset(&s, 0);
    char buf[1024];
    char pt[128];
    char line[128];
    hout_t o;
    hout_init(&o, sink_send, &s, buf, sizeof(buf));
    int sent = hist_range_emit(f, line, sizeof(line), tparse, 0, 0, 300, 3, 3, 1,
                               &o, pt, sizeof(pt));
    fclose(f);
    CHECK(sent == 3,
          "график: второй проход отдаёт не больше строк, чем насчитал первый (дописанные между проходами — нет)");
    sink_reset(&s, 0);
}
int main(void)
{
    t_export_samples();
    t_export_longhdr();   // opt2 (П-5)
    t_export_fail();
    t_export_real();
    t_range_samples();
    t_range_fail();
    t_range_read_err();   // opt2 (П-1)
    t_range_read_err_edges();
    t_range_cutoff();     // opt2 (П-3, порча I)
    t_range_real();
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
