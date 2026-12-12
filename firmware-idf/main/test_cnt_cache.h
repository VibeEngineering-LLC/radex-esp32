#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define TCC_SLOTS 16

typedef struct {
    int64_t  start;
    int64_t  size;
    int64_t  mtime;
    uint32_t gen;
} tcc_key_t;

typedef struct {
    bool      used;
    tcc_key_t key;
    hist_cnt_t val;
} tcc_slot_t;

typedef struct {
    tcc_slot_t slot[TCC_SLOTS];
    unsigned   next;
} tcc_t;

static inline void tcc_clear(tcc_t *c)
{
    memset(c, 0, sizeof(*c));
}

static inline bool tcc_get(const tcc_t *c, const tcc_key_t *k, hist_cnt_t *out)
{
    unsigned i;

    if (k->size < 0)
        return false;

    for (i = 0; i < TCC_SLOTS; i++) {
        if (c->slot[i].used &&
            c->slot[i].key.start == k->start &&
            c->slot[i].key.size  == k->size &&
            c->slot[i].key.mtime == k->mtime &&
            c->slot[i].key.gen   == k->gen) {
            *out = c->slot[i].val;
            return true;
        }
    }

    return false;
}

static inline void tcc_put(tcc_t *c, const tcc_key_t *k, const hist_cnt_t *val)
{
    unsigned i;

    if (k->size < 0)
        return;

    /* дубликат по start — перезапись */
    for (i = 0; i < TCC_SLOTS; i++) {
        if (c->slot[i].used && c->slot[i].key.start == k->start) {
            c->slot[i].key = *k;
            c->slot[i].val = *val;
            return;
        }
    }

    /* первый свободный слот */
    for (i = 0; i < TCC_SLOTS; i++) {
        if (!c->slot[i].used) {
            c->slot[i].used = true;
            c->slot[i].key  = *k;
            c->slot[i].val  = *val;
            return;
        }
    }

    /* свободных нет — вытесняем по c->next (round-robin) */
    c->slot[c->next].used = true;
    c->slot[c->next].key  = *k;
    c->slot[c->next].val  = *val;
    c->next = (c->next + 1u) % TCC_SLOTS;
}
