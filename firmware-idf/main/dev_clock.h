// : часы прибора — секунды от 2000-01-01 по местному времени прибора (radex_s2000) -> секунды Unix по
// поясу платы (TZ из настроек, net_time): то же правило, что у импорта выгрузки прибора (radex_csv_parse, mktime).
// Хост-тест test/host/test_hist_row.c (пояс MSK-3).
#pragma once
#include <stdint.h>
#include <time.h>

static inline int64_t radex_s2000_epoch(uint32_t s2000)
{
    time_t t = (time_t)s2000 + 946684800;   // 2000-01-01 00:00:00 как UTC: поля часов прибора без пояса
    struct tm tm;
    gmtime_r(&t, &tm);
    tm.tm_isdst = -1;
    return (int64_t)mktime(&tm);             // те же поля как местное время платы
}
