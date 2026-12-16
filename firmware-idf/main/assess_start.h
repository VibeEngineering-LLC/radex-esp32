#pragma once
#include <stdint.h>

/* начало оценки по методу, выбранное пользователем на странице;
   после сброса на приборе (новый сеанс) выбор снимается */

#define ASTART_NONE   0
#define ASTART_SESSION 1
#define ASTART_OWN    2
#define ASTART_JUMP_S (6 * 3600)

typedef struct {
    int64_t start; /* выбранный старт (epoch) */
    int64_t dev;   /* старт сеанса на приборе при выборе; 0 = неизвестно */
    int32_t sess;  /* номер сеанса на приборе при выборе; -1 = неизвестно */
    int32_t mode;  /* ASTART_* */
} astart_t;

/* наблюдение: 1 = изменено (сохранить), 0 = нет */
static inline int astart_observe(astart_t *c, int32_t session, int64_t dev_start)
{
    /* 1 */ if (c->mode == ASTART_NONE || session < 0) return 0;
    /* 2 */ if (c->sess < 0) { c->sess = session; c->dev = dev_start; return 1; }
    /* 3 */ if (session != c->sess) { c->mode = ASTART_NONE; return 1; }
    /* 4 */ if (dev_start <= 0) return 0;
    /* 5 */ if (c->dev <= 0) { c->dev = dev_start; return 1; }
    /* 6 */ if (dev_start > c->dev + ASTART_JUMP_S) { c->mode = ASTART_NONE; return 1; }
    /* 7 */ return 0; /* джиттер начала — не смена сеанса */
}

/* старт окна оценки; 0 = не выбран */
static inline int64_t astart_from(const astart_t *c, int64_t dev_start)
{
    if (c->mode == ASTART_SESSION) return dev_start > 0 ? dev_start : c->start;
    if (c->mode == ASTART_OWN)     return c->start;
    return 0;
}
