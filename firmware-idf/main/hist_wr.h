// Дозапись живой точки истории с восстановлением после отказа файловой системы — чистая логика без
// ESP-IDF, хост-тест test/host/test_hist_wr.c. Ввод-вывод и замки — через hist_wr_ops_t (в прошивке: radon_stats.c).
// Обработка ошибок SPIFFS (например, SPIFFS_ERR_FULL) и ситуаций, когда точка не записана.
// Ранее сборка мусора и проверка раздела выполнялись в задаче опроса прибора под мьютексом истории;
// проверка занимала секунды, из-за чего /api/stats ждал мьютекс 5 с, возвращал 500 и показывал «—».
// Теперь:
//   1) задача опроса делает ОДНУ попытку записи; при отказе точка ставится в очередь (hist_wr_put),
//      запускается задача обслуживания;
//   2) обслуживание (hist_wr_maint, задача низкого приоритета) ставит флаг maint, снимает мьютекс истории
//      и без него вызывает сборку мусора (до HIST_WR_GC_TRIES раз), затем один раз за запуск проверку раздела;
//      после каждой меры очередь пишется под мьютексом (hist_wr_flush);
//   3) пока идёт обслуживание или очередь не пуста (hist_wr_must_defer), новые точки идут в очередь,
//      файловую систему не трогают; /api/stats по флагу maint отвечает сразу, без мьютекса и чтения файла;
//   4) в конце обслуживания незаписанные точки остаются в очереди (retry_runs) и пишутся повтором: по таймеру
//      (hist_wr_retry_ms) и с каждой новой точкой. Списываются только при вытеснении из полной очереди:
//      lost (история) и lost_test (файл замера).
// Очередь не может «застрять»: решение «будить ли обслуживание» принимается под замком очереди вместе
// с постановкой точки: будить, если обслуживание не идёт (hist_wr_defer возвращает true), независимо от
// результата записи. Конец обслуживания снимает флаг maint только при пустой очереди или после отказа:
// точка, пришедшая между сбросом очереди и снятием флага, дописывается. Без задачи обслуживания
// hist_wr_put разбирает очередь здесь же (hist_wr_service).
// write возвращает HIST_WR_OK / HIST_WR_FAIL / HIST_WR_DROP — отброшенная копия учитывается в drop_test,
// не в записанных; перевод метки при неудачной попытке сохраняется в очереди; подготовка точки
// (перевод метки, решение о копии для файла замера) — hist_wr_prepare, хост-тест.
// Повтор write обязан быть идемпотентным: строка, уже лежащая в хвосте файла, второй раз не пишется (radon_stats.c).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define HIST_WR_GC_TRIES 3
#define HIST_WR_QMAX 16
#define HIST_WR_RETRY_MIN_MS 60000u    // первый повтор оставшейся очереди
#define HIST_WR_RETRY_MAX_MS 600000u   // потолок интервала повтора

// Пауза перед повтором: 60 с, 120 с, 240 с, 480 с, дальше 600 с; attempt — число подряд неудавшихся обслуживаний.
static inline uint32_t hist_wr_retry_ms(uint32_t attempt)
{
    uint32_t ms = HIST_WR_RETRY_MIN_MS;
    for (uint32_t i = 1; i < attempt && ms < HIST_WR_RETRY_MAX_MS; i++) ms *= 2;
    return ms > HIST_WR_RETRY_MAX_MS ? HIST_WR_RETRY_MAX_MS : ms;
}

enum { HIST_WR_HIST = 0, HIST_WR_TEST = 1 };
enum { HIST_WR_OK = 0, HIST_WR_FAIL = 1, HIST_WR_DROP = 2 };   // итог одной попытки записи (rc4, R8)

typedef struct {
    int64_t ts;
    float   radon, radon_avg, temp, hum;
    int64_t aux;      // для HIST_WR_TEST — отметка старта замера (по ней строится имя файла замера)
    uint8_t kind;     // HIST_WR_HIST — общая история, HIST_WR_TEST — файл замера
    // часы прибора (секунды Unix; 0 — неизвестны), секунда работы для метки p/r (ts < 0 при постановке)
    // и буква источника метки (hist_merge.h: n/b/m/u/p/r; 0 — пусто)
    int64_t dev;
    int64_t up;
    char    src;
} hist_wr_item_t;

typedef struct {
    void (*lock)(void *ctx);      // мьютекс истории (ждёт сколько нужно)
    void (*unlock)(void *ctx);
    void (*qlock)(void *ctx);     // короткий замок очереди и флага maint; под ним нет ввода-вывода
    void (*qunlock)(void *ctx);
    bool (*gc)(void *ctx);        // сборка мусора раздела; зовётся БЕЗ мьютекса истории; true — ФС сообщила об успехе
    bool (*check)(void *ctx);     // проверка и починка раздела; зовётся БЕЗ мьютекса истории
    // Одна попытка дозаписи под мьютексом истории: HIST_WR_OK — в файле; HIST_WR_DROP — писать некуда или незачем (копия
    // для завершённого, удалённого или сменённого замера), точка снимается с очереди и учитывается в drop_test, не в
    // записанных; HIST_WR_FAIL — отказ. write может перевести метку в *it (относительная → реальная, rc4 R9): при отказе
    // элемент очереди обновляется, и повтор пишет ту же метку.
    int  (*write)(void *ctx, hist_wr_item_t *it);
} hist_wr_ops_t;

typedef struct {
    uint32_t fail;        // отказов первой попытки записи
    uint32_t deferred;    // точек, поставленных в очередь (после отказа или во время обслуживания)
    uint32_t rec_gc;      // записано из очереди после сборки мусора
    uint32_t rec_check;   // записано из очереди после проверки раздела
    uint32_t rec_late;    // записано из очереди в конце обслуживания
    uint32_t rec_flush;   // записано из очереди простым сбросом, без сборки мусора и проверки
    uint32_t drop_test;   // копий для файла замера снято с очереди без записи: замер завершён раньше метки, удалён или
                          // сменился (rc4, R8: в rec_* не входят)
    uint32_t lost;        // точек общей истории вытеснено из полной очереди (временная ошибка точку не списывает)
    uint32_t lost_test;   // точек файла замера вытеснено из полной очереди
    uint32_t retry_runs;  // обслуживаний, после которых в очереди остались точки (повтор позже, точки не списаны)
    uint32_t gc_runs;     // вызовов сборки мусора
    uint32_t check_runs;  // вызовов проверки раздела (не больше одного за запуск)
    uint32_t maint_runs;  // обслуживаний
    bool     check_done;  // проверка в этом запуске уже была
    volatile bool maint;  // идёт обслуживание: файловую систему не трогать (читать — под qlock, hist_wr_in_maint)
    uint32_t qn;
    hist_wr_item_t q[HIST_WR_QMAX];
} hist_wr_stat_t;

static inline bool hist_wr_must_defer(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->qlock(ctx);
    bool d = st->maint || st->qn > 0;
    o->qunlock(ctx);
    return d;
}

static inline bool hist_wr_qempty(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->qlock(ctx);
    bool e = st->qn == 0;
    o->qunlock(ctx);
    return e;
}

static inline bool hist_wr_in_maint(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->qlock(ctx);
    bool m = st->maint;
    o->qunlock(ctx);
    return m;
}

static inline void hist_wr_lose(hist_wr_stat_t *st, const hist_wr_item_t *it)
{
    if (it->kind == HIST_WR_TEST) st->lost_test++;
    else st->lost++;
}

// Точка — в очередь. failed: первая попытка записи этой точки не удалась (иначе она пришла во время обслуживания или
// за непустой очередью). Очередь полна — точка потеряна и учтена. Возврат: true — обслуживание сейчас не идёт, его
// нужно разбудить (без задачи обслуживания — разобрать очередь здесь же); решение принято под тем же замком, что и
// постановка точки, поэтому конец обслуживания на другом ядре не может «проскочить» между ними.
static inline bool hist_wr_defer(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st, const hist_wr_item_t *it,
                                 bool failed)
{
    o->qlock(ctx);
    if (failed) st->fail++;
    st->deferred++;
    if (st->qn < HIST_WR_QMAX) st->q[st->qn++] = *it;
    else hist_wr_lose(st, it);
    bool wake = !st->maint;
    o->qunlock(ctx);
    return wake;
}

// Очередь — в файлы по порядку, до первого отказа. Вызывать под мьютексом истории. Возврат — сколько записано (отброшенные
// копии не считаются, они — в drop_test); stopped (если не NULL) — остановились на отказе записи, а не на пустой очереди.
static inline uint32_t hist_wr_flush(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st, bool *stopped)
{
    uint32_t n = 0;
    if (stopped) *stopped = false;
    for (;;) {
        hist_wr_item_t it = {0};
        o->qlock(ctx);
        bool any = st->qn > 0;
        if (any) it = st->q[0];
        o->qunlock(ctx);
        if (!any) break;
        int r = o->write(ctx, &it);
        if (r == HIST_WR_FAIL) {
            o->qlock(ctx);
            if (st->qn > 0) st->q[0] = it;   // перевод метки, сделанный write, сохраняется для повтора (R9)
            o->qunlock(ctx);
            if (stopped) *stopped = true;
            break;
        }
        o->qlock(ctx);
        st->qn--;
        memmove(&st->q[0], &st->q[1], st->qn * sizeof(st->q[0]));
        if (r == HIST_WR_DROP) st->drop_test++;
        o->qunlock(ctx);
        if (r == HIST_WR_OK) n++;
    }
    return n;
}

// Подготовка точки к записи — чистая часть rs_wr_write, хост-тест. clock_ok — часы платы синхронизированы;
// now — их время, up_s — секунды от включения; test_start/test_end — отметки идущего замера (0 — нет).
//   - относительная метка (до синхронизации часов, -uptime в момент снятия) переводится в реальную тем же
//     правилом, что radon_stats_rebase: real = now - (uptime_now - |t|); перевод пишется в *it один раз;
//   - копия для файла замера пишется, только если тот же замер (старт = aux) существует и метка не позже его конца
//     (точка, снятая до конца замера и простоявшая в очереди, в замер попадает; позже конца — нет).
static inline int hist_wr_prepare(hist_wr_item_t *it, bool clock_ok, int64_t now, int64_t up_s, int64_t test_start,
                                  int64_t test_end)
{
    if (it->ts < 0 && clock_ok) it->ts = now - up_s - it->ts;
    if (it->src == 'p' && it->ts >= 0) it->src = 'r';   // метка переведена в очереди — строка пишется как перенесённая
    if (it->kind == HIST_WR_TEST) {
        if (test_start <= 0 || test_start != it->aux) return HIST_WR_DROP;
        if (test_end > 0 && it->ts > test_end) return HIST_WR_DROP;
    }
    return HIST_WR_OK;
}

// Обслуживание раздела после отказа записи. Зовёт задача обслуживания; мьютекс истории берётся только на запись очереди.
static inline void hist_wr_maint(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->lock(ctx);   // дождаться читателей, которые уже работают с файлами
    o->qlock(ctx);
    st->maint = true;
    st->maint_runs++;
    o->qunlock(ctx);
    o->unlock(ctx);

    for (int i = 0; i < HIST_WR_GC_TRIES; i++) {
        st->gc_runs++;
        bool freed = o->gc(ctx);
        o->lock(ctx);
        st->rec_gc += hist_wr_flush(o, ctx, st, NULL);
        o->unlock(ctx);
        if (hist_wr_qempty(o, ctx, st) || !freed) break;   // всё записано, либо сборка не освободила места
    }
    if (!hist_wr_qempty(o, ctx, st) && !st->check_done) {
        st->check_done = true;
        st->check_runs++;
        (void)o->check(ctx);
        o->lock(ctx);
        st->rec_check += hist_wr_flush(o, ctx, st, NULL);
        o->unlock(ctx);
    }

    // Конец: флаг снимается только при пустой очереди или после отказа записи — точка, пришедшая после
    // последнего сброса, но до снятия флага, дописывается следующим кругом.
    for (;;) {
        o->lock(ctx);
        bool stopped = false;
        st->rec_late += hist_wr_flush(o, ctx, st, &stopped);
        o->qlock(ctx);
        if (st->qn == 0 || stopped) {
            if (st->qn > 0) st->retry_runs++;   // точки остаются в очереди: повтор по таймеру и с новой точкой
            st->maint = false;
            o->qunlock(ctx);
            o->unlock(ctx);
            break;
        }
        o->qunlock(ctx);
        o->unlock(ctx);
    }
}

// Разбор очереди по пробуждению: сначала простой сброс под мьютексом истории (точка могла прийти за непустой очередью
// или после конца обслуживания — раздел исправен); записалось не всё — полное обслуживание.
static inline void hist_wr_service(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->lock(ctx);
    st->rec_flush += hist_wr_flush(o, ctx, st, NULL);
    o->unlock(ctx);
    if (!hist_wr_qempty(o, ctx, st)) hist_wr_maint(o, ctx, st);
}

// Точка — в очередь, и очередь не остаётся без хозяина. have_task: задача обслуживания есть — вернуть true («разбуди
// её»); задачи нет (не создалась) — разобрать очередь здесь же и вернуть false (раньше копия для файла замера
// ложилась в очередь уже после синхронного обслуживания, и разбирать её было некому до перезагрузки).
static inline bool hist_wr_put(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st, const hist_wr_item_t *it,
                               bool failed, bool have_task)
{
    if (!hist_wr_defer(o, ctx, st, it, failed)) return false;
    if (have_task) return true;
    hist_wr_service(o, ctx, st);
    return false;
}

// : занять раздел на долгую работу под мьютексом истории (перенос меток) так же, как его занимает обслуживание:
// флаг maint ставится под замком очереди, живые точки идут в очередь (hist_wr_defer; будить при этом некого), читатели
// видят «идёт обслуживание». Вызывать под мьютексом истории. false — обслуживание уже идёт, раздел не занят.
static inline bool hist_wr_claim(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    o->qlock(ctx);
    bool got = !st->maint;
    if (got) st->maint = true;
    o->qunlock(ctx);
    return got;
}

// Конец работы, начатой hist_wr_claim, под тем же мьютексом истории: очередь — в файлы по порядку, флаг снимается.
// true — в очереди остались точки (отказ записи или точка, пришедшая после последнего сброса): разбудить задачу
// обслуживания (без задачи — hist_wr_service здесь же). Флаг и остаток читаются под одним замком очереди, поэтому точка,
// поставленная без пробуждения (флаг ещё стоял), не остаётся без хозяина.
static inline bool hist_wr_release(const hist_wr_ops_t *o, void *ctx, hist_wr_stat_t *st)
{
    st->rec_flush += hist_wr_flush(o, ctx, st, NULL);
    o->qlock(ctx);
    st->maint = false;
    bool left = st->qn > 0;
    o->qunlock(ctx);
    return left;
}

