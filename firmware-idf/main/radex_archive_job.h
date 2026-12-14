// Загрузка архива прибора по USB в историю платы: состояние, запросы из веб-сервера, выполнение в задаче radex_usb
// (владелец USB-шины). Логика чтения — radex_archive.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RADEX_ARCH_KIND_PREVIEW 1   // только заголовок: сколько записей, сколько поместится
#define RADEX_ARCH_KIND_LOAD    2   // чтение архива и запись в историю
#define RADEX_ARCH_KIND_REPLACE_DRY 3   // замена участка архивом — только подсчёт (архив читается целиком, ничего не пишется)
#define RADEX_ARCH_KIND_REPLACE     4   // замена участка архивом — в границах архива строки истории и замера заменяются архивными

// Из веб-сервера. 0 — принято; 1 — уже идёт; 2 — канал не USB; 3 — часы платы не синхронизированы;
// 4 — идёт чтение журнала. max_rows: 0 — весь архив, иначе только max_rows НОВЕЙШИХ записей.
// Принятый запрос, который задача radex_usb не взяла за 20 с (нет прибора), снимается с ошибкой "timeout".
int  radex_archive_request(int kind, uint32_t max_rows);
void radex_archive_cancel(void);
void radex_archive_device_lost(void);           // из radex_usb.c при потере прибора: непринятый запрос снимается ("usb")
bool radex_archive_busy(void);                  // запрос принят или задание идёт
int  radex_archive_json(char *buf, size_t len); // состояние для GET /api/archive; длина или -1
int  radex_sync_json(char *buf, size_t n);       // Э2.11, только USB: поля синхронизации для /api/system

// Из главного цикла radex_usb_task: выполнить принятый запрос. true — задание выполнялось.
bool radex_archive_run(void);
