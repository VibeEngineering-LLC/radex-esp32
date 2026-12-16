/* USB-ветка radon_stats.c собирается целиком; хранилище — копия истории (xh_*), подменённая здесь. */
/* Тесты: сброс, завершение, удаление архивного замера. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

#include "radon_stats.c"

/* ---- stubs for external symbols referenced by radon_stats.c ---- */

net_time_source_t net_time_source(void) { return TIME_SRC_NONE; }
bool ota_verify_pending(void) { return false; }

/* ---- fake copy-of-history API (definitions matching main/xh.h prototypes) ---- */

static int64_t F_DEL_START, F_CLOSE_START, F_CLOSE_END;
static int     F_DEL_N, F_CLOSE_N, F_UPSERT_N;

bool xh_ready(void) { return true; }
bool xh_imp_partial(uint32_t *want) { if (want) *want = 0; return false; }   /* rc15: частичного импорта в заглушке нет */

uint32_t xh_rows(void) { return 7; }

uint32_t xh_count(int64_t from, int64_t to)
{ (void)from; (void)to; return 3; }

bool xh_last(xh_row_t *out)
{ (void)out; return false; }

FILE *xh_open(int64_t from, int64_t to)
{ (void)from; (void)to; return NULL; }

bool xh_it_next(void *it, radon_row_t *out) { (void)it; (void)out; return false; }

bool xh_imp_begin(void) { return false; }

bool xh_imp_active(void) { return false; }
uint32_t xh_imp_staged(void) { return 0; }

bool xh_imp_add(int64_t ts, float radon, float avg, float temp, float hum)
{ (void)ts; (void)radon; (void)avg; (void)temp; (void)hum; return false; }

int xh_imp_commit(int64_t *first, int64_t *last)
{ (void)first; (void)last; return -1; }

void xh_imp_abort(void) {}

int xh_test_upsert(int64_t start, int64_t end)
{ (void)start; (void)end; F_UPSERT_N++; return 0; }

bool xh_test_close(int64_t start, int64_t end)
{ F_CLOSE_N++; F_CLOSE_START = start; F_CLOSE_END = end; return true; }

bool xh_test_find(int64_t start, int64_t *end)
{ (void)start; if (end) *end = 0; return false; }

bool xh_test_del(int64_t start)
{ F_DEL_N++; F_DEL_START = start; return true; }

int xh_test_label_get(int64_t start, char *out, size_t n)
{ (void)start; if (out && n) out[0] = 0; return 0; }

bool xh_test_label_set(int64_t start, const char *label)
{ (void)start; (void)label; return true; }

int xh_tests_list_json(char *buf, size_t len, int64_t active)
{ (void)active; if (buf && len) buf[0] = 0; return 0; }

/* ---- CHECK macro & reset helper ---- */

static int fails = 0;

#define CHECK(cond, msg) do { \
    if (cond) { printf("ok: %s\n", (msg)); } \
    else      { printf("FAIL: %s (line %d)\n", (msg), __LINE__); fails++; } \
} while (0)

static void f_reset(void)
{
    F_DEL_START   = 0;
    F_CLOSE_START = 0;
    F_CLOSE_END   = 0;
    F_DEL_N       = 0;
    F_CLOSE_N     = 0;
    F_UPSERT_N    = 0;
    stub_nvs_clear();
}

/* ---- main ---- */

int main(void)
{
    if (!radon_stats_init()) {
        printf("FAIL: init\n");
        return 1;
    }

    long long T0 = (long long)time(NULL) - 3600;

    /* Test 1: reset */
    f_reset();
    stub_nvs_set("tstart", T0);
    CHECK(radon_stats_reset(), "USB: «Сброс» выполняется");
    CHECK(F_DEL_N == 1 && F_DEL_START == T0, "USB: сброс удаляет замер из NVS rtests");
    CHECK(radon_stats_test_start() == 0, "USB: отметка tstart снята");

    /* Test 2: finish */
    f_reset();
    stub_nvs_set("tstart", T0);
    CHECK(radon_stats_finish_test(), "USB: «Завершить тест» выполняется");
    CHECK(F_CLOSE_N == 1 && F_CLOSE_START == T0, "USB: конец замера записан");

    /* Test 3: delete archived */
    f_reset();
    CHECK(radon_stats_test_delete((time_t)(T0 - 86400)), "USB: удаление архивного замера");
    CHECK(F_DEL_N == 1 && F_DEL_START == T0 - 86400, "USB: удалён нужный замер");

    printf("rs_usb: %d fails\n", fails);
    return fails ? 1 : 0;
}
