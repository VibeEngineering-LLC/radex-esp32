// прошивка по сети (OTA) с откатом; v1.14.3 — без пароля. Логика проверки — ota_check.h (хост-тест).
#pragma once
#include <esp_http_server.h>
#include "ota_check.h"

// POST /api/ota[?crossgrade=usb|ble]: тело — <имя проекта>.bin; пароля нет, доступ — как у остальных /api/*.
esp_err_t ota_http_handler(httpd_req_t *req);
esp_err_t ota_http_locked(httpd_req_t *req);   // то же под замком — этот обработчик и регистрируется
// Для обновления с GitHub (ota_github.c): замок раздела, решение о приёме, отметка «образ принят».
bool ota_try_claim(void);
void ota_release(void);
int  ota_gate_now(void);
void ota_mark_done(void);
// Вызвать в начале app_main: журнал режима отката и загрузчика, признак «образ на
// проверке». Задачу подтверждения не создаёт.
void ota_boot_check(void);
// Вызывать ПОСЛЕ wifi_manager_init — задача подтверждения читает состояние Wi-Fi (группа событий менеджера
// сети создаётся там). Образ не на проверке — ничего не делает.
void ota_health_start(void);
// (R1): веб-сервер поднят и все обработчики зарегистрированы — дальше живость проверяется работой в потоке httpd
// (httpd_queue_work каждые OTA_HEALTH_TICK_MS), а не этим разовым вызовом.
void ota_health_httpd(httpd_handle_t h);
// Отметка живости: OTA_H_LINK вызывает каждый цикл задачу выбора канала связи (link_task, radex_link.c). Это живость
// задачи, не канала: прибор может быть выключен, и годный образ из-за этого не откатывается. Дёшево: пока образ не на
// проверке, только чтение флага.
void ota_health_beat(unsigned bit);
// Признак OTA для /api/system; v1.14.3 — всегда true (OTA есть в каждом образе).
bool ota_enabled(void);
// Образ на проверке после прошивки по сети (паника сторожа включена) — долгую работу с флешем отложить.
bool ota_verify_pending(void);
