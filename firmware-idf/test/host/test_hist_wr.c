// (issue #4): хост-тест дозаписи истории с очередью и обслуживанием раздела в отдельной задаче (main/hist_wr.h).
// Модель файловой системы: запись проходит, только когда «раздел исправен»; исправным его делают N сборок мусора или
// проверка раздела. Модель замков считает нарушения: сборка мусора и проверка раздела под мьютексом истории (класс дефекта
// /api/stats ждал мьютекс 5 с и отвечал 500), запись без мьютекса, вложенный замок очереди.
// Usage: test_hist_wr; exit code = число провалов.
#include "hist_wr.h"
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct {
    int  gc_need;        /* сколько сборок мусора нужно; 0 = исправен; -1 = сборка не помогает */
    bool gc_ret;         /* что возвращает gc() */
    bool check_fixes;    /* делает ли check() раздел исправным */
    bool broken_test;    /* файл замера не пишется никогда */
    int  locked, qlocked;
    int  gc_calls, check_calls, writes;
    int  viol;           /* нарушений дисциплины замков */
    int  add_maint;      /* сколько раз задача опроса сама вызвала сборку мусора или проверку */
    bool saw_maint;      /* флаг maint стоял во время сборки мусора */
    int  inject;         /* сколько точек «приходит» из задачи опроса во время сборки мусора */
    int64_t inject_ts;
    int  gap_skip;       /* сколько «окон» (очередь пуста, флаг maint стоит, мьютекс взят) пропустить */
    int  gap_inject;     /* сколько точек подбросить в окно после пропуска */
    bool conv;           /* write переводит относительную метку: -t -> conv_ts++ (часы читаются при каждом переводе) */
    int64_t conv_ts;
    bool drop_test;      /* копия для файла замера отбрасывается (замер завершён раньше метки, удалён, сменился) */
    int64_t written[64];
    int  nw;
} fs_t;

static fs_t F;
static hist_wr_stat_t S;
static void add_point(int64_t ts, uint8_t kind);

static void m_lock(void *c)    { fs_t *f = c; f->locked++; }
static void m_unlock(void *c)  { fs_t *f = c; f->locked--; }
static void m_qlock(void *c)   { fs_t *f = c; if (f->qlocked) f->viol++; f->qlocked++; }
/* окно гонки F3 — замок очереди отпущен при пустой очереди под стоящим флагом maint и взятым мьютексом истории
   (так выглядит последний сброс очереди перед снятием флага); сюда модель подбрасывает точку из «другого ядра» */
static void m_qunlock(void *c)
{
    fs_t *f = c;
    f->qlocked--;
    if (f->gap_inject > 0 && f->locked > 0 && S.maint && S.qn == 0) {
        if (f->gap_skip > 0) { f->gap_skip--; return; }
        f->gap_inject--;
        add_point(f->inject_ts++, HIST_WR_HIST);
    }
}

static bool m_gc(void *c)
{
    fs_t *f = c;
    f->gc_calls++;
    if (f->locked || f->qlocked) f->viol++;
    f->saw_maint = S.maint;
    if (f->gc_need > 0) f->gc_need--;
    while (f->inject > 0) { f->inject--; add_point(f->inject_ts++, HIST_WR_HIST); }
    return f->gc_ret;
}

static bool m_check(void *c)
{
    fs_t *f = c;
    f->check_calls++;
    if (f->locked || f->qlocked) f->viol++;
    if (f->check_fixes) f->gc_need = 0;
    return true;
}

static int m_write(void *c, hist_wr_item_t *it)
{
    fs_t *f = c;
    f->writes++;
    if (!f->locked || f->qlocked) f->viol++;
    if (it->ts < 0 && f->conv) it->ts = f->conv_ts++;   /* перевод метки — каждый раз «новые часы» */
    if (it->kind == HIST_WR_TEST && f->drop_test) return HIST_WR_DROP;
    if (f->gc_need != 0) return HIST_WR_FAIL;
    if (it->kind == HIST_WR_TEST && f->broken_test) return HIST_WR_FAIL;
    if (f->nw < 64) f->written[f->nw++] = it->ts;
    return HIST_WR_OK;
}

static const hist_wr_ops_t O = { m_lock, m_unlock, m_qlock, m_qunlock, m_gc, m_check, m_write };

/* путь задачи опроса прибора (radon_stats_add): одна попытка записи, отказ — в очередь; обслуживанием не занимается */
static void add_point(int64_t ts, uint8_t kind)
{
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = ts;
    it.radon = 1.0f;
    it.kind = kind;
    int gc0 = F.gc_calls, ck0 = F.check_calls;
    if (hist_wr_must_defer(&O, &F, &S)) {
        hist_wr_defer(&O, &F, &S, &it, false);
    } else {
        O.lock(&F);
        if (O.write(&F, &it) == HIST_WR_FAIL) hist_wr_defer(&O, &F, &S, &it, true);
        O.unlock(&F);
    }
    if (F.gc_calls != gc0 || F.check_calls != ck0) F.add_maint++;
}

static void reset(void) { memset(&F, 0, sizeof(F)); memset(&S, 0, sizeof(S)); }

static void t_healthy(void)
{
    reset();
    add_point(100, HIST_WR_HIST);
    CHECK(F.nw == 1 && S.fail == 0 && S.deferred == 0, "исправный раздел: точка записана сразу");
    CHECK(F.gc_calls == 0 && F.check_calls == 0, "исправный раздел: обслуживания нет");
}

static void t_gc_fixes(void)
{
    reset();
    F.gc_need = 1; F.gc_ret = true;
    add_point(100, HIST_WR_HIST);
    CHECK(S.fail == 1 && S.qn == 1 && F.nw == 0, "отказ записи: точка в очереди, не потеряна");
    CHECK(F.gc_calls == 0 && F.check_calls == 0, "задача опроса сама не зовёт сборку мусора и проверку");
    hist_wr_maint(&O, &F, &S);
    CHECK(F.gc_calls == 1 && S.rec_gc == 1 && F.nw == 1 && F.written[0] == 100, "сборка мусора помогла: точка дописана из очереди");
    CHECK(F.check_calls == 0 && S.lost == 0, "сборка помогла: проверки раздела нет, потерь нет");
    CHECK(F.saw_maint, "во время сборки мусора стоит флаг обслуживания");
    CHECK(!S.maint && S.qn == 0 && S.maint_runs == 1, "после обслуживания флаг снят, очередь пуста");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: сборка без мьютекса истории, запись под ним");
    add_point(101, HIST_WR_HIST);
    CHECK(F.nw == 2 && S.deferred == 1, "после обслуживания точки снова пишутся сразу");
}

static void t_check_fixes(void)
{
    reset();
    F.gc_need = -1; F.gc_ret = false; F.check_fixes = true;
    add_point(100, HIST_WR_HIST);
    hist_wr_maint(&O, &F, &S);
    CHECK(F.gc_calls == 1, "сборка не освободила места — не повторяется");
    CHECK(F.check_calls == 1 && S.rec_check == 1 && F.nw == 1, "проверка раздела помогла: точка дописана");
    CHECK(S.lost == 0 && !S.maint, "проверка помогла: потерь нет, флаг снят");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: проверка раздела без мьютекса истории");
}

static void t_nothing_helps(void)
{
    reset();
    F.gc_need = -1; F.gc_ret = true; F.check_fixes = false;
    add_point(100, HIST_WR_HIST);
    hist_wr_maint(&O, &F, &S);
    CHECK(F.gc_calls == 3 && F.check_calls == 1, "ничто не помогает: три сборки и одна проверка");
    CHECK(S.lost == 0 && S.qn == 1 && S.retry_runs == 1 && !S.maint, "ничто не помогает: точка осталась в очереди, не списана");
    add_point(101, HIST_WR_HIST);
    hist_wr_maint(&O, &F, &S);
    CHECK(F.check_calls == 1 && S.check_runs == 1, "ничто не помогает: проверка раздела не чаще раза за запуск");
    CHECK(S.lost == 0 && S.qn == 2 && S.fail == 1, "ничто не помогает: вторая точка ждёт за непустой очередью, потерь нет");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: ничто не помогает");
}

static void t_during_maint(void)
{
    reset();
    F.gc_need = 1; F.gc_ret = true; F.inject = 2; F.inject_ts = 200;
    add_point(100, HIST_WR_HIST);
    hist_wr_maint(&O, &F, &S);
    CHECK(S.deferred == 3 && S.fail == 1, "точки, пришедшие во время обслуживания, идут в очередь");
    CHECK(F.nw == 3 && F.written[0] == 100 && F.written[1] == 200 && F.written[2] == 201, "очередь записана по порядку");
    CHECK(F.add_maint == 0, "задача опроса во время обслуживания не трогает раздел");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: точки во время обслуживания");
}

static void t_overflow(void)
{
    reset();
    F.gc_need = -1; F.gc_ret = false; F.check_fixes = false;
    for (int i = 0; i < 20; i++) add_point(100 + i, HIST_WR_HIST);
    CHECK(S.fail == 1 && S.deferred == 20, "за непустой очередью новые точки не пишутся, а ждут");
    CHECK(S.qn == HIST_WR_QMAX && S.lost == 20 - HIST_WR_QMAX, "очередь полна: лишние точки учтены как потерянные");
    add_point(200, HIST_WR_TEST);
    CHECK(S.lost_test == 1 && S.lost == 20 - HIST_WR_QMAX, "потеря точки замера учтена отдельно от истории");
    hist_wr_maint(&O, &F, &S);
    CHECK(S.lost == 20 - HIST_WR_QMAX && S.qn == HIST_WR_QMAX, "обслуживание не помогло: очередь цела, списаны только вытесненные");
    CHECK(hist_wr_must_defer(&O, &F, &S), "после неудачного обслуживания очередь по-прежнему держит новые точки");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: переполнение очереди");
}

static void t_test_file(void)
{
    reset();
    F.broken_test = true; F.gc_ret = false;
    add_point(300, HIST_WR_HIST);
    add_point(301, HIST_WR_TEST);
    CHECK(F.nw == 1 && S.fail == 1 && S.qn == 1, "отказ файла замера: точка замера в очереди");
    hist_wr_maint(&O, &F, &S);
    CHECK(S.lost_test == 0 && S.lost == 0 && S.qn == 1, "файл замера не записан: точка осталась в очереди, не списана");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: файл замера");
}

/* (F3): решение «будить обслуживание» — под замком очереди вместе с постановкой точки */
static void t_wake_rule(void)
{
    reset();
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = 100; it.kind = HIST_WR_HIST;
    CHECK(hist_wr_defer(&O, &F, &S, &it, false), "точка за непустой очередью без обслуживания: будить");
    CHECK(hist_wr_defer(&O, &F, &S, &it, true), "отказ записи без обслуживания: будить");
    S.maint = true;
    CHECK(!hist_wr_defer(&O, &F, &S, &it, false), "точка во время обслуживания: не будить, её запишет конец обслуживания");
    CHECK(!hist_wr_defer(&O, &F, &S, &it, true), "отказ записи во время обслуживания: не будить");
    CHECK(F.viol == 0, "дисциплина замков: правило пробуждения");
}

/* (F3): точка пришла между последним сбросом очереди и снятием флага maint — дописывается, а не теряется */
static void t_late_point(void)
{
    reset();
    F.gc_ret = false; F.gap_skip = 2; F.gap_inject = 1; F.inject_ts = 500;
    S.check_done = true;
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = 100; it.kind = HIST_WR_HIST;
    (void)hist_wr_defer(&O, &F, &S, &it, true);
    hist_wr_maint(&O, &F, &S);
    CHECK(F.gap_inject == 0, "модель: точка подброшена в окно перед снятием флага");
    CHECK(F.nw == 2 && F.written[0] == 100 && F.written[1] == 500, "поздняя точка записана после ранней");
    CHECK(S.lost == 0 && S.qn == 0 && !S.maint, "поздняя точка не потеряна, флаг снят, очередь пуста");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: поздняя точка");
}

/* (F4): задачи обслуживания нет — очередь разбирается здесь же; копия для файла замера не застревает */
static void t_no_task(void)
{
    reset();
    F.gc_need = 1; F.gc_ret = true;
    hist_wr_item_t h, t;
    memset(&h, 0, sizeof(h));
    memset(&t, 0, sizeof(t));
    h.ts = 100; h.kind = HIST_WR_HIST;
    t.ts = 100; t.kind = HIST_WR_TEST; t.aux = 50;
    O.lock(&F);   /* как в radon_stats_add: мьютекс истории у вызывающего */
    bool ok = O.write(&F, &h) == HIST_WR_OK;
    CHECK(!ok, "модель: первая попытка записи истории не удалась");
    CHECK(!hist_wr_put(&O, &F, &S, &h, true, false), "без задачи: будить некого");
    CHECK(!hist_wr_put(&O, &F, &S, &t, false, false), "без задачи: копия для файла замера разобрана здесь же");
    O.unlock(&F);
    CHECK(F.nw == 2 && F.written[0] == 100 && F.written[1] == 100, "без задачи: история и копия замера записаны");
    CHECK(S.qn == 0 && !S.maint && !hist_wr_must_defer(&O, &F, &S), "без задачи: очередь пуста, новые точки пишутся сразу");
    CHECK(S.lost == 0 && S.lost_test == 0, "без задачи: потерь нет");
}

/* пробуждение без отказа записи — простой сброс очереди, без сборки мусора и проверки */
static void t_service_flush(void)
{
    reset();
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = 100; it.kind = HIST_WR_HIST;
    CHECK(hist_wr_put(&O, &F, &S, &it, false, true), "задача есть: разбудить");
    hist_wr_service(&O, &F, &S);
    CHECK(F.nw == 1 && S.rec_flush == 1 && S.qn == 0, "простой сброс записал точку");
    CHECK(F.gc_calls == 0 && F.check_calls == 0 && S.maint_runs == 0, "простой сброс: без сборки мусора и проверки");
    CHECK(F.viol == 0 && F.locked == 0, "дисциплина замков: простой сброс");
}

/* (R8): отброшенная копия учитывается один раз — в drop_test, не в записанных */
static void t_drop(void)
{
    reset();
    F.gc_need = 1; F.gc_ret = true; F.drop_test = true;
    hist_wr_item_t h, t;
    memset(&h, 0, sizeof(h));
    memset(&t, 0, sizeof(t));
    h.ts = 100; h.kind = HIST_WR_HIST;
    t.ts = 100; t.kind = HIST_WR_TEST; t.aux = 50;
    (void)hist_wr_defer(&O, &F, &S, &h, true);
    (void)hist_wr_defer(&O, &F, &S, &t, false);
    hist_wr_maint(&O, &F, &S);
    CHECK(S.qn == 0 && F.nw == 1, "отброшенная копия: очередь пуста, записана только история");
    CHECK(S.drop_test == 1 && S.rec_gc == 1 && S.rec_late == 0, "отброшенная копия: в drop_test, в записанные не попала");
    CHECK(S.lost == 0 && S.lost_test == 0, "отброшенная копия: не потеря");
}

/* (R9): перевод метки, сделанный при неудачной попытке, сохраняется в очереди — повтор пишет ту же метку */
static void t_writeback(void)
{
    reset();
    F.gc_need = 1; F.gc_ret = true; F.conv = true; F.conv_ts = 1000;
    hist_wr_item_t h;
    memset(&h, 0, sizeof(h));
    h.ts = -30; h.kind = HIST_WR_HIST;
    (void)hist_wr_defer(&O, &F, &S, &h, true);
    hist_wr_service(&O, &F, &S);
    CHECK(F.nw == 1 && F.written[0] == 1000, "повтор после отказа: метка переведена один раз");
    CHECK(F.conv_ts == 1001, "повтор после отказа: часы прочитаны один раз");
}

/* (R9, R10): подготовка точки — перевод метки и решение о копии для файла замера */
static void t_prepare(void)
{
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = -30; it.kind = HIST_WR_HIST;
    CHECK(hist_wr_prepare(&it, false, 0, 100, 0, 0) == HIST_WR_OK && it.ts == -30, "подготовка: часов нет — метка остаётся относительной");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 0, 0) == HIST_WR_OK && it.ts == 4930, "подготовка: часы появились — real = now - (uptime - |t|)");
    CHECK(hist_wr_prepare(&it, true, 9000, 900, 0, 0) == HIST_WR_OK && it.ts == 4930, "подготовка: реальная метка второй раз не переводится");
    memset(&it, 0, sizeof(it));   // перевод в очереди — буква источника p -> r, секунда работы сохраняется
    it.ts = -30; it.kind = HIST_WR_HIST; it.up = 30; it.src = 'p';
    CHECK(hist_wr_prepare(&it, false, 0, 100, 0, 0) == HIST_WR_OK && it.src == 'p', "подготовка rc8: часов нет — буква p");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 0, 0) == HIST_WR_OK && it.ts == 4930 && it.src == 'r' && it.up == 30,
          "подготовка rc8: метка переведена в очереди — буква r, секунда работы та же");
    memset(&it, 0, sizeof(it));
    it.ts = 500; it.kind = HIST_WR_TEST; it.aux = 400;
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 400, 0) == HIST_WR_OK, "подготовка: замер идёт — копия пишется");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 400, 600) == HIST_WR_OK, "подготовка: замер завершён позже метки — копия пишется");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 400, 500) == HIST_WR_OK, "подготовка: метка равна концу замера — копия пишется");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 400, 450) == HIST_WR_DROP, "подготовка: метка позже конца замера — копия отброшена");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 0, 0) == HIST_WR_DROP, "подготовка: замер удалён — копия отброшена");
    CHECK(hist_wr_prepare(&it, true, 5000, 100, 700, 0) == HIST_WR_DROP, "подготовка: начат другой замер — копия отброшена");
}

/* перенос меток занимает раздел, как обслуживание: точки — в очередь, после переноса — в файл по порядку */
static void t_claim(void)
{
    reset();
    O.lock(&F);
    CHECK(hist_wr_claim(&O, &F, &S), "перенос: раздел свободен — занят");
    CHECK(S.maint && hist_wr_in_maint(&O, &F, &S), "перенос: читатели видят «идёт обслуживание»");
    add_point(100, HIST_WR_HIST);
    add_point(101, HIST_WR_HIST);
    CHECK(F.nw == 0 && S.qn == 2 && S.lost == 0, "перенос: живые точки в очереди, в файл не пишутся");
    CHECK(!hist_wr_release(&O, &F, &S), "перенос: очередь записана, будить некого");
    O.unlock(&F);
    CHECK(F.nw == 2 && F.written[0] == 100 && F.written[1] == 101, "перенос: точки записаны по порядку");
    CHECK(S.qn == 0 && !S.maint && !hist_wr_must_defer(&O, &F, &S), "перенос: флаг снят, новые точки пишутся сразу");
    CHECK(F.viol == 0 && F.locked == 0 && F.gc_calls == 0, "дисциплина замков: перенос");

    reset();
    S.maint = true;
    O.lock(&F);
    CHECK(!hist_wr_claim(&O, &F, &S), "перенос: идёт обслуживание — раздел не занимать");
    O.unlock(&F);
    CHECK(S.maint, "перенос: флаг обслуживания не снят чужим отказом");

    reset();
    F.gap_skip = 3; F.gap_inject = 1; F.inject_ts = 500;
    O.lock(&F);
    (void)hist_wr_claim(&O, &F, &S);
    add_point(100, HIST_WR_HIST);
    bool left = hist_wr_release(&O, &F, &S);
    O.unlock(&F);
    CHECK(F.gap_inject == 0, "модель: точка подброшена после последнего сброса очереди");
    CHECK(left && S.qn == 1 && !S.maint, "перенос: точка в последний миг — в очереди, задачу обслуживания будить");
    hist_wr_service(&O, &F, &S);
    CHECK(F.nw == 2 && F.written[0] == 100 && F.written[1] == 500 && S.qn == 0 && S.lost == 0,
          "перенос: поздняя точка записана задачей обслуживания");
}

int main(void)
{
    t_healthy();
    t_gc_fixes();
    t_check_fixes();
    t_nothing_helps();
    t_during_maint();
    t_overflow();
    t_test_file();
    t_wake_rule();
    t_late_point();
    t_no_task();
    t_service_flush();
    t_drop();
    t_writeback();
    t_prepare();
    t_claim();
    printf("test_hist_wr: %d fail(s)\n", fails);
    return fails;
}
