// (r3): слияние истории по времени и сверка файла замера (см. hist_merge.h).
#include "hist_merge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>// -opt1 (C3): hist_tail_read

void hist_an_init(hist_an_t *a)
{
    memset(a, 0, sizeof(*a));
    a->sorted = true;
}

void hist_an_feed(hist_an_t *a, bool valid, int64_t ts)
{
    a->lines++;
    if (!valid) return;
    if (a->prev != 0 && ts < a->prev && a->sorted) {
        a->sorted = false;
        a->first_inv = a->lines;
    }
    a->prev = ts;
    if (ts > a->max_ts) a->max_ts = ts;
}

bool hist_line_ts(const char *p, size_t n, int64_t *ts)
{
    size_t i = 0;
    bool neg = false;
    int64_t v = 0;
    if (i < n && p[i] == '-') {
        neg = true;
        i++;
    }
    size_t d0 = i;
    while (i < n && p[i] >= '0' && p[i] <= '9') {
        if (i - d0 >= 18) return false;
        v = v * 10 + (p[i] - '0');
        i++;
    }
    if (i == d0 || i >= n || p[i] != ',') return false;
    *ts = neg ? -v : v;
    return true;
}

uint32_t hist_count_lines(const char *txt, size_t len)
{
    uint32_t n = 1;
    for (size_t i = 0; i < len; i++) {
        if (txt[i] == '\n') n++;
    }
    return n;
}

void hist_analyze(const char *txt, size_t len, hist_an_t *out)
{
    hist_an_init(out);
    size_t pos = 0;
    bool header = true;
    while (pos < len) {
        size_t e = pos;
        while (e < len && txt[e] != '\n') e++;
        size_t l = e - pos;
        if (header) {
            header = false;
        } else if (l > 0) {
            int64_t ts = 0;
            bool ok = hist_line_ts(txt + pos, l, &ts) && ts > 0;
            hist_an_feed(out, ok, ts);
        }
        pos = e + 1;
    }
}

size_t hist_tail_cut(const char *buf, size_t n)
{
    if (n == 0 || buf[n - 1] == '\n') return n;
    for (size_t i = n; i > 0; i--) {
        if (buf[i - 1] == '\n') return i;
    }
    return (size_t)-1;
}

typedef struct {
    const hist_fs_t *fs;
    void *ctx;
    char ob[512];
    size_t on;
    uint64_t bytes;
    bool err;
} emit_t;

static bool emit_flush(emit_t *e)
{
    if (e->on == 0) return true;
    bool ok = e->fs->write(e->ctx, e->ob, e->on);
    e->on = 0;
    if (!ok) e->err = true;
    return ok;
}

static bool emit(emit_t *e, const char *d, size_t n)
{
    if (e->err) return false;
    if (n > sizeof(e->ob)) {
        if (!emit_flush(e)) return false;
        if (!e->fs->write(e->ctx, d, n)) {
            e->err = true;
            return false;
        }
        e->bytes += n;
        return true;
    }
    if (e->on + n > sizeof(e->ob) && !emit_flush(e)) return false;
    memcpy(e->ob + e->on, d, n);
    e->on += n;
    e->bytes += n;
    return true;
}

static int cmp_line(const void *a, const void *b)
{
    const hist_line_t *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->off < y->off ? -1 : (x->off > y->off ? 1 : 0);
}

bool hist_line_smooth(const char *p, size_t n)
{
    size_t i = 0;
    while (i < n && p[i] != ',') i++;
    if (i >= n) return false;
    size_t a0 = ++i;
    while (i < n && p[i] != ',') i++;
    if (i >= n) return false;
    size_t a1 = i;
    size_t b0 = ++i;
    while (i < n && p[i] != ',') i++;
    size_t b1 = i;
    if (a1 == a0 || (a1 - a0) != (b1 - b0)) return false;
    char c = p[a0];
    if (!((c >= '0' && c <= '9') || c == '-')) return false;
    return memcmp(p + a0, p + b0, a1 - a0) == 0;
}

// Первый индекс с ключом >= x в отсортированном по ключу индексе.
static uint32_t idx_lower(const hist_line_t *idx, uint32_t n, int64_t x)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (idx[mid].key < x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void drop_line(hist_line_t *l, hist_stat_t *st)
{
    if (!(l->fl & HIST_FL_DROP)) {
        l->fl |= HIST_FL_DROP;
        st->dropped++;
    }
}

// Значение radon строки файла (вторая колонка). false — нет колонки или не число.
bool hist_line_radon(const char *p, size_t n, float *v)
{
    size_t i = 0;
    while (i < n && p[i] != ',') i++;
    if (i >= n) return false;
    size_t a = ++i;
    while (i < n && p[i] != ',') i++;
    size_t l = i - a;
    if (l == 0 || l >= 24) return false;
    char b[24];
    memcpy(b, p + a, l);
    b[l] = 0;
    char *end = NULL;
    double d = strtod(b, &end);
    if (end == b || *end != 0 || d != d) return false;
    *v = (float)d;
    return true;
}

static bool val_eq(float a, float b)
{
    float d = a - b;
    return d <= HIST_VAL_TOL && d >= -HIST_VAL_TOL;
}

int hist_tail_read(const char *path, char *buf, size_t cap, size_t *got, long *size)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return 0;
    size_t want = (size_t)st.st_size < cap ? (size_t)st.st_size : cap;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    bool ok = fseek(f, -(long)want, SEEK_END) == 0 && fread(buf, 1, want, f) == want;
    fclose(f);
    if (!ok) return -1;
    *got = want;
    *size = (long)st.st_size;
    return 1;
}

// Последняя строка данных в «хвосте» файла (buf — последние n байт; from_start — buf начинается с начала файла): метка и значение
// radon. Оборванная последняя строка (нет перевода строки) не считается; заголовок — тоже; строка, начало которой обрезано окном, — тоже.
// false — целой строки данных с меткой нет.
bool hist_tail_last(const char *buf, size_t n, bool from_start, int64_t *ts, float *v)
{
    size_t e = n;
    while (e > 0 && buf[e - 1] != '\n') e--;
    if (e == 0) return false;
    size_t end = e - 1;
    size_t s = end;
    while (s > 0 && buf[s - 1] != '\n') s--;
    size_t l = end - s;
    if (l == 0 || (s == 0 && !from_start)) return false;
    if (l >= 5 && memcmp(buf + s, "time,", 5) == 0) return false;
    return hist_line_ts(buf + s, l, ts) && hist_line_radon(buf + s, l, v);
}

// Живая точка (ts, v) — повтор той же записи цикла, которая уже лежит в истории последней строкой (last_ts, last_v): записи
// архива и журнала привязаны к концу цикла, живая точка — ко времени опроса, то есть позже на 0..период опроса; после загрузки
// архива плата опрашивает прибор в свой срок, видит то же значение и без этой проверки писала бы рядом вторую строку того же
// цикла (устойчивая пара). Следующий цикл даёт метку не раньше чем через цикл прибора (не короче 600 с) после конца предыдущего,
// поэтому «то же значение не позже HIST_LIVE_DUP_S после последней строки» — повтор, а законное совпадение значения двух циклов
// подряд (метка позже) — нет.
bool hist_live_dup(int64_t last_ts, float last_v, int64_t ts, float v)
{
    if (ts < last_ts || ts - last_ts > HIST_LIVE_DUP_S) return false;
    float d = last_v - v;
    return d <= HIST_VAL_TOL && d >= -HIST_VAL_TOL;
}

// Сверка (режим файла замера). Обход — от НОВЫХ записей к старым, как в radex_arch_mark (одно правило пометки «занята» и один
// исход при равных значениях подряд; проверено сравнением обоих путей). 1) Сглаженная строка файла, рядом с которой (не дальше
// pair_s) есть несглаженная строка файла, убирается: из пары остаётся сырая. 2) Новая строка не добавляется, если в файле есть
// строка того же цикла:
//   а) в пределах ±window_s, кроме строки, чьё значение равно значению СОСЕДНЕЙ новой строки и не равно значению этой
//      (такая строка принадлежит соседнему циклу); строка с тем же значением помечается занятой;
//   б) иначе — не занятая строка с тем же значением (допуск на округление) в (t+window_s, t+lag_s]: живая точка привязана к
//      времени опроса и опаздывает относительно конца цикла на фазу 0..период опроса. Занятая строка второй записи не достаётся.
// Сглаженные строки файла не дальше pair_s от новой убираются — новая строка их заменяет (или файл уже содержит сырую
// версию). Строки без разбираемой метки (нет HIST_FL_VALID) в сверке не участвуют. Пропущенная новая строка помечается
// меткой INT64_MIN и в конце убирается из nw (порядок остальных сохраняется).
static void recon_plan(const char *txt, hist_line_t *idx, uint32_t n, radon_arch_row_t *nw, uint32_t *nn,
                       const hist_recon_t *rc, hist_stat_t *st)
{
    for (uint32_t i = 0; i < n; i++) {
        if ((idx[i].fl & (HIST_FL_VALID | HIST_FL_SMOOTH)) != (HIST_FL_VALID | HIST_FL_SMOOTH)) continue;
        bool raw_mate = false;
        for (uint32_t k = i; k > 0 && !raw_mate; k--) {
            const hist_line_t *o = &idx[k - 1];
            if (idx[i].key - o->key > rc->pair_s) break;
            if ((o->fl & (HIST_FL_VALID | HIST_FL_SMOOTH | HIST_FL_DROP)) == HIST_FL_VALID) raw_mate = true;
        }
        for (uint32_t k = i + 1; k < n && !raw_mate; k++) {
            const hist_line_t *o = &idx[k];
            if (o->key - idx[i].key > rc->pair_s) break;
            if ((o->fl & (HIST_FL_VALID | HIST_FL_SMOOTH | HIST_FL_DROP)) == HIST_FL_VALID) raw_mate = true;
        }
        if (raw_mate) drop_line(&idx[i], st);
    }
    bool have_last = false;
    int64_t last_ts = 0;
    float prev_v = NAN;
    for (int64_t jj = (int64_t)*nn - 1; jj >= 0; jj--) {
        uint32_t j = (uint32_t)jj;
        int64_t ts = nw[j].ts;
        float v = nw[j].radon;
        float pv = prev_v;
        float nv = j > 0 ? nw[j - 1].radon : NAN;
        prev_v = v;
        if (have_last && last_ts - ts <= rc->window_s) {
            st->skipped++;
            nw[j].ts = INT64_MIN;
            continue;
        }
        uint32_t k0 = idx_lower(idx, n, ts - rc->window_s);
        for (uint32_t k = k0; k < n && idx[k].key <= ts + rc->window_s; k++) {
            hist_line_t *o = &idx[k];
            if ((o->fl & HIST_FL_VALID) == 0 || (o->fl & HIST_FL_DROP)) continue;
            int64_t d = o->key > ts ? o->key - ts : ts - o->key;
            if ((o->fl & HIST_FL_SMOOTH) && d <= rc->pair_s) drop_line(o, st);
        }
        bool dup = false;
        for (uint32_t k = k0; k < n && idx[k].key <= ts + rc->window_s && !dup; k++) {
            hist_line_t *o = &idx[k];
            if ((o->fl & HIST_FL_VALID) == 0 || (o->fl & HIST_FL_DROP)) continue;
            float ov;
            bool have_v = hist_line_radon(txt + o->off, o->len, &ov);
            bool mine = have_v && val_eq(ov, v);
            if (have_v && !mine && (val_eq(ov, pv) || val_eq(ov, nv))) continue;
            if (mine) o->fl |= HIST_FL_USED;
            dup = true;
        }
        if (!dup && rc->lag_s > rc->window_s) {
            for (uint32_t k = idx_lower(idx, n, ts + rc->window_s + 1); k < n && idx[k].key <= ts + rc->lag_s && !dup; k++) {
                hist_line_t *o = &idx[k];
                if ((o->fl & HIST_FL_VALID) == 0 || (o->fl & (HIST_FL_DROP | HIST_FL_USED))) continue;
                float ov;
                if (hist_line_radon(txt + o->off, o->len, &ov) && val_eq(ov, v)) {
                    o->fl |= HIST_FL_USED;
                    dup = true;
                }
            }
        }
        if (dup) {
            st->skipped++;
            nw[j].ts = INT64_MIN;
            continue;
        }
        last_ts = ts;
        have_last = true;
    }
    uint32_t kept = 0;
    for (uint32_t j = 0; j < *nn; j++) {
        if (nw[j].ts != INT64_MIN) nw[kept++] = nw[j];
    }
    *nn = kept;
}

// Замена участка (v1.14.1, режим rc->rep): границы участка — метки первой и последней строки нового набора (nw по возрастанию
// времени — записи архива). Строки файла в этих границах, которых НЕТ в новом наборе (живые точки, сглаженные строки,
// сдвинутые копии), убираются, а записи архива, уже лежащие в файле в точности такой же строкой, остаются на месте и заново не
// пишутся — поэтому повторная замена ничего не меняет. Вне границ строки не трогаются, кроме «хвоста»: строк правее последней
// записи архива не дальше lag_s. Все они относятся к циклам, УЖЕ вошедшим в архив (запись цикла появляется в приборе в его
// конце, а метка живой строки — время опроса, позже конца цикла): цикла, которого нет в архиве, но есть в истории, быть не
// может, поэтому строки хвоста — поздние метки записей архива (или их сдвинутые копии) и убираются. Строки без разбираемой
// метки (нет HIST_FL_VALID) не трогаются никогда.
static void replace_plan(const char *txt, hist_line_t *idx, uint32_t n, radon_arch_row_t *nw, uint32_t *nn,
                         const hist_replace_t *rp, hist_stat_t *st, const hist_tail_t *tl)
{
    if (*nn == 0) return;
    int64_t lo = nw[0].ts;
    int64_t hi = nw[*nn - 1].ts;
    int64_t tail_hi = hi + rp->lag_s;
    uint32_t kept = 0;
    for (uint32_t j = 0; j < *nn; j++) {
        (void)tl;
        // «та же строка» — по шести колонкам данных; хвост dev_time/tsrc не сравнивается (у каждого набора своя поправка часов).
        char b[96];
        int k = hist_row_fmt(b, sizeof(b), &nw[j], 1u, NULL);
        bool same = false;
        if (k > 1 && k < (int)sizeof(b)) {
            size_t m = (size_t)(k - 1);
            for (uint32_t i = idx_lower(idx, n, nw[j].ts); i < n && idx[i].key == nw[j].ts && !same; i++) {
                if ((idx[i].fl & (HIST_FL_VALID | HIST_FL_USED)) == HIST_FL_VALID &&
                    idx[i].len >= m &&
                    memcmp(txt + idx[i].off, b, m) == 0 &&
                    (idx[i].len == m || txt[idx[i].off + m] == ',' || txt[idx[i].off + m] == '\r')) {
                    idx[i].fl |= HIST_FL_USED;
                    same = true;
                }
            }
        }
        if (same) st->skipped++;
        else nw[kept++] = nw[j];
    }
    *nn = kept;
    for (uint32_t i = 0; i < n; i++) {
        hist_line_t *o = &idx[i];
        if ((o->fl & (HIST_FL_VALID | HIST_FL_USED)) != HIST_FL_VALID) continue;
        if (o->key >= lo && o->key <= hi) {
            drop_line(o, st);
            continue;
        }
        if (o->key > hi && o->key <= tail_hi) drop_line(o, st);
    }
}

// колонки dev_time и tsrc (hist_merge.h)
int hist_row_fmt(char *b, size_t n, const radon_arch_row_t *r, unsigned w, const hist_tail_t *tl)
{
    char ts[24];
    if (r->ts < 0 && r->ts > -1000000000LL) snprintf(ts, sizeof(ts), "-%09lld", (long long)-r->ts);
    else snprintf(ts, sizeof(ts), "%lld", (long long)r->ts);
    const char *tag = (tl && tl->tag) ? tl->tag : "";
    if (!tl || (!tl->has_dev && !tag[0])) {
        return snprintf(b, n, "%s,%.2f,%.2f,%.1f,%.0f,%u\n", ts, (double)r->radon, (double)r->radon_avg, (double)r->temp,
                        (double)r->hum, w);
    }
    char dv[24] = "";
    if (tl->has_dev) snprintf(dv, sizeof(dv), "%lld", (long long)(r->ts - tl->skew));
    return snprintf(b, n, "%s,%.2f,%.2f,%.1f,%.0f,%u,%s,%s\n", ts, (double)r->radon, (double)r->radon_avg, (double)r->temp,
                    (double)r->hum, w, dv, tag);
}

// строка всегда целая — с хвостом не помещается в n, шесть колонок; не помещается и так — 0.
// *cut — строка записана без хвоста (первый вид не поместился, второй — да; без хвоста они совпадают).
int hist_row_fmt_fit(char *b, size_t n, const radon_arch_row_t *r, unsigned w, const hist_tail_t *tl, bool *cut)
{
    if (cut) *cut = false;
    int k = hist_row_fmt(b, n, r, w, tl);
    if (k > 0 && (size_t)k < n) return k;
    k = hist_row_fmt(b, n, r, w, NULL);
    if (k > 0 && (size_t)k < n) {
        if (cut) *cut = true;
        return k;
    }
    return 0;
}

// Конец диапазона определяется по позиции ДО чтения куска (как его запомнил вызывающий). См. hist_merge.h.
long hist_copy_neg(FILE *fin, long from, long to, FILE *fout, bool (*neg)(const char *line))
{
    long back = ftell(fin);
    if (back < 0 || from < 0 || to < from || fseek(fin, from, SEEK_SET) != 0) return -1;
    char line[128];
    long n = 0;
    long at = 0;
    while (n >= 0 && (at = ftell(fin)) >= 0 && at < to) {
        if (!fgets(line, sizeof(line), fin)) {
            n = -1;
        } else if (neg(line)) {
            fputs(line, fout);
            n++;
        }
    }
    if (at < 0) n = -1;
    if (fseek(fin, back, SEEK_SET) != 0) n = -1;
    return n;
}
static bool hex8(const char *s)
{
    for (int i = 0; i < 8; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    }
    return true;
}

bool hist_tag_rel(const char *s, size_t n, char *c, uint32_t *boot, int64_t *up)
{
    if (n < 11 || n > 22 || (s[0] != 'p' && s[0] != 'r') || !hex8(s + 1) || s[9] != '+') return false;
    int64_t v = 0;
    for (size_t i = 10; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    uint32_t b = 0;
    for (int i = 1; i <= 8; i++) b = b * 16u + (uint32_t)(s[i] <= '9' ? s[i] - '0' : s[i] - 'a' + 10);
    *c = s[0];
    *boot = b;
    *up = v;
    return true;
}

int hist_tag_rel_fmt(char *b, size_t n, char c, uint32_t boot, int64_t up)
{
    return snprintf(b, n, "%c%08x+%lld", c, (unsigned)boot, (long long)up);
}

bool hist_tag_ok(const char *s, size_t n)
{
    char c;
    uint32_t b;
    int64_t u;
    if (n == 1) return s[0] >= 'a' && s[0] <= 'z';
    return hist_tag_rel(s, n, &c, &b, &u);
}

bool hist_row_tail(const char *line, int64_t *dev, char *tag, size_t tn)
{
    *dev = 0;
    if (tn > 0) tag[0] = 0;
    const char *p = line;
    for (int k = 0; k < 6; k++) {
        p = strchr(p, ',');
        if (!p) return false;
        p++;
    }
    const char *q = p;
    int64_t v = 0;
    bool neg = *q == '-', dig = false;
    if (neg) q++;
    while (*q >= '0' && *q <= '9') {
        if (v > 100000000000LL) return false;
        v = v * 10 + (*q - '0');
        q++;
        dig = true;
    }
    if (*q != ',') return false;
    if (dig) *dev = neg ? -v : v;
    q++;
    size_t m = strcspn(q, "\r\n");
    if (m < tn && hist_tag_ok(q, m)) {
        memcpy(tag, q, m);
        tag[m] = 0;
    }
    return true;
}

void hist_tag_import(char *tag, int64_t ts)
{
    char c;
    uint32_t b;
    int64_t u;
    if (hist_tag_rel(tag, strlen(tag), &c, &b, &u)) strcpy(tag, ts > 0 ? "r" : "");
}
int hist_merge_commit(const char *txt, size_t len, hist_line_t *idx, uint32_t idx_cap,
                      const radon_arch_row_t *nw, uint32_t nn, const hist_fs_t *fs, void *ctx, hist_stat_t *st)
{
    return hist_merge_commit_ex(txt, len, idx, idx_cap, (radon_arch_row_t *)nw, nn, NULL, fs, ctx, st);
}

int hist_merge_commit_ex(const char *txt, size_t len, hist_line_t *idx, uint32_t idx_cap,
                         radon_arch_row_t *nw, uint32_t nn, const hist_recon_t *rc, const hist_fs_t *fs, void *ctx,
                         hist_stat_t *st)
{
    return hist_merge_commit_tail(txt, len, idx, idx_cap, nw, nn, rc, fs, ctx, st, NULL);
}

int hist_merge_commit_tail(const char *txt, size_t len, hist_line_t *idx, uint32_t idx_cap,
                           radon_arch_row_t *nw, uint32_t nn, const hist_recon_t *rc, const hist_fs_t *fs, void *ctx,
                           hist_stat_t *st, const hist_tail_t *tl)
{
    memset(st, 0, sizeof(*st));
    for (uint32_t j = 1; j < nn; j++) {
        if (nw[j].ts < nw[j - 1].ts) return HIST_ERR_ORDER;
    }
    // 1. индекс строк данных
    uint32_t n = 0;
    size_t pos = 0, hdr_off = 0, hdr_len = 0;
    bool header = true, have_hdr = false;
    int64_t prev_key = INT64_MIN;
    hist_an_t an;
    hist_an_init(&an);
    // Оборванная последняя строка (нет перевода строки: ошибка записи, обрыв питания) в результат НЕ попадает — иначе слияние
    // узаконило бы обрывок вроде «1789500600,4» как строку с радоном 4.
    size_t elen = len;
    if (len > 0 && txt[len - 1] != '\n') {
        st->torn = 1;
        while (elen > 0 && txt[elen - 1] != '\n') elen--;
    }
    while (pos < elen) {
        size_t e = pos;
        while (e < len && txt[e] != '\n') e++;
        size_t l = e - pos;
        if (header) {
            header = false;
            have_hdr = true;
            hdr_off = pos;
            hdr_len = l;
        } else if (l > 0) {
            if (n >= idx_cap) return HIST_ERR_MEM;
            int64_t ts = 0;
            bool ok = hist_line_ts(txt + pos, l, &ts) && ts > 0;
            if (ok) prev_key = ts;
            hist_an_feed(&an, ok, ts);
            idx[n].off = (uint32_t)pos;
            idx[n].len = (uint32_t)l;
            idx[n].fl = (ok ? HIST_FL_VALID : 0u) | (ok && hist_line_smooth(txt + pos, l) ? HIST_FL_SMOOTH : 0u);
            idx[n].key = prev_key;
            n++;
        }
        pos = e + 1;
    }
    qsort(idx, n, sizeof(*idx), cmp_line);
    if (rc) {
        if (rc->rep) replace_plan(txt, idx, n, nw, &nn, rc->rep, st, tl);
        else recon_plan(txt, idx, n, nw, &nn, rc, st);
        bool nothing = an.sorted && st->dropped == 0 && nn == 0 && !st->torn;
        if (rc->rep && rc->rep->dry) {   // подсчёт без записи: что будет убрано и добавлено
            st->new_rows = nn;
            st->old_rows = n - st->dropped;
            st->unchanged = nothing ? 1u : 0u;
            return HIST_OK;
        }
        if (nothing) {
            st->unchanged = 1;
            return HIST_OK;
        }
    }
    // 2. запись нового файла
    emit_t em;
    memset(&em, 0, sizeof(em));
    em.fs = fs;
    em.ctx = ctx;
    if (have_hdr) {
        emit(&em, txt + hdr_off, hdr_len);
        emit(&em, "\n", 1);
    } else {
        emit(&em, RADON_CSV_HEADER_TXT, sizeof(RADON_CSV_HEADER_TXT) - 1);
    }
    uint32_t i = 0, j = 0, cnt = 0;
    while ((i < n || j < nn) && !em.err) {
        if ((cnt++ & 255u) == 0 && fs->cancel && fs->cancel(ctx)) {
            fs->abort(ctx);
            return HIST_ERR_CANCEL;
        }
        bool take_old = (j >= nn) || (i < n && idx[i].key <= nw[j].ts);
        if (take_old && (idx[i].fl & HIST_FL_DROP)) {
            i++;
            continue;
        }
        if (take_old) {
            emit(&em, txt + idx[i].off, idx[i].len);
            emit(&em, "\n", 1);
            i++;
            st->old_rows++;
        } else {
            char b[96];
            int k = hist_row_fmt(b, sizeof(b), &nw[j], 1u, tl);   // с колонками dev_time и tsrc, если tl задан
            if (k <= 0 || k >= (int)sizeof(b)) {
                em.err = true;
                break;
            }
            emit(&em, b, (size_t)k);
            j++;
            st->new_rows++;
        }
    }
    if (!em.err) emit_flush(&em);
    st->bytes = em.bytes;
    if (em.err) {
        fs->abort(ctx);
        return HIST_ERR_WRITE;
    }
    // 3. проверка нового файла и только потом замена
    if (!fs->finish(ctx, em.bytes)) {
        fs->abort(ctx);
        return HIST_ERR_FINISH;
    }
    if (!fs->replace(ctx)) return HIST_ERR_REPLACE;
    return HIST_OK;
}
