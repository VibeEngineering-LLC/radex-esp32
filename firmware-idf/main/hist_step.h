#pragma once
#include <stdint.h>
#include <stdlib.h>

// Число корзин
#define HSTEP_BUCKETS 464u

// Корзина: число и сумма шагов
typedef struct hstep_bin {
    uint32_t count;
    uint64_t sum;
} hstep_bin;

// Состояние одного столбца
typedef struct hstep_col {
    long long prev;
    unsigned char has;
    hstep_bin bin[HSTEP_BUCKETS];
} hstep_col;

// Состояние трёх столбцов
typedef struct hstep_state {
    hstep_col col[3];
} hstep_state;

// Индекс корзины для шага s
static inline unsigned hstep_bin_index(uint32_t s) {
    if (s < 16u) return (unsigned)s;
    unsigned e = 0u;
    uint32_t v = s;
    while ((v >>= 1) != 0u) ++e;
    unsigned sh = e - 4u;
    return 16u + sh * 16u + ((s >> sh) & 15u);
}

static inline void hstep_add(void **state, int col, long long ts, unsigned w) {
    if (state == NULL || w == 0u || col < 0 || col > 2) return;

    if (*state == NULL) {
        *state = calloc(1u, sizeof(hstep_state));
        if (*state == NULL) return;
    }

    hstep_state *st = (hstep_state *)*state;
    hstep_col *c = &st->col[col];

    if (c->has != 0u) {
        long long dt = ts - c->prev;
        if (dt > 0) {
            long long sll = (dt + (long long)(w / 2u)) / (long long)w;
            if (sll > 0) {
                uint32_t s;
                if (sll > 0x7FFFFFFFLL) s = 0x7FFFFFFFu;
                else s = (uint32_t)sll;

                if (s > 0u) {
                    unsigned idx = hstep_bin_index(s);
                    c->bin[idx].count += (uint32_t)w;
                    c->bin[idx].sum += (uint64_t)s * (uint64_t)w;
                }
            }
        }
    }

    c->prev = ts;
    c->has = 1u;
}

static inline void hstep_finish(void **state, long med[3]) {
    int i;
    if (med != NULL) med[0] = med[1] = med[2] = 0;

    if (state == NULL || *state == NULL) {
        if (state != NULL) {
            free(*state);
            *state = NULL;
        }
        return;
    }

    hstep_state *st = (hstep_state *)*state;

    if (med != NULL) {
        for (i = 0; i < 3; ++i) {
            hstep_col *c = &st->col[i];
            uint64_t n = 0;
            unsigned j;

            for (j = 0; j < HSTEP_BUCKETS; ++j) {
                n += (uint64_t)c->bin[j].count;
            }

            if (n == 0u) {
                med[i] = 0;
                continue;
            }

            uint64_t target = n / 2u;
            uint64_t acc = 0;

            for (j = 0; j < HSTEP_BUCKETS; ++j) {
                uint32_t cnt = c->bin[j].count;
                if (cnt == 0u) continue;

                acc += (uint64_t)cnt;
                if (acc > target) {
                    uint64_t sum = c->bin[j].sum;
                    uint64_t q = sum / (uint64_t)cnt;
                    uint64_t r = sum % (uint64_t)cnt;
                    if ((r * 2u) >= (uint64_t)cnt) ++q;
                    med[i] = (long)q;
                    break;
                }
            }
        }
    }

    free(*state);
    *state = NULL;
}