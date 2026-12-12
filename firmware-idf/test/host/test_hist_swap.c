// (r4): хост-тест безопасной замены файла и восстановления (hist_swap.c). Файловая система — в памяти; отказы rename,
// обрыв питания на КАЖДОМ изменяющем шаге (после обрыва все дальнейшие изменения не проходят, состояние замирает), запрет
// дозаписи при непринятых файлах. Инвариант: при любом сбое полная история остаётся под каким-то именем, а после
// восстановления dst содержит исходник ИЛИ результат слияния целиком, лишних файлов семьи не остаётся.
// Дыра прежнего теста: замена всегда «удавалась», поэтому отказ rename после remove не проверялся вовсе.
#include "hist_swap.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

#define NF 6
typedef struct {
    char name[24];
    long rows;   // -1 — негоден (нет заголовка); -2 — файла нет
} file_t;

typedef struct {
    file_t f[NF];
    int    mut_calls;        // изменяющих вызовов сделано
    int    crash_at;         // с какого по счёту изменяющего вызова питание пропадает (-1 — не пропадает)
    bool   crashed;
    int    ren_calls;        // вызовов rename
    int    ren_fail_first;   // первые N вызовов rename, чей источник == ren_fail_src (или любой, если NULL), не проходят
    const char *ren_fail_src;
    int    ren_failed;
    bool   ren_fail_always;  // rename с источником ren_fail_src не проходит никогда
    bool   block_after_first;   // после первого вызова rename ни один rename не проходит
    bool   remove_fail;         // remove не проходит
} fs_t;

static file_t *find(fs_t *s, const char *p)
{
    for (int i = 0; i < NF; i++) {
        if (s->f[i].rows != -2 && strcmp(s->f[i].name, p) == 0) return &s->f[i];
    }
    return NULL;
}

static void put(fs_t *s, const char *p, long rows)
{
    file_t *e = find(s, p);
    if (!e) {
        for (int i = 0; i < NF && !e; i++) {
            if (s->f[i].rows == -2) e = &s->f[i];
        }
    }
    snprintf(e->name, sizeof(e->name), "%s", p);
    e->rows = rows;
}

static void fs_reset(fs_t *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < NF; i++) s->f[i].rows = -2;
    s->crash_at = -1;
}

static bool o_exists(void *c, const char *p) { return find((fs_t *)c, p) != NULL; }
static long o_rows(void *c, const char *p)
{
    file_t *e = find((fs_t *)c, p);
    return e ? e->rows : -1;
}

static bool mutate_ok(fs_t *s)
{
    if (s->crashed) return false;
    if (s->crash_at >= 0 && s->mut_calls >= s->crash_at) {
        s->crashed = true;
        return false;
    }
    s->mut_calls++;
    return true;
}

static bool o_remove(void *c, const char *p)
{
    fs_t *s = c;
    if (s->remove_fail) return false;
    if (!mutate_ok(s)) return false;
    file_t *e = find(s, p);
    if (e) e->rows = -2;
    return true;
}

static bool o_rename(void *c, const char *from, const char *to)
{
    fs_t *s = c;
    s->ren_calls++;
    if (s->block_after_first && s->ren_calls > 1) return false;
    if (s->ren_fail_src && strcmp(from, s->ren_fail_src) == 0) {
        if (s->ren_fail_always) return false;
        if (s->ren_failed < s->ren_fail_first) {
            s->ren_failed++;
            return false;
        }
    }
    if (!mutate_ok(s)) return false;
    file_t *e = find(s, from);
    if (!e || find(s, to)) return false;
    snprintf(e->name, sizeof(e->name), "%s", to);
    return true;
}

static const hist_ops_t OPS = { o_exists, o_rename, o_remove, o_rows };
static const hist_names_t N = { "/d/radon.csv", "/d/mrg_main.wip", "/d/mrg_main.new", "/d/mrg_main.bak", "/d/mrg_main.csv" };

static int family_files(fs_t *s)
{
    int n = 0;
    for (int i = 0; i < NF; i++) {
        if (s->f[i].rows != -2) n++;
    }
    return n;
}

#define ORIG 5
#define MERGED 8

static void state_after_merge(fs_t *s)
{
    fs_reset(s);
    put(s, N.dst, ORIG);
    put(s, N.neu, MERGED);
}

static void t_normal(void)
{
    fs_t s;
    state_after_merge(&s);
    bool ok = hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    file_t *d = find(&s, N.dst);
    CHECK(ok && d && d->rows == MERGED && family_files(&s) == 1, "замена: dst = результат слияния, bak и neu убраны, файл один");
}

static void t_power_loss(void)
{
    bool all_ok = true, lost = false;
    int points = 0;
    for (int k = 0; k <= 6; k++) {
        fs_t s;
        state_after_merge(&s);
        s.crash_at = k;
        hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
        if (s.crashed) points++;
        s.crashed = false;
        s.crash_at = -1;
        int rc = hist_recover(&OPS, &s, &N);
        file_t *d = find(&s, N.dst);
        bool good = rc == 0 && d && (d->rows == ORIG || d->rows == MERGED) && family_files(&s) == 1;
        if (!d) lost = true;
        if (!good) {
            all_ok = false;
            printf("   обрыв на шаге %d: rc=%d dst=%ld файлов %d\n", k, rc, d ? d->rows : -9, family_files(&s));
        }
    }
    CHECK(points >= 3, "обрыв питания проверен минимум на трёх шагах замены (rename в bak, rename в dst, remove bak)");
    CHECK(all_ok && !lost, "обрыв питания на каждом шаге замены: после восстановления dst = исходник или результат целиком, лишних файлов нет");
    fs_t s;
    state_after_merge(&s);
    s.crash_at = 1;
    hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    CHECK(!find(&s, N.dst) && find(&s, N.bak) && find(&s, N.neu), "обрыв между двумя rename: dst нет, но исходник (bak) и результат (neu) целы");
    s.crashed = false;
    s.crash_at = -1;
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == MERGED, "…восстановление берёт результат слияния (больше строк), а не исходник");
}

static void t_rename_fails(void)
{
    fs_t s;
    state_after_merge(&s);
    s.ren_fail_src = N.neu;
    s.ren_fail_first = 2;
    bool ok = hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    CHECK(ok && find(&s, N.dst) && find(&s, N.dst)->rows == MERGED, "временный отказ rename (2 раза): повтор проходит, замена выполнена");
    state_after_merge(&s);
    s.ren_fail_src = N.neu;
    s.ren_fail_always = true;
    ok = hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    file_t *d = find(&s, N.dst);
    CHECK(!ok && d && d->rows == ORIG && !find(&s, N.bak) && find(&s, N.neu),
          "постоянный отказ rename результата: исходник возвращён на место (dst = 5 строк), результат остался под своим именем");
    state_after_merge(&s);
    s.ren_fail_src = N.neu;
    s.ren_fail_always = true;
    ok = hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    CHECK(!ok && find(&s, N.dst) != NULL, "отказ второго rename не оставляет истории без файла (нет «remove, а потом rename не прошёл»)");
}

static void t_both_fail(void)
{
    fs_t s;
    state_after_merge(&s);
    s.block_after_first = true;   // после первого rename (dst -> bak) не проходит ни один rename: ни neu -> dst, ни bak -> dst
    bool ok = hist_swap(&OPS, &s, N.dst, N.neu, N.bak);
    CHECK(!ok && !find(&s, N.dst) && find(&s, N.neu) && find(&s, N.bak) && find(&s, N.neu)->rows == MERGED && find(&s, N.bak)->rows == ORIG,
          "оба rename отказали: dst нет, но полные файлы целы под именами neu (результат) и bak (исходник)");
    CHECK(!hist_append_allowed(&OPS, &s, &N), "dst нет, а neu и bak лежат — дозапись ЗАПРЕЩЕНА (иначе создастся новый пустой radon.csv)");
    int rc = hist_recover(&OPS, &s, &N);
    CHECK(rc == -1 && find(&s, N.neu) && find(&s, N.bak) && !find(&s, N.dst),
          "восстановление при отказавшем rename: код -1, оба полных файла сохранены");
    s.block_after_first = false;
    rc = hist_recover(&OPS, &s, &N);
    file_t *d = find(&s, N.dst);
    CHECK(rc == 0 && d && d->rows == MERGED && family_files(&s) == 1, "…когда rename снова проходит, dst восстановлен (результат слияния), лишнее убрано");
}

static void t_regression_p11(void)
{
    fs_t s;
    fs_reset(&s);
    put(&s, N.dst, -1);   // новый radon.csv без заголовка, созданный дозаписью
    put(&s, N.neu, MERGED);
    int rc = hist_recover(&OPS, &s, &N);
    CHECK(rc == 0 && find(&s, N.dst) && find(&s, N.dst)->rows == MERGED && family_files(&s) == 1,
          "случай проверяющего: dst без заголовка + полный neu — выбран полный, а не «dst есть — удалить neu»");
    fs_reset(&s);
    put(&s, N.dst, 2);
    put(&s, N.neu, MERGED);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == MERGED, "dst с 2 строками + neu на 8: выбран файл с большим числом строк");
    fs_reset(&s);
    put(&s, N.dst, MERGED);
    put(&s, N.neu, ORIG);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == MERGED && !find(&s, N.neu) && family_files(&s) == 1,
          "dst на 8 + устаревший neu на 5: dst сохранён, neu убран");
    fs_reset(&s);
    put(&s, N.dst, 3);
    put(&s, N.bak, 9);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 3 && !find(&s, N.bak) && family_files(&s) == 1,
          "устаревший bak (9 строк) не вытесняет цел dst (3 строки): после замены участка архивом строк может стать меньше");
    fs_reset(&s);
    put(&s, N.dst, ORIG);
    put(&s, N.neu, ORIG);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && family_files(&s) == 1, "равное число строк: побеждает dst, лишнее убрано");
}

static void t_wip_old(void)
{
    fs_t s;
    fs_reset(&s);
    put(&s, N.dst, ORIG);
    put(&s, N.wip, 30);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == ORIG && !find(&s, N.wip) && family_files(&s) == 1,
          "неполный wip удаляется всегда, даже если строк в нём больше, чем в dst");
    fs_reset(&s);
    put(&s, N.old, 7);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 7 && family_files(&s) == 1, "файл слияния прежней сборки при отсутствии dst возвращается на место");
    fs_reset(&s);
    put(&s, N.dst, ORIG);
    put(&s, N.old, 30);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == ORIG && !find(&s, N.old), "файл прежней сборки при существующем dst удаляется (полнота неизвестна)");
    fs_reset(&s);
    CHECK(hist_recover(&OPS, &s, &N) == 0 && family_files(&s) == 0, "нет файлов семьи — восстанавливать нечего");
}

static void t_v1141(void)
{
    fs_t s;
    fs_reset(&s);
    put(&s, N.dst, 0);   // пустой radon.csv, созданный при старте, пока полная копия ещё не возвращена (P2-3)
    put(&s, N.bak, 100);
    int rc = hist_recover(&OPS, &s, &N);
    CHECK(rc == 0 && find(&s, N.dst) && find(&s, N.dst)->rows == 100 && family_files(&s) == 1,
          "dst только с заголовком (0 строк) + bak на 100: данные не потеряны, dst = 100 строк");
    fs_reset(&s);
    put(&s, N.dst, 0);
    put(&s, N.neu, 100);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 100 && family_files(&s) == 1, "dst 0 строк + neu на 100: выбран neu");
    fs_reset(&s);
    put(&s, N.dst, 0);
    put(&s, N.old, 100);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 100 && family_files(&s) == 1, "dst 0 строк + файл прежней схемы на 100: выбран он, не удалён");
    fs_reset(&s);
    put(&s, N.dst, 0);
    put(&s, N.bak, 0);
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 0 && family_files(&s) == 1, "dst 0 строк + bak 0 строк: dst остаётся, лишнее убрано");
    // устаревший neu не должен вытеснить dst со свежими строками, даже если remove(neu) не проходит
    fs_reset(&s);
    put(&s, N.dst, 50);
    put(&s, N.neu, 100);
    s.remove_fail = true;
    CHECK(hist_discard(&OPS, &s, N.neu, N.wip) && !find(&s, N.neu) && find(&s, N.wip),
          "устаревший neu: remove не проходит — переименован в wip");
    s.remove_fail = false;
    hist_recover(&OPS, &s, &N);
    CHECK(find(&s, N.dst) && find(&s, N.dst)->rows == 50 && family_files(&s) == 1,
          "после этого восстановление оставляет dst на 50 свежих строк, wip удалён");
    fs_reset(&s);
    put(&s, N.dst, 50);
    put(&s, N.neu, 100);
    CHECK(hist_discard(&OPS, &s, N.neu, N.wip) && !find(&s, N.neu) && !find(&s, N.wip), "neu убирается remove, wip не создаётся");
    fs_reset(&s);
    put(&s, N.dst, 50);
    put(&s, N.neu, 100);
    s.remove_fail = true;
    s.ren_fail_src = N.neu;
    s.ren_fail_always = true;
    CHECK(!hist_discard(&OPS, &s, N.neu, N.wip) && find(&s, N.neu), "не прошли ни remove, ни rename: сообщено, что neu остался");
}

static void t_append_allowed(void)
{
    fs_t s;
    fs_reset(&s);
    CHECK(hist_append_allowed(&OPS, &s, &N), "нет ничего: дозапись разрешена (файл создаётся с заголовком вызывающим)");
    put(&s, N.dst, ORIG);
    put(&s, N.neu, MERGED);
    CHECK(hist_append_allowed(&OPS, &s, &N), "dst есть: дозапись разрешена");
    fs_reset(&s);
    put(&s, N.neu, MERGED);
    CHECK(!hist_append_allowed(&OPS, &s, &N), "dst нет, neu есть: запрещена");
    fs_reset(&s);
    put(&s, N.bak, ORIG);
    CHECK(!hist_append_allowed(&OPS, &s, &N), "dst нет, bak есть: запрещена");
    fs_reset(&s);
    put(&s, N.old, 3);
    CHECK(!hist_append_allowed(&OPS, &s, &N), "dst нет, файл прежней сборки есть: запрещена");
}

int main(void)
{
    t_normal();
    t_power_loss();
    t_rename_fails();
    t_both_fail();
    t_regression_p11();
    t_wip_old();
    t_append_allowed();
    t_v1141();
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
