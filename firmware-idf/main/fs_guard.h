// Завершение записи на SPIFFS — общая функция.
// Дефект в стеке: SPIFFS_close при отказе сброса кэша не возвращает дескриптор;
// при max_files = 5 после пяти отказов fopen даёт EIO.
// Порядок: ferror, fflush, fsync, ровно один fclose.
// Первая ошибка сохраняется в errno.
// fclose может вернуть 0 при потерянной записи,
// поэтому успех — только если все четыре ступени чисты.

#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

// 0 — запись подтверждена; -1 — нет, errno = первая ошибка. Поток закрыт в любом случае.
static inline int fsg_close_write(FILE *f)
{
    if (!f) {
        errno = EINVAL;
        return -1;
    }
    int first = ferror(f) ? EIO : 0;
    errno = 0;
    if (fflush(f) != 0 && !first) first = errno ? errno : EIO;
    errno = 0;
    if (fsync(fileno(f)) != 0 && !first) first = errno ? errno : EIO;
    errno = 0;
    if (fclose(f) != 0 && !first) first = errno ? errno : EIO;
    errno = first;
    return first ? -1 : 0;
}

// Блок раздела целиком стёрт (0xFF): только такой раздел можно форматировать без потери истории.
static inline bool fsg_blank(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0xFF) return false;
    }
    return true;
}
