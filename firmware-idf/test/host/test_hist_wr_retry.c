// Хост-тест повтора очереди записи истории после временной ошибки (main/hist_wr.h): точки не списываются, пока очередь не вытеснена.

#include "hist_wr.h"
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

typedef struct { bool healthy; int nw; int64_t written[64]; } fs_t;
static fs_t F;
static hist_wr_stat_t S;

static void m_noop(void *c) { (void)c; }
static bool m_gc(void *c) { (void)c; return false; }      // сборка мусора ничего не освобождает
static bool m_check(void *c) { (void)c; return false; }   // проверка раздела не помогает
static int m_write(void *c, hist_wr_item_t *it)
{
    (void)c;
    if (!F.healthy) return HIST_WR_FAIL;
    if (F.nw < 64) F.written[F.nw++] = it->ts;
    return HIST_WR_OK;
}
static const hist_wr_ops_t O = { m_noop, m_noop, m_noop, m_noop, m_gc, m_check, m_write };
static void reset(void) { memset(&F, 0, sizeof(F)); memset(&S, 0, sizeof(S)); }
// точка со стороны задачи опроса: за непустой очередью — в очередь без попытки записи, иначе одна попытка
static void add_point(int64_t ts)
{
    hist_wr_item_t it;
    memset(&it, 0, sizeof(it));
    it.ts = ts;
    it.kind = HIST_WR_HIST;
    if (hist_wr_must_defer(&O, NULL, &S)) { hist_wr_defer(&O, NULL, &S, &it, false); return; }
    if (O.write(NULL, &it) == HIST_WR_FAIL) hist_wr_defer(&O, NULL, &S, &it, true);
}

// экспоненциальный бэкофф с потолком
static void t_backoff(void)
{
    CHECK(hist_wr_retry_ms(0) == 60000,  "пауза повтора: 0 попыток");
    CHECK(hist_wr_retry_ms(1) == 60000,  "пауза повтора: 1 попытка");
    CHECK(hist_wr_retry_ms(2) == 120000, "пауза повтора: 2 попытки");
    CHECK(hist_wr_retry_ms(3) == 240000, "пауза повтора: 3 попытки");
    CHECK(hist_wr_retry_ms(4) == 480000, "пауза повтора: 4 попытки");
    CHECK(hist_wr_retry_ms(5) == 600000, "пауза повтора: 5 попыток");
    CHECK(hist_wr_retry_ms(50) == 600000, "пауза повтора: 50 попыток");
}

// точки переживают пять неудачных обслуживаний и пишутся после восстановления
static void t_keep_and_retry(void)
{
    reset();
    F.healthy = false;
    add_point(100);
    add_point(101);
    add_point(102);

    for (int i = 0; i < 5; i++) hist_wr_maint(&O, NULL, &S);

    CHECK(S.lost == 0 && S.lost_test == 0 && S.qn == 3, "после пяти неудачных обслуживаний точки не списаны");
    CHECK(S.retry_runs == 5, "счётчик повторов равен пяти");
    CHECK(!S.maint, "флаг обслуживания сброшен");

    F.healthy = true;
    hist_wr_service(&O, NULL, &S);

    CHECK(F.nw == 3 && F.written[0] == 100 && F.written[1] == 101 && F.written[2] == 102,
          "после восстановления записаны по порядку");
    CHECK(S.qn == 0 && S.lost == 0, "очередь пуста и ничего не потеряно");
    CHECK(S.rec_flush == 3, "счётчик записанных записей равен трём");
}

// переполнение очереди: вытесненные учитываются, порядок сохраняется
static void t_overflow_counted(void)
{
    reset();
    F.healthy = false;
    for (int i = 0; i < 20; i++) add_point(200 + i);

    hist_wr_maint(&O, NULL, &S);
    hist_wr_maint(&O, NULL, &S);

    CHECK(S.qn == HIST_WR_QMAX && S.lost == 20 - HIST_WR_QMAX,
          "списаны только вытесненные из полной очереди");

    F.healthy = true;
    hist_wr_service(&O, NULL, &S);

    CHECK((uint32_t)F.nw + S.lost == 20 && S.qn == 0,
          "записанные плюс вытесненные равны принятым: ничего не пропало молча");
    CHECK(F.written[0] == 200, "порядок сохранён: первой пишется самая старая");
}

int main(void)
{
    t_backoff();
    t_keep_and_retry();
    t_overflow_counted();
    printf("test_hist_wr_retry: %d fail(s)\n", fails);
    return fails;
}
