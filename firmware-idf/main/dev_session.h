// Начало текущего сеанса измерений прибора (с последнего сброса на приборе). Чистая логика, хост-тест
// test/host/test_dev_session.c. Отдельного поля «начало сеанса» в протоколе нет: берётся время записи №1 текущего
// сеанса; если она затёрта кольцом или не прочитана — конец предыдущего сеанса из заголовка 0x0C0D.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "radex_ekosf.h"

#define DEV_SESSION_GAP_S    540            // пауза после конца прошлого сеанса: меньше цикла прибора (600 с)
#define DEV_SESSION_SLACK_S  60             // запас на расхождение часов при переводе в эпоху платы
#define DEV_SESSION_REREAD_S (6 * 3600)     // повторное чтение заголовка без смены сеанса

// Сквозной индекс записи №1 текущего сеанса
static inline bool dev_session_first_gidx(const radex_arch_hdr_t *h, uint16_t *gidx)
{
    uint16_t count = h->sess[0].count;
    if (h->n_sess == 0 || count == 0 || (uint32_t)count > RADEX_ARCH_RING)
        return false;
    if ((uint32_t)h->last_gidx >= RADEX_ARCH_RING)
        return false;
    uint32_t g = (uint32_t)h->last_gidx + (uint32_t)RADEX_ARCH_RING - (uint32_t)(count - 1u);
    *gidx = (uint16_t)(g % (uint32_t)RADEX_ARCH_RING);
    return true;
}

// Проверка: запись действительно №1 текущего сеанса и время заполнено
static inline bool dev_session_rec_ok(const radex_arch_hdr_t *h, const radex_arch_rec_t *r)
{
    return r->raw0 == h->cur_session && r->idx == 1u && r->time_s2000 != 0u;
}

// Нижняя граница начала: конец первого найденного прошлого сеанса + GAP, либо 0
static inline uint32_t dev_session_prev_end(const radex_arch_hdr_t *h)
{
    for (uint8_t i = 1u; i < h->n_sess; i++) {
        if (h->sess[i].count > 0u && h->sess[i].end_s2000 > 0u) {
            uint32_t e = h->sess[i].end_s2000;
            if (h->sess[0].count > 0u && e >= h->sess[0].end_s2000)
                return 0u; // часы переводили назад
            return e + (uint32_t)DEV_SESSION_GAP_S;
        }
    }
    return 0u;
}

// Перевод с epoch устройства в эпоху платы; 0 если не определено
static inline int64_t dev_session_unix(uint32_t start_s2000, int64_t board_unix, uint32_t dev_s2000)
{
    if (start_s2000 == 0u || start_s2000 > dev_s2000)
        return 0;
    return board_unix - (int64_t)(dev_s2000 - start_s2000) - (int64_t)DEV_SESSION_SLACK_S;
}

// Начало окна оценки по умолчанию: всегда сеанс прибора; отметка замера — только когда он неизвестен; иначе 0
static inline int64_t dev_session_window_from(int64_t user_start, int64_t dev_start)
{
    if (dev_start > 0)  return dev_start;
    if (user_start > 0) return user_start;
    return 0;
}

// Ключ решения о повторном чтении заголовка
typedef struct { bool have; uint16_t session; uint16_t sessions; int64_t at_s; } dev_session_key_t;

// Нужна ли перечитать заголовок: смена сеанса, смена числа сеансов, или прошло REREAD
static inline bool dev_session_need_read(const dev_session_key_t *k, uint16_t session, uint16_t sessions, int64_t up_s)
{
    if (!k->have)                       return true;
    if (k->session != session)          return true;
    if (k->sessions != sessions)        return true;
    if (up_s - k->at_s >= (int64_t)DEV_SESSION_REREAD_S) return true;
    return false;
}
