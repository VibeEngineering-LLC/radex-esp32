// хост-тест режима «заменить участок архивом» (hist_merge_commit_ex с rc->rep, hist_swap, radex_arch_replace_check).
// Явная операция: в границах архива [первая годная запись, последняя] из файла убираются ВСЕ строки не из архива, вставляются
// записи архива; вне границ ничего не трогается, кроме «хвоста» (поздние метки живых точек последних циклов). Проверяется на
// синтетике (живой ряд с фазой 0..600 с шагом 10 с, сдвиг на цикл, пропуски живых точек, чужая точка внутри границ), на 65 536
// записях, на боевом состоянии платы (файлы резервной копии — только чтение, если смонтированы), повтором (второй запуск
// ничего не меняет и не переписывает файл), подсчётом без записи (dry), отказами и отменой, обрывом питания на каждом шаге
// замены (запись .wip, приём в .new, замена через .bak) и условиями безопасности (дыра, неполная цепочка, часть архива).
#include "hist_merge.h"
#include "hist_swap.h"
#include "radex_archive.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static char *dup_buf(const char *b, size_t n)
{
    char *r = malloc(n + 1);
    memcpy(r, b, n);
    r[n] = 0;
    return r;
}

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct {
    char  *buf;
    size_t len, cap;
    long   fail_at, cancel_after, cancels;
    bool   finish_ok;
    int    writes, finishes, replaces, aborts;
} sink_t;

static void sink_init(sink_t *s)
{
    memset(s, 0, sizeof(*s));
    s->fail_at = -1;
    s->cancel_after = -1;
    s->finish_ok = true;
}

static bool s_write(void *c, const char *d, size_t n)
{
    sink_t *s = c;
    s->writes++;
    if (s->fail_at >= 0 && (long)(s->len + n) > s->fail_at) return false;
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    memcpy(s->buf + s->len, d, n);
    s->len += n;
    s->buf[s->len] = 0;
    return true;
}

static bool s_finish(void *c, uint64_t b)
{
    sink_t *s = c;
    s->finishes++;
    return s->finish_ok && s->len == b;
}

static void s_abort(void *c) { ((sink_t *)c)->aborts++; }
static bool s_replace(void *c) { ((sink_t *)c)->replaces++; return true; }

static bool s_cancel(void *c)
{
    sink_t *s = c;
    s->cancels++;
    return s->cancel_after >= 0 && s->cancels >= s->cancel_after;
}

static const hist_fs_t OPS = { s_write, s_finish, s_abort, s_replace, s_cancel };

static char *text_of(const radon_arch_row_t *r, size_t n, size_t *len)
{
    size_t cap = 64u + n * 64u;
    char *b = malloc(cap);
    size_t l = (size_t)snprintf(b, cap, "%s", RADON_CSV_HEADER_TXT);
    for (size_t i = 0; i < n; i++) {
        l += (size_t)snprintf(b + l, cap - l, RADON_CSV_ROW_FMT, (long long)r[i].ts, (double)r[i].radon, (double)r[i].radon_avg,
                              (double)r[i].temp, (double)r[i].hum, 1u);
    }
    *len = l;
    return b;
}

// Метки строк данных текста по порядку; возврат — число.
static size_t ts_of(const char *t, size_t len, int64_t *out, size_t cap)
{
    size_t n = 0, pos = 0;
    bool header = true;
    while (pos < len) {
        size_t e = pos;
        while (e < len && t[e] != '\n') e++;
        if (header) {
            header = false;
        } else if (e > pos && n < cap) {
            int64_t v = 0;
            if (hist_line_ts(t + pos, e - pos, &v)) out[n++] = v;
        }
        pos = e + 1;
    }
    return n;
}

static int run_rep(const char *txt, size_t len, radon_arch_row_t *nw, uint32_t nn, int lag, bool dry, sink_t *s, hist_stat_t *st)
{
    uint32_t cap = hist_count_lines(txt, len);
    hist_line_t *idx = malloc((size_t)cap * sizeof(*idx));
    const hist_replace_t rp = { lag, dry };
    const hist_recon_t rc = { .rep = &rp };
    int r = hist_merge_commit_ex(txt, len, idx, cap, nw, nn, &rc, dry ? NULL : &OPS, s, st);
    free(idx);
    return r;
}

#define T0 1789500000LL
#define NA 40
#define CYC 600

static float oa_of(int k) { return 40.0f + (float)(k % 37) * 1.37f + (float)(k % 3) * 0.25f; }

static void arch_rows(radon_arch_row_t *a, int n)
{
    for (int k = 0; k < n; k++) {
        a[k].ts = T0 + (int64_t)k * CYC;
        a[k].radon = oa_of(k);
        a[k].radon_avg = oa_of(k) + 3.0f;
        a[k].temp = 21.5f;
        a[k].hum = 55.0f;
    }
}

// Состояние истории до замены: 3 строки до границ, живой ряд (значение цикла k или, при shifted, цикла k-1) на метке записи + phi,
// пропущены живые точки циклов 5 и 17, чужая точка внутри границ, 2 строки после границ (дальше хвоста).
static size_t hist_before(radon_arch_row_t *h, int phi, bool shifted, int64_t *outside_ts, int *n_outside)
{
    size_t n = 0;
    *n_outside = 0;
    for (int i = 0; i < 3; i++) {
        h[n].ts = T0 - 7200 + i * 600;
        h[n].radon = 33.0f + (float)i;
        h[n].radon_avg = 30.0f;
        h[n].temp = 20.0f;
        h[n].hum = 50.0f;
        outside_ts[(*n_outside)++] = h[n].ts;
        n++;
    }
    for (int k = 0; k < NA; k++) {
        if (k == 5 || k == 17) continue;
        h[n].ts = T0 + (int64_t)k * CYC + phi;
        h[n].radon = shifted ? oa_of(k > 0 ? k - 1 : 0) : oa_of(k);
        h[n].radon_avg = 77.0f;
        h[n].temp = 21.0f;
        h[n].hum = 54.0f;
        n++;
        if (k == 10) {
            h[n].ts = T0 + (int64_t)k * CYC + phi + 300;
            h[n].radon = 12.34f;
            h[n].radon_avg = 12.34f;
            h[n].temp = 21.0f;
            h[n].hum = 54.0f;
            n++;
        }
    }
    int64_t after = T0 + (int64_t)(NA - 1) * CYC + 2000 + phi;
    for (int i = 0; i < 2; i++) {
        h[n].ts = after + i * 600;
        h[n].radon = 99.5f + (float)i;
        h[n].radon_avg = 99.0f;
        h[n].temp = 22.0f;
        h[n].hum = 53.0f;
        outside_ts[(*n_outside)++] = h[n].ts;
        n++;
    }
    return n;
}

// Проверка результата замены: порядок, в границах ровно записи архива, вне границ — только то, что было, промежутки >= 600 с.
static bool check_result(const sink_t *s, const radon_arch_row_t *arch, int na, const int64_t *outside_ts, int n_outside)
{
    static int64_t got[70000];
    size_t n = ts_of(s->buf, s->len, got, 70000);
    int64_t lo = arch[0].ts, hi = arch[na - 1].ts;
    int in = 0, out = 0;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && got[i] < got[i - 1]) return false;
        if (got[i] >= lo && got[i] <= hi) {
            if (in >= na || got[i] != arch[in].ts) return false;
            in++;
        } else {
            for (int j = 0; j < n_outside; j++) {
                if (outside_ts[j] == got[i]) out++;
            }
        }
        if (i > 0 && got[i] - got[i - 1] < 590 && got[i - 1] >= lo - 1 && got[i] <= hi + 1) return false;
    }
    return in == na && out == n_outside && n == (size_t)(na + n_outside);
}

static void t_sweep(bool shifted)
{
    static radon_arch_row_t arch[NA], h[NA * 2 + 16], nw[NA];
    int bad = 0, first_bad = -1, tested = 0;
    for (int phi = 0; phi <= 600; phi += 10) {
        int64_t outside[8];
        int no = 0;
        arch_rows(arch, NA);
        size_t hn = hist_before(h, phi, shifted, outside, &no);
        size_t len = 0;
        char *txt = text_of(h, hn, &len);
        memcpy(nw, arch, sizeof(arch));
        sink_t s;
        sink_init(&s);
        hist_stat_t st;
        int r = run_rep(txt, len, nw, NA, 660, false, &s, &st);
        bool ok = r == HIST_OK && s.replaces == 1 && check_result(&s, arch, NA, outside, no);
        // хвост: живая строка последнего цикла (метка > границы, <= границы + lag) убрана; строки за хвостом остались
        tested++;
        if (!ok) {
            bad++;
            if (first_bad < 0) first_bad = phi;
        }
        free(txt);
        free(s.buf);
    }
    char msg[300];
    snprintf(msg, sizeof(msg), "замена, %s живой ряд, все фазы 0..600 с шаг 10 (%d фаз): в границах ровно 40 записей архива, вне границ — то, что было, порядок, пар нет (первая плохая phi %d)",
             shifted ? "СДВИНУТЫЙ на цикл" : "обычный", tested, first_bad);
    CHECK(bad == 0, msg);
}

static void t_idempotent_dry(void)
{
    static radon_arch_row_t arch[NA], h[NA * 2 + 16], nw[NA], nw2[NA], nw3[NA];
    int64_t outside[8];
    int no = 0;
    arch_rows(arch, NA);
    size_t hn = hist_before(h, 200, false, outside, &no);
    size_t len = 0;
    char *txt = text_of(h, hn, &len);
    memcpy(nw, arch, sizeof(arch));
    sink_t dry;
    sink_init(&dry);
    hist_stat_t sd;
    int r = run_rep(txt, len, nw, NA, 660, true, &dry, &sd);
    CHECK(r == HIST_OK && dry.writes == 0 && dry.finishes == 0 && dry.replaces == 0 && sd.dropped > 0 && sd.new_rows == NA &&
              sd.old_rows == hn - sd.dropped,
          "подсчёт (dry): fs не вызывался, сказано сколько убрать и добавить (новых строк 40)");
    memcpy(nw2, arch, sizeof(arch));
    sink_t s1;
    sink_init(&s1);
    hist_stat_t st1;
    r = run_rep(txt, len, nw2, NA, 660, false, &s1, &st1);
    CHECK(r == HIST_OK && st1.dropped == sd.dropped && st1.new_rows == sd.new_rows && st1.old_rows == sd.old_rows,
          "подсчёт совпадает с настоящей заменой (убрано, добавлено, осталось)");
    memcpy(nw3, arch, sizeof(arch));
    sink_t s2;
    sink_init(&s2);
    hist_stat_t st2;
    r = run_rep(s1.buf, s1.len, nw3, NA, 660, false, &s2, &st2);
    CHECK(r == HIST_OK && st2.unchanged == 1 && st2.dropped == 0 && st2.new_rows == 0 && st2.skipped == NA && s2.writes == 0 && s2.finishes == 0 &&
              s2.replaces == 0,
          "идемпотентность: повторная замена ничего не меняет и файл не переписывает (fs не вызывался, 40 записей уже лежат)");
    static radon_arch_row_t nw4[NA];
    memcpy(nw4, arch, sizeof(arch));
    sink_t s3;
    sink_init(&s3);
    hist_stat_t st3;
    run_rep(s1.buf, s1.len, nw4, NA, 660, true, &s3, &st3);
    CHECK(st3.unchanged == 1 && st3.dropped == 0 && st3.new_rows == 0, "подсчёт после замены: менять нечего");
    free(txt);
    free(s1.buf);
    free(s2.buf);
}

static void t_failures(void)
{
    static radon_arch_row_t arch[NA], h[NA * 2 + 16], nw[NA];
    int64_t outside[8];
    int no = 0;
    arch_rows(arch, NA);
    size_t hn = hist_before(h, 100, false, outside, &no);
    size_t len = 0;
    char *txt = text_of(h, hn, &len);
    char *snap = malloc(len + 1);
    memcpy(snap, txt, len + 1);
    sink_t s;
    hist_stat_t st;
    sink_init(&s);
    s.fail_at = 500;
    memcpy(nw, arch, sizeof(arch));
    int r = run_rep(txt, len, nw, NA, 660, false, &s, &st);
    CHECK(r == HIST_ERR_WRITE && s.aborts == 1 && s.replaces == 0 && memcmp(txt, snap, len) == 0, "ошибка записи посреди замены: WRITE, замены не было, исходный текст цел");
    free(s.buf);
    sink_init(&s);
    s.finish_ok = false;
    memcpy(nw, arch, sizeof(arch));
    r = run_rep(txt, len, nw, NA, 660, false, &s, &st);
    CHECK(r == HIST_ERR_FINISH && s.replaces == 0 && s.aborts == 1, "размер нового файла не сошёлся: FINISH, замены не было");
    free(s.buf);
    sink_init(&s);
    s.cancel_after = 1;
    memcpy(nw, arch, sizeof(arch));
    r = run_rep(txt, len, nw, NA, 660, false, &s, &st);
    CHECK(r == HIST_ERR_CANCEL && s.replaces == 0 && s.aborts == 1 && memcmp(txt, snap, len) == 0, "отмена: CANCEL, замены не было, исходный цел");
    free(s.buf);
    radon_arch_row_t bad[2] = { { 500, 1, 1, 1, 1 }, { 400, 1, 1, 1, 1 } };
    sink_init(&s);
    r = run_rep(txt, len, bad, 2, 660, false, &s, &st);
    CHECK(r == HIST_ERR_ORDER && s.writes == 0, "записи архива не по возрастанию: ORDER, ничего не записано");
    free(s.buf);
    free(txt);
    free(snap);
}

// ── Обрыв питания на каждом шаге: запись .wip кусками, приём в .new, замена через .bak ───────────────────────────────
#define NFILES 6
typedef struct {
    char  name[24];
    char *data;
    size_t len;
    bool   ex;
} f_t;
typedef struct {
    f_t  f[NFILES];
    int  ops, crash_at;
    bool crashed;
} store_t;

static f_t *fnd(store_t *s, const char *p)
{
    for (int i = 0; i < NFILES; i++) {
        if (s->f[i].ex && strcmp(s->f[i].name, p) == 0) return &s->f[i];
    }
    return NULL;
}

static f_t *fnew(store_t *s, const char *p)
{
    f_t *e = fnd(s, p);
    for (int i = 0; i < NFILES && !e; i++) {
        if (!s->f[i].ex) e = &s->f[i];
    }
    if (e && !e->ex) {
        snprintf(e->name, sizeof(e->name), "%s", p);
        e->data = calloc(1, 1);
        e->len = 0;
        e->ex = true;
    }
    return e;
}

static bool mut_ok(store_t *s)
{
    if (s->crashed) return false;
    if (s->crash_at >= 0 && s->ops >= s->crash_at) {
        s->crashed = true;
        return false;
    }
    s->ops++;
    return true;
}

static bool p_exists(void *c, const char *p) { return fnd(c, p) != NULL; }

static bool p_rename(void *c, const char *from, const char *to)
{
    store_t *s = c;
    if (!mut_ok(s)) return false;
    f_t *e = fnd(s, from);
    if (!e || fnd(s, to)) return false;
    snprintf(e->name, sizeof(e->name), "%s", to);
    return true;
}

static bool p_remove(void *c, const char *p)
{
    store_t *s = c;
    if (!mut_ok(s)) return false;
    f_t *e = fnd(s, p);
    if (e) {
        free(e->data);
        e->data = NULL;
        e->ex = false;
    }
    return true;
}

static long p_rows(void *c, const char *p)
{
    f_t *e = fnd(c, p);
    if (!e || e->len < 5 || memcmp(e->data, "time,", 5) != 0) return -1;
    long nl = 0;
    for (size_t i = 0; i < e->len; i++) {
        if (e->data[i] == '\n') nl++;
    }
    return nl > 0 ? nl - 1 : 0;
}

static const hist_ops_t POPS = { p_exists, p_rename, p_remove, p_rows };
static const hist_names_t PN = { "radon.csv", "mrg_main.wip", "mrg_main.new", "mrg_main.bak", "mrg_main.csv" };

typedef struct {
    store_t *s;
    size_t   written;
} pf_t;

static bool pf_write(void *c, const char *d, size_t n)
{
    pf_t *p = c;
    if (!mut_ok(p->s)) return false;
    f_t *w = fnew(p->s, PN.wip);
    w->data = realloc(w->data, w->len + n + 1);
    memcpy(w->data + w->len, d, n);
    w->len += n;
    w->data[w->len] = 0;
    p->written += n;
    return true;
}

static bool pf_finish(void *c, uint64_t bytes)
{
    pf_t *p = c;
    f_t *w = fnd(p->s, PN.wip);
    if (!w || w->len != bytes) return false;
    return p_rename(p->s, PN.wip, PN.neu);
}

static void pf_abort(void *c)
{
    pf_t *p = c;
    p_remove(p->s, PN.wip);
}

static bool pf_replace(void *c)
{
    pf_t *p = c;
    return hist_swap(&POPS, p->s, PN.dst, PN.neu, PN.bak);
}

static void store_free(store_t *s)
{
    for (int i = 0; i < NFILES; i++) free(s->f[i].data);
    memset(s, 0, sizeof(*s));
}

static void t_power_loss(void)
{
    static radon_arch_row_t arch[NA], h[NA * 2 + 16], nw[NA];
    int64_t outside[8];
    int no = 0;
    arch_rows(arch, NA);
    size_t hn = hist_before(h, 300, false, outside, &no);
    size_t len = 0;
    char *orig = text_of(h, hn, &len);
    sink_t ref;
    sink_init(&ref);
    hist_stat_t st;
    memcpy(nw, arch, sizeof(arch));
    run_rep(orig, len, nw, NA, 660, false, &ref, &st);
    char *want = dup_buf(ref.buf, ref.len);
    size_t wlen = ref.len;
    free(ref.buf);
    int points = 0, bad = 0, unfinished = 0;
    for (int k = 0; k < 400; k++) {
        store_t s;
        memset(&s, 0, sizeof(s));
        s.crash_at = k;
        f_t *d = fnew(&s, PN.dst);
        d->data = realloc(d->data, len + 1);
        memcpy(d->data, orig, len + 1);
        d->len = len;
        pf_t pf = { &s, 0 };
        const hist_fs_t fs = { pf_write, pf_finish, pf_abort, pf_replace, NULL };
        const hist_replace_t rp = { 660, false };
        const hist_recon_t rc = { .rep = &rp };
        memcpy(nw, arch, sizeof(arch));
        uint32_t cap = hist_count_lines(orig, len);
        hist_line_t *idx = malloc((size_t)cap * sizeof(*idx));
        int r = hist_merge_commit_ex(orig, len, idx, cap, nw, NA, &rc, &fs, &pf, &st);
        free(idx);
        if (!s.crashed) {
            store_free(&s);
            unfinished = 1;
            (void)r;
            break;
        }
        points++;
        s.crashed = false;
        s.crash_at = -1;
        int rr = hist_recover(&POPS, &s, &PN);
        f_t *e = fnd(&s, PN.dst);
        bool intact = e && ((e->len == len && memcmp(e->data, orig, len) == 0) || (e->len == wlen && memcmp(e->data, want, wlen) == 0));
        int cnt = 0;
        for (int i = 0; i < NFILES; i++) {
            if (s.f[i].ex) cnt++;
        }
        if (rr != 0 || !intact || cnt != 1) {
            bad++;
            printf("   обрыв на шаге %d: recover=%d, файл цел=%d, файлов %d\n", k, rr, (int)intact, cnt);
        }
        store_free(&s);
    }
    CHECK(unfinished == 1 && points >= 6, "обрыв питания перебран на каждом изменяющем шаге (запись кусками, приём, три шага замены): точек больше шести, дальше замена доходит до конца");
    CHECK(bad == 0, "обрыв питания на КАЖДОМ шаге замены участка: после восстановления файл — исходный или результат целиком, лишних файлов нет");
    free(orig);
    free(want);
}

// ── Условия безопасности ───────────────────────────────────────────────────────────────────────────────────────────────
static void mk_pts(radex_arch_pt_t *p, int n)
{
    for (int i = 0; i < n; i++) {
        p[i].t = (uint32_t)(T0 + (int64_t)(n - 1 - i) * CYC);
        p[i].oa = 50.0f + (float)i;
        p[i].avg = 51.0f;
        p[i].t10 = 215;
        p[i].rh = 55;
        p[i].skip = 0;
    }
}

static void t_safety(void)
{
    static radex_arch_pt_t p[20];
    radex_arch_info_t info;
    memset(&info, 0, sizeof(info));
    info.chain_ok = true;
    info.total = info.read = 20;
    mk_pts(p, 20);
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_OK, "условия: весь архив, цепочка полная, дыр нет — можно");
    info.chain_ok = false;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_ERR_CHAIN, "условия: список сессий неполный — отказ CHAIN");
    info.chain_ok = true;
    info.total = 25;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_ERR_PARTIAL, "условия: прочитано меньше, чем в приборе (max) — отказ PARTIAL");
    info.total = 20;
    p[9].skip = 3;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_ERR_HOLE, "условия: негодная запись МЕЖДУ годными (дыра) — отказ HOLE");
    p[9].skip = 1;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_OK, "условия: повтор внутри архива (skip 1) дырой не считается");
    p[9].skip = 0;
    p[0].skip = 3;
    p[1].skip = 3;
    p[19].skip = 3;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_OK, "условия: негодные ТОЛЬКО с краёв (старая сессия с неверными часами, новейшая) — можно, границы по годным");
    for (int i = 0; i < 20; i++) p[i].skip = 3;
    CHECK(radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_ERR_EMPTY, "условия: ни одной годной записи — отказ EMPTY");
    mk_pts(p, 20);
    p[5].t = 5;   // время вне допустимого: mark ставит 3, а проверка ловит дыру
    radex_arch_mark_t mk;
    radex_arch_mark(p, 20, 0, T0 + 100000, NULL, NULL, 0, RADEX_ARCH_DEDUP_WINDOW_S, 0, &mk);
    CHECK(p[5].skip == 3 && mk.bad_time == 1 && radex_arch_replace_check(p, 20, &info, info.total) == RADEX_ARCH_ERR_HOLE,
          "условия: mark без строк истории помечает негодную запись 3, дыра внутри границ отклоняется");
}

// ── 65 536 записей ─────────────────────────────────────────────────────────────────────────────────────────────────────
static void t_big(void)
{
    enum { NB = 65536 };
    radon_arch_row_t *arch = malloc(sizeof(*arch) * NB);
    radon_arch_row_t *h = malloc(sizeof(*h) * (NB + NB / 2 + 8));
    radon_arch_row_t *nw = malloc(sizeof(*nw) * NB);
    size_t hn = 0;
    for (int k = 0; k < NB; k++) {
        arch[k].ts = T0 + (int64_t)k * CYC;
        arch[k].radon = oa_of(k);
        arch[k].radon_avg = oa_of(k) + 3.0f;
        arch[k].temp = 21.5f;
        arch[k].hum = 55.0f;
        if (k % 2 == 0) {   // живая точка каждого второго цикла с фазой 250 с
            h[hn].ts = arch[k].ts + 250;
            h[hn].radon = oa_of(k);
            h[hn].radon_avg = 60.0f;
            h[hn].temp = 21.0f;
            h[hn].hum = 54.0f;
            hn++;
        }
    }
    size_t len = 0;
    char *txt = text_of(h, hn, &len);
    memcpy(nw, arch, sizeof(*arch) * NB);
    sink_t s;
    sink_init(&s);
    hist_stat_t st;
    int r = run_rep(txt, len, nw, NB, 660, false, &s, &st);
    static int64_t got[NB + 16];
    size_t n = s.buf ? ts_of(s.buf, s.len, got, NB + 16) : 0;
    bool ok = r == HIST_OK && n == (size_t)NB && st.new_rows == NB && st.dropped >= (uint32_t)(NB / 2 - 1);
    for (size_t i = 0; ok && i < n; i++) {
        if (got[i] != arch[i].ts) ok = false;
    }
    CHECK(ok, "65 536 записей архива и 32 768 живых строк: история — ровно 65 536 строк архива, по возрастанию, живые убраны");
    free(txt);
    free(s.buf);
    free(arch);
    free(h);
    free(nw);
}

// ── Боевое состояние платы (резервная копия до ремонта r4; только чтение; если файлов нет — пропуск) ─────────────────────
static char *slurp(const char *p, size_t *len)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    *len = got;
    return b;
}

// Архив, восстановленный по состоянию: сетка с периодом 600 с от начала участка «пар» (первая строка, за которой следует строка ближе
// 500 с) до последней строки истории. Настоящего архива у теста нет — проверяется операция над реальным состоянием.
static void battle_case(const char *name, const char *txt, size_t len, int64_t lo_hint)
{
    static int64_t old_ts[4000];
    size_t on = ts_of(txt, len, old_ts, 4000);
    int64_t lo = lo_hint, hi = old_ts[on - 1];
    if (lo <= 0) {
        for (size_t i = 0; i + 1 < on; i++) {
            if (old_ts[i + 1] - old_ts[i] < 500) {
                lo = old_ts[i];
                break;
            }
        }
    }
    int na = (int)((hi - lo) / 600) + 1;
    radon_arch_row_t *arch = malloc(sizeof(*arch) * (size_t)na);
    radon_arch_row_t *nw = malloc(sizeof(*nw) * (size_t)na);
    for (int k = 0; k < na; k++) {
        arch[k].ts = lo + (int64_t)k * 600;
        arch[k].radon = 50.0f + (float)(k % 37) + (float)(k % 4) * 0.25f;
        arch[k].radon_avg = arch[k].radon + 3.0f;
        arch[k].temp = 21.5f;
        arch[k].hum = 55.0f;
    }
    int64_t last = arch[na - 1].ts;
    memcpy(nw, arch, sizeof(*arch) * (size_t)na);
    sink_t s;
    sink_init(&s);
    hist_stat_t st;
    int r = run_rep(txt, len, nw, (uint32_t)na, 660, false, &s, &st);
    static int64_t got[4000];
    size_t gn = s.buf ? ts_of(s.buf, s.len, got, 4000) : 0;
    static int64_t oo[4000], go[4000];
    size_t before_out = 0, after_out = 0;
    int in = 0;
    bool ord = true, pairs = false, exact = true;
    for (size_t i = 0; i < on; i++) {
        if (old_ts[i] < lo || old_ts[i] > last + 660) oo[before_out++] = old_ts[i];
    }
    for (size_t i = 0; i < gn; i++) {
        if (i > 0 && got[i] < got[i - 1]) ord = false;
        if (got[i] >= lo && got[i] <= last) {
            if (in < na && got[i] == arch[in].ts) in++;
            else exact = false;
        } else {
            go[after_out++] = got[i];
        }
        if (i > 0 && got[i] - got[i - 1] < 590 && got[i] >= lo && got[i - 1] >= lo && got[i] <= last && got[i - 1] <= last) pairs = true;
    }
    bool same_out = before_out == after_out;
    for (size_t i = 0; same_out && i < before_out; i++) {
        if (oo[i] != go[i]) same_out = false;
    }
    char msg[260];
    snprintf(msg, sizeof(msg), "боевой вход (%s): границы %lld..%lld, было строк %zu, стало %zu; в границах ровно %d записей архива, порядок, пар нет", name,
             (long long)lo, (long long)last, on, gn, na);
    CHECK(r == HIST_OK && ord && !pairs && exact && in == na, msg);
    snprintf(msg, sizeof(msg), "боевой вход (%s): вне границ (левее начала и правее хвоста 660 с) все строки на месте и ничего лишнего (было %zu, стало %zu)", name, before_out, after_out);
    CHECK(same_out, msg);
    char *out2 = dup_buf(s.buf ? s.buf : "", s.len);
    size_t l2 = s.len;
    memcpy(nw, arch, sizeof(*arch) * (size_t)na);
    sink_t s2;
    sink_init(&s2);
    hist_stat_t st2;
    r = run_rep(out2, l2, nw, (uint32_t)na, 660, false, &s2, &st2);
    snprintf(msg, sizeof(msg), "боевой вход (%s): повторная замена ничего не меняет и файл не переписывает", name);
    CHECK(r == HIST_OK && st2.unchanged == 1 && s2.writes == 0, msg);
    free(out2);
    free(s2.buf);
    free(s.buf);
    free(arch);
    free(nw);
}

static void t_battle(void)
{
    /* пустая RADEX_BACKUPS = «не задана», как ${RADEX_BACKUPS:-/backups} в mutate.sh */
    const char *dir = getenv("RADEX_BACKUPS");
    if (dir && !*dir) dir = NULL;
    char p1[400], p2[400];
    snprintf(p1, sizeof(p1), "%s/radex_history_before_r4_20260919.csv", dir ? dir : "/backups");
    snprintf(p2, sizeof(p2), "%s/radex_test1789577734_before_r4_20260919.json", dir ? dir : "/backups");
    size_t l1 = 0, l2 = 0;
    char *h = slurp(p1, &l1);
    char *j = slurp(p2, &l2);
    if (!h || !j) {
        printf("SKIP: боевой вход (резервные копии платы) не смонтирован: %s\n", p1);
        free(h);
        free(j);
        return;
    }
    battle_case("история до ремонта r4", h, l1, 0);
    // файл замера из JSON выгрузки точек ({"t":..,"r":..,"c":..,"h":..,"w":..}) -> строки CSV
    char *csv = malloc(l2 + 4096);
    size_t cl = (size_t)snprintf(csv, l2 + 4096, "%s", RADON_CSV_HEADER_TXT);
    const char *q = j;
    while ((q = strstr(q, "{\"t\":")) != NULL) {
        long long t = 0;
        double rr = 0;
        char cs[24], hs[24];
        cs[0] = hs[0] = 0;
        const char *pr = strstr(q, "\"r\":");
        const char *pc = strstr(q, "\"c\":");
        const char *ph = strstr(q, "\"h\":");
        if (!pr || !pc || !ph) break;
        t = strtoll(q + 5, NULL, 10);
        rr = strtod(pr + 4, NULL);
        snprintf(cs, sizeof(cs), "%s", strncmp(pc + 4, "null", 4) == 0 ? "nan" : "21.0");
        snprintf(hs, sizeof(hs), "%s", strncmp(ph + 4, "null", 4) == 0 ? "nan" : "50");
        cl += (size_t)snprintf(csv + cl, l2 + 4096 - cl, "%lld,%.2f,%.2f,%s,%s,1\n", t, rr, rr, cs, hs);
        q += 5;
    }
    battle_case("файл замера до ремонта r4", csv, cl, 0);
    free(csv);
    free(h);
    free(j);
}

// замена участка с хвостом tl (как radex_archive_job.c: строки архива с часами прибора, tsrc a)
static int run_rep_tail(const char *txt, size_t len, radon_arch_row_t *nw, uint32_t nn, bool dry, sink_t *s, hist_stat_t *st,
                        const hist_tail_t *tl)
{
    uint32_t cap = hist_count_lines(txt, len);
    hist_line_t *idx = malloc((size_t)cap * sizeof *idx);
    const hist_replace_t rp = { 660, dry };
    const hist_recon_t rc = { .rep = &rp };
    int r = hist_merge_commit_tail(txt, len, idx, cap, nw, nn, &rc, dry ? NULL : &OPS, s, st, tl);
    free(idx);
    return r;
}

static void t_tail_same(void)
{
    static radon_arch_row_t arch[NA], nw[NA];
    arch_rows(arch, NA);
    const hist_tail_t now = { true, 31, "a" };     // поправка часов нового набора

    /* /* (1) Формат v3 (rc5–rc7): шесть колонок   */
    size_t l6 = 0;
    char *t6 = text_of(arch, NA, &l6);
    bool ok6 = true;
    for (int d = 0; d < 2; d++) {
        bool dry = d == 0;
        memcpy(nw, arch, sizeof(arch));
        sink_t s6;
        sink_init(&s6);
        hist_stat_t st6;
        memset(&st6, 0, sizeof(st6));
        int r = run_rep_tail(t6, l6, nw, NA, dry, &s6, &st6, &now);
        ok6 = ok6 && r == HIST_OK && st6.dropped == 0 && st6.new_rows == 0 && st6.skipped == NA
              && st6.unchanged == 1 && s6.replaces == 0 && s6.writes == 0;
        free(s6.buf);
    }
    CHECK(ok6, "замена rc9 (P3-3): строки rc5–rc7 (шесть колонок) тем же набором с хвостом — 0 убрано, 0 добавлено, файл не переписан (и в подсчёте)");

    /* /* (2) Формат v3: восемь колонок, хвост a с поправкой часов   */
    const hist_tail_t old = { true, 29, "a" };
    size_t cap8 = 64 + (size_t)NA * 96;
    char *t8 = malloc(cap8);
    size_t l8 = strlen(RADON_CSV_HEADER_TXT);
    memcpy(t8, RADON_CSV_HEADER_TXT, l8);
    for (int k = 0; k < NA; k++) {
        int n8 = hist_row_fmt(t8 + l8, cap8 - l8, &arch[k], 1u, &old);
        l8 += (size_t)n8;
    }
    bool ok8 = true;
    for (int d = 0; d < 2; d++) {
        bool dry = d == 0;
        memcpy(nw, arch, sizeof(arch));
        sink_t s8;
        sink_init(&s8);
        hist_stat_t st8;
        memset(&st8, 0, sizeof(st8));
        int r = run_rep_tail(t8, l8, nw, NA, dry, &s8, &st8, &now);
        ok8 = ok8 && r == HIST_OK && st8.dropped == 0 && st8.new_rows == 0 && st8.skipped == NA
              && st8.unchanged == 1 && s8.replaces == 0 && s8.writes == 0;
        free(s8.buf);
    }
    CHECK(ok8, "замена rc9 (P3-3): строки rc8 (хвост a, другой dev_time) тем же набором — 0 убрано, 0 добавлено, файл не переписан (и в подсчёте)");

    /* (3) контроль: значение одной записи изменилось — эта строка убирается и добавляется заново */
    memcpy(nw, arch, sizeof(arch));
    nw[7].radon += 1.0f;
    sink_t sc;
    sink_init(&sc);
    hist_stat_t stc;
    memset(&stc, 0, sizeof(stc));
    int r3 = run_rep_tail(t8, l8, nw, NA, true, &sc, &stc, &now);
    CHECK(r3 == HIST_OK && stc.dropped == 1 && stc.new_rows == 1 && stc.skipped == NA - 1,
          "замена rc9 (P3-3): другое значение данных — строка заменяется (сравнение не пропускает всё подряд)");
    free(sc.buf);
    free(t6);
    free(t8);
}
int main(void)
{
    t_sweep(false);
    t_sweep(true);
    t_idempotent_dry();
    t_tail_same();
    t_failures();
    t_power_loss();
    t_safety();
    t_big();
    t_battle();
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
