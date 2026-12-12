// (r4): безопасная замена файла истории и восстановление после сбоя (см. hist_swap.h).
#include "hist_swap.h"

static bool ren(const hist_ops_t *o, void *c, const char *from, const char *to)
{
    for (int i = 0; i <= HIST_SWAP_RETRIES; i++) {
        if (o->rename(c, from, to)) return true;
    }
    return false;
}

bool hist_swap(const hist_ops_t *o, void *c, const char *dst, const char *tmp, const char *bak)
{
    if (!o->exists(c, tmp)) return false;
    if (o->exists(c, dst)) {
        if (o->exists(c, bak)) o->remove(c, bak);
        if (!ren(o, c, dst, bak)) return false;
    }
    if (ren(o, c, tmp, dst)) {
        if (o->exists(c, bak)) o->remove(c, bak);
        return true;
    }
    if (o->exists(c, bak)) ren(o, c, bak, dst);
    return false;
}

bool hist_discard(const hist_ops_t *o, void *c, const char *p, const char *wip)
{
    for (int i = 0; i <= HIST_SWAP_RETRIES; i++) {
        if (o->remove(c, p)) return true;
    }
    return wip != NULL && ren(o, c, p, wip);   // .wip при восстановлении удаляется всегда
}

int hist_recover(const hist_ops_t *o, void *c, const hist_names_t *n)
{
    if (n->wip && o->exists(c, n->wip)) o->remove(c, n->wip);
    const char *cand[4] = { n->dst, n->neu, n->bak, n->old };
    long r[4];
    for (int i = 0; i < 4; i++) {
        r[i] = (cand[i] && o->exists(c, cand[i])) ? o->rows(c, cand[i]) : -2;
    }
    bool dst_ex = r[0] != -2;
    if (r[0] > 0) {   // dst с ХОТЯ БЫ ОДНОЙ строкой; только заголовок (0 строк) — не «цел»: любая копия с данными лучше
        // dst цел (есть заголовок): bak и файл прежней сборки — лишние. Устаревший bak (замена прошла, remove(bak) не удался)
        // может быть БОЛЬШЕ dst — например, после замены участка архивом строк стало меньше — и не должен его вытеснить.
        for (int i = 2; i < 4; i++) {
            if (r[i] != -2) {
                o->remove(c, cand[i]);
                r[i] = -2;
            }
        }
    } else if (r[0] < 0 && r[3] != -2 && dst_ex) {
        o->remove(c, n->old);
        r[3] = -2;
    }
    int best = -1;
    bool any = false;
    for (int i = 0; i < 4; i++) {
        if (r[i] != -2) any = true;
        if (r[i] >= 0 && (best < 0 || r[i] > r[best])) best = i;
    }
    if (!any) return 0;
    if (best < 0) {
        if (dst_ex) return 0;
        for (int i = 1; i < 4; i++) {
            if (r[i] != -2) return ren(o, c, cand[i], n->dst) ? 0 : -1;
        }
        return -1;
    }
    if (best != 0) {
        if (dst_ex) o->remove(c, n->dst);
        if (!ren(o, c, cand[best], n->dst)) return -1;
    }
    for (int i = 1; i < 4; i++) {
        if (i != best && r[i] != -2) o->remove(c, cand[i]);
    }
    return 0;
}

bool hist_append_allowed(const hist_ops_t *o, void *c, const hist_names_t *n)
{
    if (o->exists(c, n->dst)) return true;
    if (n->neu && o->exists(c, n->neu)) return false;
    if (n->bak && o->exists(c, n->bak)) return false;
    if (n->old && o->exists(c, n->old)) return false;
    return true;
}
