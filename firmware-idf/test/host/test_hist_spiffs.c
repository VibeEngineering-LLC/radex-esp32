/* test/host/test_hist_spiffs.c
    *
    Моделирует spiffs_object_modify (шаги a–e на каждую затронутую data-page,
    шаги f–i для index-page) и ветвления esp_spiffs_check (IDF v6.1,
    spiffs_nucleus.c:1471-1665; spiffs_check.c). Проверяет, что при обрыве
    питания на любом шаге либо файл восстанавливается байт в байт, либо
    теряется (окно g — две годные страницы индекса).
    *
    Usage: test_hist_spiffs; exit code = число провалов.
     */

#define _GNU_SOURCE

#include "hist_rebase.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

/* ---------- harness ---------- */

static int fails = 0;

#define CHECK(cond, msg) \
    do { if (!(cond)) { printf("FAIL: %s (line %d)\n", (msg), __LINE__); fails++; } \
         else { printf("ok: %s\n", (msg)); } } while (0)

/* ---------- constants ---------- */

#define B1     0x1a2b3c4du
#define OFF1   1796494000LL
#define ROWS   60
#define NEG    40
#define PG     251
#define MAXPG  64
#define MAXPH  512
#define MAXSTEP 20000

static const hist_rb_off_t T1[] = { { B1, OFF1 } };
static hist_rb_patch_t batch[HIST_RB_BATCH];

/* ---------- history file generator ---------- */

static size_t row_rel(char *b, size_t cap, long i, char c)
{
    long long u = 60LL * i + 30;
    char t[24], dev[24] = "";
    if (c == 'p')
        snprintf(t, sizeof(t), "-%09lld", u);
    else
        snprintf(t, sizeof(t), "%lld", OFF1 + u);
    if (i % 2 == 0)
        snprintf(dev, sizeof(dev), "%lld", 1796400000LL + u);
    return (size_t)snprintf(b, cap, "%s,%.2f,%.2f,%.1f,%.0f,%u,%s,%c%08x+%lld\n",
                            t,
                            50.0 + (double)((i * 37) % 200) + 0.33,
                            60.0 + (double)((i * 11) % 150) + 0.64,
                            25.4, 14.0, 1u, dev, c, (unsigned)B1, u);
}

static char *history(char c, size_t *len)
{
    size_t cap = 128 + (ROWS + NEG) * 96;
    char *buf = malloc(cap);
    if (!buf) abort();
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos,
                            "time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n");
    for (long i = 0; i < ROWS; i++) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
                                "%lld,%.2f,%.2f,%.1f,%.0f,%u\n",
                                1781000000LL + i * 600,
                                40.0 + (double)((i * 53) % 300) + 0.17,
                                55.0 + (double)((i * 7) % 120) + 0.5,
                                23.1, 41.0, 1u);
    }
    for (long i = 0; i < NEG; i++) {
        pos += row_rel(buf + pos, cap - pos, i, c);
    }
    *len = pos;
    return buf;
}

/* ---------- SPIFFS model ---------- */

typedef struct { bool used, final, lu_del, hdr_del; int pn; char d[PG]; } dpage_t;
typedef struct { bool used, final, lu_del, hdr_del; int map[MAXPG]; } ipage_t;

typedef struct {
    dpage_t ph[MAXPH];
    ipage_t ix[2];
    int cur;
    size_t len;
    bool exists;
    long steps;
    long cut;
    bool dead;
    bool dirty;
    long begins, ends;
    int no_fsck;
    long first_e;
    long first_d;
    bool pick_new;   /* При двух годных страницах индекса брать новую */
} fs_t;

static long s_writes;
static long s_two_page;

static bool step(fs_t *f, char kind)
{
    if (f->dead) return false;
    if (f->cut >= 0 && f->steps >= f->cut) { f->dead = true; return false; }
    f->steps++;
    if (kind == 'd' && f->first_d < 0) f->first_d = f->steps;
    if (kind == 'e' && f->first_e < 0) f->first_e = f->steps;
    return true;
}

static int alloc_ph(fs_t *f)
{
    for (int i = 0; i < MAXPH; i++) {
        if (!f->ph[i].used) return i;
    }
    abort();
}

static void fs_load(fs_t *f, const char *buf, size_t len)
{
    memset(f, 0, sizeof(*f));
    f->cut = -1;
    f->first_d = -1;
    f->first_e = -1;
    f->exists = true;
    f->len = len;
    size_t np = (len + PG - 1) / PG;
    if (np > MAXPG) abort();
    for (size_t k = 0; k < np; k++) {
        f->ph[k].used = true;
        f->ph[k].final = true;
        f->ph[k].pn = (int)k;
        size_t sz = len - k * PG;
        if (sz > PG) sz = PG;
        memcpy(f->ph[k].d, buf + k * PG, sz);
    }
    f->ix[0].used = true;
    f->ix[0].final = true;
    for (size_t k = 0; k < np; k++)
        f->ix[0].map[(int)k] = (int)k;
    f->cur = 0;
}

static int live_index(const fs_t *f)
{
    bool cand[2];
    int nc = 0;
    for (int s = 0; s < 2; s++) {
        cand[s] = f->ix[s].used && f->ix[s].final && !f->ix[s].lu_del && !f->ix[s].hdr_del;
        if (cand[s]) nc++;
    }
    if (nc == 0) return -1;
    if (nc == 2 && f->pick_new) return 1 - f->cur;   /* реальный SPIFFS может найти первой и новую */
    if (cand[f->cur]) return f->cur;
    if (cand[0]) return 0;
    return 1;
}

static int fs_read(const fs_t *f, size_t off, char *out, size_t n)
{
    if (!f->exists) return -1;
    int slot = live_index(f);
    if (slot < 0) return -1;
    if (off + n > f->len) return 0;
    for (size_t p = off; p < off + n; p++) {
        int pn = (int)(p / PG);
        int q = f->ix[slot].map[pn];
        if (f->ph[q].hdr_del || !f->ph[q].used) return 0;
        out[p - off] = f->ph[q].d[p % PG];
    }
    return 1;
}

static bool fs_write(fs_t *f, size_t off, const char *src, size_t n)
{
    if (!f->exists || f->dead) return false;
    int old = live_index(f);   /* индекс ищется по LU: после обрыва на шаге i (старый индекс — LU «удалена») — новый */
    if (old < 0) return false;
    int map[MAXPG];
    memcpy(map, f->ix[old].map, sizeof(map));
    int first_pn = (int)(off / PG);
    int last_pn  = (int)((off + n - 1) / PG);
    if (first_pn != last_pn) s_two_page++;
    for (int pn = first_pn; pn <= last_pn; pn++) {
        int q  = map[pn];
        int nq = alloc_ph(f);
        if (!step(f, 'a')) return false;
        f->ph[nq].used = true; f->ph[nq].final = false; f->ph[nq].pn = pn;
        memset(f->ph[nq].d, 0, PG);
        if (!step(f, 'b')) return false;
        memcpy(f->ph[nq].d, f->ph[q].d, PG);
        size_t ps = (size_t)pn * PG;
        size_t pe = ps + PG;
        size_t ss = off < ps ? ps : off;
        size_t se = (off + n) < pe ? (off + n) : pe;
        if (se > ss)
            memcpy(f->ph[nq].d + (ss - ps), src + (ss - off), se - ss);
        if (!step(f, 'c')) return false;
        f->ph[nq].final = true;
        if (!step(f, 'd')) return false;
        f->ph[q].lu_del = true;
        if (!step(f, 'e')) return false;
        f->ph[q].hdr_del = true;
        map[pn] = nq;
    }
    int ni = 1 - old;
    if (!step(f, 'f')) return false;
    f->ix[ni].used = true; f->ix[ni].final = false;
    f->ix[ni].lu_del = false; f->ix[ni].hdr_del = false;
    memcpy(f->ix[ni].map, map, sizeof(map));
    if (!step(f, 'g')) return false;
    f->ix[ni].final = true;
    if (!step(f, 'h')) return false;
    f->ix[old].lu_del = true;
    if (!step(f, 'i')) return false;
    f->ix[old].hdr_del = true;
    /* cleanup */
    f->ix[old].used = false;
    for (int i = 0; i < MAXPH; i++) {
        if (f->ph[i].used && f->ph[i].hdr_del)
            memset(&f->ph[i], 0, sizeof(dpage_t));
    }
    f->cur = ni;
    return true;
}

static void fs_check(fs_t *f)
{
    if (f->no_fsck || !f->exists) return;
    size_t np = (f->len + PG - 1) / PG;
    /* 1. free non-final data pages */
    for (int i = 0; i < MAXPH; i++) {
        if (f->ph[i].used && !f->ph[i].final)
            memset(&f->ph[i], 0, sizeof(dpage_t));
    }
    /* 2. free non-final index slots */
    for (int s = 0; s < 2; s++) {
        if (f->ix[s].used && !f->ix[s].final)
            f->ix[s].used = false;
    }
    /* 3. handle lu_del && !hdr_del index slots; count live */
    for (int s = 0; s < 2; s++) {
        if (f->ix[s].used && f->ix[s].final && f->ix[s].lu_del && !f->ix[s].hdr_del)
            f->ix[s].used = false;
    }
    int live[2]; int nl = 0;
    for (int s = 0; s < 2; s++) {
        if (f->ix[s].used && f->ix[s].final && !f->ix[s].hdr_del && !f->ix[s].lu_del)
            live[nl++] = s;
    }
    if (nl == 2) {
        f->exists = false;
        for (int i = 0; i < MAXPH; i++) memset(&f->ph[i], 0, sizeof(dpage_t));
        f->ix[0].used = false;
        f->ix[1].used = false;
        return;
    }
    if (nl == 0) { f->exists = false; return; }
    int sl = live[0];
    f->cur = sl;
    /* 4. fix page mapping */
    for (size_t pn = 0; pn < np; pn++) {
        int q = f->ix[sl].map[(int)pn];
        if (f->ph[q].hdr_del || !f->ph[q].used) {
            int found = -1;
            for (int r = 0; r < MAXPH; r++) {
                if (r == q) continue;
                if (f->ph[r].used && f->ph[r].final && !f->ph[r].hdr_del && f->ph[r].pn == (int)pn) {
                    found = r; break;
                }
            }
            if (found >= 0) f->ix[sl].map[(int)pn] = found;
        } else if (f->ph[q].lu_del) {
            f->ph[q].lu_del = false;
        }
    }
    /* 5. free unreferenced data pages */
    bool ref[MAXPH];
    memset(ref, 0, sizeof(ref));
    for (size_t pn = 0; pn < np; pn++) {
        int q = f->ix[sl].map[(int)pn];
        if (q >= 0 && q < MAXPH) ref[q] = true;
    }
    for (int i = 0; i < MAXPH; i++) {
        if (f->ph[i].used && !ref[i])
            memset(&f->ph[i], 0, sizeof(dpage_t));
    }
}

/* Сборка мусора SPIFFS ищет живые страницы по LU (spiffs_gc.c:423 данные, :480 индекс) — страница
    «LU удалена, заголовок цел» не переносится и стирается вместе с блоком; индекс на неё не правится. Новая страница той же
    правки — в другом блоке (худший случай: в своём блоке сборка её перенесла бы и поправила индекс, spiffs_gc.c:436-474). */
static void fs_gc(fs_t *f)
{
    for (int i = 0; i < MAXPH; i++) {
        if (f->ph[i].used && f->ph[i].lu_del && !f->ph[i].hdr_del)
            memset(&f->ph[i], 0, sizeof(dpage_t));
    }
    for (int s = 0; s < 2; s++) {
        if (f->ix[s].used && f->ix[s].lu_del && !f->ix[s].hdr_del)
            f->ix[s].used = false;
    }
}
static int fs_read_all(fs_t *f, char *out)
{
    return fs_read(f, 0, out, f->len);
}

/* ---------- IO for hist_rb_run ---------- */

static char s_img[64 * 1024];
static char s_rb[HIST_RB_BUF];

static FILE *op_in(void *ctx)
{
    fs_t *f = (fs_t *)ctx;
    char *tmp = malloc(f->len > 0 ? f->len : 1);
    if (!tmp) return NULL;
    int r = fs_read_all(f, tmp);
    if (r != 1) { free(tmp); return NULL; }
    if (f->len > sizeof(s_img)) { free(tmp); abort(); }
    memcpy(s_img, tmp, f->len);
    free(tmp);
    FILE *fp = fmemopen(s_img, f->len, "r");
    if (fp) hist_rb_buffer(fp, s_rb);
    return fp;
}

static bool op_patch(void *ctx, const hist_rb_patch_t *p, int n)
{
    fs_t *f = (fs_t *)ctx;
    for (int i = 0; i < n; i++) {
        char disk[HIST_RB_LINE];
        if (fs_read(f, p[i].off, disk, p[i].len) != 1) return false;
        if (!hist_rb_verify(disk, p[i].len, &p[i], T1, 1)) return false;
        if (!fs_write(f, p[i].off, p[i].text, p[i].len)) return false;
        s_writes++;
    }
    return true;
}

static void op_yield(void *ctx) { (void)ctx; }

static int op_begin(void *ctx)   /* 1 — отметку поставил этот вызов */
{
    fs_t *f = (fs_t *)ctx;
    f->begins++;
    f->dirty = true;
    return 1;
}

static void op_end(void *ctx)
{
    fs_t *f = (fs_t *)ctx;
    f->ends++;
    f->dirty = false;
}

static const hist_rb_io_t IO = { op_in, op_patch, op_yield, op_begin, op_end };

/* ---------- IO for hist_rb_recover ---------- */

static int rc_dirty(void *ctx) { return ((fs_t *)ctx)->dirty ? 1 : 0; }

static int rc_verify(void *ctx)
{
    fs_t *f = (fs_t *)ctx;
    char *buf = malloc(f->len > 0 ? f->len : 1);
    if (!buf) return 0;
    int r = fs_read_all(f, buf);
    free(buf);
    return r;
}

static bool rc_fsck(void *ctx)
{
    fs_check((fs_t *)ctx);
    return true;
}

static void rc_clear(void *ctx) { ((fs_t *)ctx)->dirty = false; }

static const hist_rb_rec_io_t REC = { rc_dirty, rc_verify, rc_fsck, rc_clear, NULL };
static fs_t s_fs;

static long full_steps(long *writes, long *two_page)
{
    size_t len;
    char *orig = history('p', &len);
    fs_load(&s_fs, orig, len);
    s_fs.cut = -1;
    s_fs.no_fsck = 0;

    long w0 = s_writes;
    long t0 = s_two_page;

    ts_neg_t n = TS_NEG_INIT;
    hist_rb_stat_t st;
    (void)hist_rb_run(&IO, &s_fs, &n, T1, 1, batch, &st);

    *writes = s_writes - w0;
    *two_page = s_two_page - t0;

    free(orig);
    return s_fs.steps;
}

static long first_e_step(void)
{
    size_t len;
    char *orig = history('p', &len);
    fs_load(&s_fs, orig, len);
    s_fs.cut = -1;
    s_fs.no_fsck = 0;

    ts_neg_t n = TS_NEG_INIT;
    hist_rb_stat_t st;
    (void)hist_rb_run(&IO, &s_fs, &n, T1, 1, batch, &st);

    long fe = s_fs.first_e;
    free(orig);
    return fe;
}

static long first_d_step(void)
{
    size_t len;
    char *orig = history('p', &len);
    fs_load(&s_fs, orig, len);
    s_fs.cut = -1;
    s_fs.no_fsck = 0;

    ts_neg_t n = TS_NEG_INIT;
    hist_rb_stat_t st;
    (void)hist_rb_run(&IO, &s_fs, &n, T1, 1, batch, &st);

    long fd = s_fs.first_d;
    free(orig);
    return fd;
}

/* pick_new — при двух годных страницах индекса модель берёт новую; после старта — сборка мусора (fs_gc), затем
   проверка чтения (unread) и второй проход. */
static int scenario(long cut, int no_fsck, bool pick_new, int *rec, bool *exact, bool *torn, bool *dirty_after,
                    bool *unread)
{
    size_t len, elen;
    char *orig = history('p', &len);
    char *want = history('r', &elen);

    static fs_t f;
    fs_load(&f, orig, len);
    f.cut = cut;
    f.no_fsck = no_fsck;
    f.pick_new = pick_new;

    ts_neg_t n = TS_NEG_INIT;
    hist_rb_stat_t st;
    (void)hist_rb_run(&IO, &f, &n, T1, 1, batch, &st);

    f.dead = false;
    f.cut = -1;

    *rec = hist_rb_recover(&REC, &f);
    *dirty_after = f.dirty;
    fs_gc(&f);
    *unread = f.exists && rc_verify(&f) != 1;

    *torn = false;
    if (f.exists) {
        char *g = (char *)malloc(f.len);
        if (g && fs_read_all(&f, g) == 1) {
            size_t po = 0, pw = 0, pg = 0;
            while (po < len && pw < elen && pg < f.len) {
                const char *eo = memchr(orig + po, '\n', len - po);
                size_t lo = eo ? (size_t)(eo - (orig + po)) + 1 : len - po;
                const char *ew = memchr(want + pw, '\n', elen - pw);
                size_t lw = ew ? (size_t)(ew - (want + pw)) + 1 : elen - pw;
                const char *eg = memchr(g + pg, '\n', f.len - pg);
                size_t lg = eg ? (size_t)(eg - (g + pg)) + 1 : f.len - pg;

                if (memcmp(orig + po, g + pg, lo) != 0 && memcmp(want + pw, g + pg, lw) != 0)
                    *torn = true;

                po += lo;
                pw += lw;
                pg += lg;
            }
        }
        free(g);
    }

    ts_neg_t n2 = TS_NEG_INIT;
    long r2 = hist_rb_run(&IO, &f, &n2, T1, 1, batch, &st);

    *exact = false;
    if (f.exists) {
        char *g = (char *)malloc(f.len);
        if (g && fs_read_all(&f, g) == 1 && f.len == elen && memcmp(g, want, elen) == 0)
            *exact = true;
        free(g);
    }

    free(orig);
    free(want);
    return (int)r2;
}

int main(void)
{
    /* 1 — полный проход без обрыва */
    s_writes = 0;
    s_two_page = 0;
    long wr, tp;
    long total = full_steps(&wr, &tp);

    CHECK(wr == NEG, "модель: проход без обрыва — 40 правок");
    CHECK(tp > 0, "модель: среди правок есть строки на границе двух страниц (боевая длина 58–85 Б)");

    {
        size_t elen;
        char *want = history('r', &elen);
        char *buf = (char *)malloc(s_fs.len);
        bool ok = s_fs.exists && buf != NULL && fs_read_all(&s_fs, buf) == 1
                  && s_fs.len == elen && memcmp(buf, want, elen) == 0;
        free(buf);
        free(want);
        CHECK(ok && !s_fs.dirty && s_fs.begins == 1 && s_fs.ends == 1,
              "модель: без обрыва — файл как ожидается, отметка поставлена один раз и снята");
    }

    /* 2 — все точки обрыва; оба выбора страницы индекса при двух годных, сборка мусора после старта */
    {
        long n_lost[2] = { 0, 0 };
        long n_bad = 0, n_fixed = 0, n_wrong = 0, n_dirty = 0, n_torn = 0, n_unread = 0;
        for (int pk = 0; pk < 2; pk++) {
            for (long cut = 1; cut < total; cut++) {
                int rec;
                bool exact, torn, dirty_after, unread;
                (void)scenario(cut, 0, pk == 1, &rec, &exact, &torn, &dirty_after, &unread);
                if (rec == HIST_RB_REC_LOST) n_lost[pk]++;
                if (rec == HIST_RB_REC_BAD) n_bad++;
                if (rec == HIST_RB_REC_FIXED) n_fixed++;
                if (rec != HIST_RB_REC_LOST && !exact) n_wrong++;
                if (dirty_after) n_dirty++;
                if (torn && exact && rec != HIST_RB_REC_LOST) n_torn++;
                if (rec != HIST_RB_REC_LOST && unread) n_unread++;
            }
        }
        printf("замер: точек обрыва %ld (x2 выбора индекса), проверка раздела исправила %ld, файл потерян %ld/%ld, "
               "рваных строк доведено %ld, не читается после сборки мусора %ld\n",
               total - 1, n_fixed, n_lost[0], n_lost[1], n_torn, n_unread);

        CHECK(n_wrong == 0, "обрыв: все точки, кроме окна g, — итог байт в байт как без обрыва (оба выбора страницы индекса)");
        CHECK(n_lost[0] == NEG && n_lost[1] == NEG,
              "обрыв: окно g — файл потерян при любом выборе страницы индекса, точек столько, сколько правок (риск принят)");
        CHECK(n_bad == 0, "обрыв: после проверки раздела файл всегда читается");
        CHECK(n_fixed > 0, "обрыв: состояние шага e чинится проверкой раздела");
        CHECK(n_dirty == 0, "старт: отметка «правка идёт» снята после восстановления");
        CHECK(n_torn > 0, "обрыв: рваная строка после проверки раздела доводится следующим проходом");
        CHECK(n_unread == 0, "rc10 P2-1: после старта и сборки мусора файл читается во всех точках обрыва, кроме окна g");
    }

    /* 3 — P2-1 (шаг e; шаг d) */
    {
        long fe = first_e_step();
        int rec;
        bool exact, torn, dirty_after, unread;
        (void)scenario(fe, 1, false, &rec, &exact, &torn, &dirty_after, &unread);
        CHECK(rec == HIST_RB_REC_BAD && !exact,
              "P2-1: без проверки раздела обрыв после шага e — ошибка чтения, перенос не доводится (модель воспроизводит находку)");

        (void)scenario(fe, 0, false, &rec, &exact, &torn, &dirty_after, &unread);
        CHECK(rec == HIST_RB_REC_FIXED && exact,
              "P2-1: с проверкой раздела то же состояние исправлено, итог байт в байт");

        long fd = first_d_step();
        (void)scenario(fd, 1, false, &rec, &exact, &torn, &dirty_after, &unread);
        CHECK(rec == HIST_RB_REC_READ_OK && unread && !exact,
              "rc10 P2-1: без проверки раздела обрыв после шага d — файл читается, а после сборки мусора нет (модель воспроизводит находку)");

        (void)scenario(fd, 0, false, &rec, &exact, &torn, &dirty_after, &unread);
        CHECK(rec == HIST_RB_REC_READ_OK && !unread && exact,
              "rc10 P2-1: с проверкой раздела то же состояние — после сборки мусора файл читается, итог байт в байт");
    }

    /* 4 — чистый старт */
    {
        size_t len;
        char *orig = history('p', &len);
        fs_load(&s_fs, orig, len);
        s_fs.dirty = false;
        s_fs.cut = -1;
        s_fs.no_fsck = 0;
        int rec = hist_rb_recover(&REC, &s_fs);
        CHECK(rec == HIST_RB_REC_CLEAN && s_fs.steps == 0,
              "старт без отметки — файл не читается, проверки нет");
        free(orig);
    }

    printf("test_hist_spiffs: %d fail(s)\n", fails);
    return fails;
}
