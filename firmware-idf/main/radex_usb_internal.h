// доступ radex_archive_job.c к USB-шине (реализация — radex_usb.c). Вызывать только из задачи radex_usb.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "radex_ekosf.h"

bool usbi_alive(void);                              // прибор открыт и не отключён
bool usbi_get_header(radex_arch_hdr_t *h);          // 0x0BC2 + 0x0C04 + 0x0C0D
bool usbi_seek(uint16_t gidx);                      // 0x0C05 + пауза 150 мс
int  usbi_page(radex_arch_rec_t *out, int max);     // 0x0C0E: число записей, 0 — конец, -1 — сбой
bool usbi_dev_clock(uint32_t *s2000);               // часы прибора из последнего 0x0BC2
bool usbi_journal_busy(void);                       // идёт (или ждёт) чтение журнала
