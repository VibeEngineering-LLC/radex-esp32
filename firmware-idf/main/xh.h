#pragma once
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "xh_core.h"

/* Э2: копия истории в PSRAM (USB-вариант). Источник — журнал radexlog; файла radon.csv нет. */

bool     xh_init(void);                        /* PSRAM-копия на XLOG_CAP строк (иначе половина), false — памяти нет */
void     xh_lock(void);                        /* блокировка */
void     xh_unlock(void);                      /* разблокировка */
void     xh_clear(void);                       /* очистка */
void     xh_load_rec(const uint8_t rec[32]);   /* при старте, каждая запись журнала */
void     xh_add_rec(const uint8_t rec[32]);    /* после записи в журнал */
void     xh_evict(void *u, const uint8_t *sec);/* обратный вызов кольца перед стиранием старейшего сектора */
void     xh_bulk_begin(void);                  /* В6: начало пакета строк */
void     xh_bulk_end(void);                    /* конец пакета: одна сортировка */
bool     xh_ready(void);                       /* готовность к чтению */
uint32_t xh_rows(void);                        /* количество строк */
uint32_t xh_cap(void);                         /* ёмкость */
uint32_t xh_arch_min_ts(void);                 /* минимальный ts архива */
bool     xh_first_ge(int64_t ts, xh_row_t *out);/* первая строка с ts ≥ заданного */
bool     xh_last(xh_row_t *out);               /* последняя строка */
uint32_t xh_count(int64_t from, int64_t to);   /* количество строк в диапазоне */
FILE    *xh_open(int64_t from, int64_t to);    /* поток CSV как radon.csv, NULL и errno ENOMEM без копии */
int      xh_stats_json(char *buf, size_t n);   /* статистика JSON */
bool     xh_imp_begin(void);                   /* начало импорта */
uint32_t xh_imp_staged(void);                /* строк в буфере импорта, до commit */
bool     xh_imp_active(void);                  /* импорт активен */
bool     xh_imp_add(int64_t ts, float radon, float avg, float temp, float hum);/* строка импорта */
int      xh_imp_commit(int64_t *first, int64_t *last);/* добавлено строк, -1 ошибка, first/last — по всему файлу */
void     xh_imp_abort(void);                   /* отмена импорта */
#define XH_HAS_PARTIAL 1
bool     xh_imp_partial(uint32_t *want);        /* последний commit записал не всё: true, want — сколько собирался */
int      xh_test_upsert(int64_t start, int64_t end);/* 0, -2 нет места (32 замера), -1 ошибка NVS; end==0 — замер идёт */
bool     xh_test_close(int64_t start, int64_t end);/* закрыть замер */
bool     xh_test_find(int64_t start, int64_t *end);/* найти замер, end=0 если идёт */
bool     xh_test_del(int64_t start);           /* удалить замер */
int      xh_test_label_get(int64_t start, char *out, size_t n);/* метка замера */
bool     xh_test_label_set(int64_t start, const char *label);/* установить метку */
int      xh_tests_list_json(char *buf, size_t len, int64_t active);/* список замеров JSON */
int      xh_test_points_json(int64_t start, char *buf, size_t len);/* точки замера JSON */
