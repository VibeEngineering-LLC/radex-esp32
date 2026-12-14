#pragma once
/* Журнал дозаписи radexlog (этап Э1): каждая живая точка ещё и во флеш за таблицей разделов.
   Логика — xlog_rec.h / xlog_ring.h (хост-тесты test_xlog_rec.c, test_xlog_ring.c). */
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include "esp_http_server.h"

void xlog_start(void);
void xlog_add_live(time_t now, int64_t dev, float radon, float radon_avg, float temp, float hum);
int  xlog_stats_json(char *buf, size_t n);   /* поля без фигурных скобок, для /api/system */
esp_err_t xlog_http_csv(httpd_req_t *req);     /* GET /api/journal.csv */
esp_err_t xlog_http_raw(httpd_req_t *req);     /* GET /api/journal/raw, только в состоянии foreign */
esp_err_t xlog_http_format(httpd_req_t *req);  /* POST /api/journal/format, тело ERASE-RADEXLOG, только foreign */
#include "xlog_sync.h"
/* Э2, только USB: запись архива/импорта, обход журнала, якорь синхронизации, поля /api/system */
int  xlog_append_rec(const uint8_t rec[32]);
int  xlog_iter_all(int (*cb)(void *c, const uint8_t rec[32]), void *c);
bool xlog_usb_ready(void);
bool xlog_anchor_get(xsync_anchor_t *a);
int  xlog_usb_json(char *buf, size_t n);
