// -opt1 (F2, F3): потоковая выдача истории по HTTP — чистая логика без ESP-IDF, хост-тест test/host/test_hist_out.c.
// Отправка — через обратный вызов (в прошивке: httpd_resp_send_chunk, web_server.c). Завершающий пустой чанк здесь не шлётся:
// его шлёт обработчик после проверки поколения файла, иначе клиент получил бы «целый» ответ из двух версий файла.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// блок выгрузки CSV (до opt1 — 1024): в 4 раза меньше вызовов отправки
#define HIST_EXPORT_BLK 4096
// Первая строка читается не длиннее 1023 Б (буфер 1024). При заголовке «time,…» длиннее 1023 Б предыдущая версия
// отдавала канонический заголовок и остаток длинной строки; блок 4096 съедал строку целиком, что приводило к отличиям
// в выгрузке. Прошивка такой заголовок не пишет (46 Б) — требуется побайтное совпадение.
#define HIST_EXPORT_HDR_MAX 1024

// 0 — отправлено, иначе код ошибки
typedef int (*hout_send_fn)(void *ctx, const char *b, size_t n);

// 0 — весь файл отправлен; -1 — сбой отправки (клиент ушёл/таймаут), отправки больше не идут; -2 — ошибка чтения
// (ранее выглядела как конец файла, из-за чего урезанный CSV получал нормальный конец). Заголовок старого файла (…,n
// — 6 кол.) заменяется каноническим 8-колоночным; строки данных уходят побайтно.
static inline int hist_export_stream(FILE *f, char *buf, size_t cap, const char *canon_hdr,
                                     hout_send_fn send, void *ctx, unsigned *calls)
{
    /* первая строка: если заголовок — шлём канонический, иначе перемотка к началу */
    if (fgets(buf, (int)(cap < HIST_EXPORT_HDR_MAX ? cap : HIST_EXPORT_HDR_MAX), f) && strncmp(buf, "time,", 5) == 0) {
        (*calls)++;
        if (send(ctx, canon_hdr, strlen(canon_hdr)) != 0)
            return -1;
    } else {
        rewind(f);
    }

    /* тело файла блоками */
    size_t n;
    while ((n = fread(buf, 1, cap, f)) > 0) {
        (*calls)++;
        if (send(ctx, buf, n) != 0)
            return -1;
    }

    return ferror(f) ? -2 : 0;
}

#include <math.h>
#include "radon_stats.h"   // radon_row_t

/* ── тип колбэка парсинга строки CSV ── */
typedef bool (*hout_parse_fn)(const char *line, radon_row_t *out);  // в прошивке radon_csv_parse

/* ── аккумулятор пакетов ── */
typedef struct {
    hout_send_fn send;
    void *ctx;
    char *buf;
    size_t cap, len;
    int err;              /* первый ненулевой код send; после него ничего не отправляется */
    unsigned calls;       /* число вызовов send */
} hout_t;

static inline void hout_init(hout_t *o, hout_send_fn send, void *ctx, char *buf, size_t cap)
{
    o->send = send;
    o->ctx  = ctx;
    o->buf  = buf;
    o->cap  = cap;
    o->len  = 0;
    o->err  = 0;
    o->calls = 0;
}

static inline int hout_flush(hout_t *o)
{
    if (o->err) return o->err;
    if (o->len == 0) return 0;
    o->calls++;
    o->err = o->send(o->ctx, o->buf, o->len);
    o->len = 0;
    return o->err;
}

/* готовый кусок никогда не режется между двумя send */
static inline int hout_put(hout_t *o, const char *d, size_t n)
{
    if (o->err) return o->err;
    if (n > o->cap - o->len) {
        if (hout_flush(o) != 0) return o->err;
    }
    if (n > o->cap) {
        o->calls++;
        o->err = o->send(o->ctx, d, n);
        return o->err;
    }
    memcpy(o->buf + o->len, d, n);
    o->len += n;
    return 0;
}

/* ── первый проход: подсчёт строк в интервале ── */
/* rows — строки файла в интервале (по ним прореживание и отсечка), total — измерения (сумма весов). -1 — ошибка
   чтения (ранее выглядела как конец файла: занижённый rows в «целом» ответе). */
static inline int hist_range_count(FILE *f, char *line, size_t lsz,
                                   hout_parse_fn parse,
                                   long long from, long long to,
                                   long *total)
{
    int rows = 0;
    long t = 0;
    radon_row_t row;
    while (fgets(line, (int)lsz, f)) {
        if (parse(line, &row) &&
            row.ts >= from && (to == 0 || row.ts <= to)) {
            rows++;
            t += (long)row.w;
        }
    }
    *total = t;
    return ferror(f) ? -1 : rows;
}

/* ── шаг прореживания ── */
static inline int hist_range_step(int rows, int max)
{
    int step = 1;
    if (rows > max) {
        step = rows / max;
        if (step < 1) step = 1;
    }
    return step;
}

/* ── форматирование одной точки (байты вывода не меняются) ── */
static inline int hist_range_point(char *out, size_t osz, const radon_row_t *row)
{
    long long ts = (long long)row->ts;
    float radon = row->radon, temp = row->temp, hum = row->hum;
    float r_f = radon;
    float c_f = temp;
    float h_f = hum;
    if (isnan(radon)) r_f = -1.0f;
    if (isnan(temp))  c_f = -100.0f;
    if (isnan(hum) || hum == 255.0f) h_f = -1.0f;
    char rs[16], cs[16], hs[16];
    if (r_f < 0 || isnan(r_f)) snprintf(rs, sizeof(rs), "null");
    else                       snprintf(rs, sizeof(rs), "%.2f", r_f);
    if (c_f < -90 || isnan(c_f)) snprintf(cs, sizeof(cs), "null");
    else                         snprintf(cs, sizeof(cs), "%.1f", c_f);
    if (h_f < 0 || h_f > 100 || isnan(h_f)) snprintf(hs, sizeof(hs), "null");
    else                                    snprintf(hs, sizeof(hs), "%.0f", h_f);
    return snprintf(out, osz, "{\"t\":%lld,\"r\":%s,\"c\":%s,\"h\":%s,\"w\":%u}", ts, rs, cs, hs, (unsigned)row->w);
}

/* ── второй проход: отдача точек ── */
/* возвращает число отданных точек, -1 при ошибке send, -2 при ошибке чтения файла;
   НЕ вызывает flush и НЕ пишет хвост — вызывающий проверяет генерацию файла первым */
static inline int hist_range_emit(FILE *f, char *line, size_t lsz,
                                  hout_parse_fn parse,
                                  long long from, long long to,
                                  int max, int rows, long total, int step,
                                  hout_t *o, char *pt, size_t ptsz)
{
    int n = snprintf(pt, ptsz, "{\"total\":%ld,\"rows\":%d,\"step\":%d,\"points\":[", total, rows, step);
    if (n < 0 || (size_t)n >= ptsz) return -1;
    if (hout_put(o, pt, (size_t)n) != 0) return -1;

    int count = 0;
    int sent = 0;
    int send_first = 1;
    radon_row_t row;

    while (fgets(line, (int)lsz, f)) {
        /* второй проход не отдаёт больше, чем насчитал первый
           (между проходами дописываются строки) */
        if (sent >= rows) break;

        if (!parse(line, &row)) continue;

        long long ts = (long long)row.ts;
        if (!(ts >= from && (to == 0 || ts <= to))) continue;

        if (rows > max && count % step != 0 && count != 0 && count != rows - 1) {
            count++;
            continue;
        }
        if (count == 0 || send_first) {
            send_first = 0;
        } else if (rows > max && count % step != 0) {
            count++;
            continue;
        }

        /* запятая перед точкой, начиная со второй отданной (одним куском с точкой) */
        pt[0] = ',';
        int pl = hist_range_point(pt + 1, ptsz - 1, &row);
        if (pl < 0 || (size_t)pl >= ptsz - 1) return -1;
        if (hout_put(o, sent > 0 ? pt : pt + 1, (size_t)pl + (sent > 0 ? 1 : 0)) != 0) return -1;

        sent++;
        count++;
    }

    if (o->err) return -1;
    return ferror(f) ? -2 : sent;
}

/* ── USB: те же два прохода по готовым строкам (без CSV); next возвращает false в конце, ошибок чтения нет ── */
typedef bool (*hout_next_fn)(void *src, radon_row_t *out);

static inline int hist_range_count_it(hout_next_fn next, void *src,
                                      long long from, long long to,
                                      long *total)
{
    int rows = 0;
    long t = 0;
    radon_row_t row;
    while (next(src, &row)) {
        if (row.ts >= from && (to == 0 || row.ts <= to)) {
            rows++;
            t += (long)row.w;
        }
    }
    *total = t;
    return rows;
}

static inline int hist_range_emit_it(hout_next_fn next, void *src,
                                     long long from, long long to,
                                     int max, int rows, long total, int step,
                                     hout_t *o, char *pt, size_t ptsz)
{
    int n = snprintf(pt, ptsz, "{\"total\":%ld,\"rows\":%d,\"step\":%d,\"points\":[", total, rows, step);
    if (n < 0 || (size_t)n >= ptsz) return -1;
    if (hout_put(o, pt, (size_t)n) != 0) return -1;

    int count = 0;
    int sent = 0;
    int send_first = 1;
    radon_row_t row;

    while (next(src, &row)) {
        if (sent >= rows) break;

        long long ts = (long long)row.ts;
        if (!(ts >= from && (to == 0 || ts <= to))) continue;

        if (rows > max && count % step != 0 && count != 0 && count != rows - 1) {
            count++;
            continue;
        }
        if (count == 0 || send_first) {
            send_first = 0;
        } else if (rows > max && count % step != 0) {
            count++;
            continue;
        }

        pt[0] = ',';
        int pl = hist_range_point(pt + 1, ptsz - 1, &row);
        if (pl < 0 || (size_t)pl >= ptsz - 1) return -1;
        if (hout_put(o, sent > 0 ? pt : pt + 1, (size_t)pl + (sent > 0 ? 1 : 0)) != 0) return -1;

        sent++;
        count++;
    }

    if (o->err) return -1;
    return sent;
}
/* ── хвост + flush ── */
static inline int hist_range_tail(hout_t *o, char *pt, size_t ptsz, int sent)
{
    int n = snprintf(pt, ptsz, "],\"n\":%d}", sent);
    if (n < 0 || (size_t)n >= ptsz) return -1;
    if (hout_put(o, pt, (size_t)n) != 0) return -1;
    return hout_flush(o) != 0 ? -1 : 0;
}
