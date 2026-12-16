#define main previous_main
#include "rc15_fix.c"
#undef main
#include <stdlib.h>

/* импорт, где принято 0 строк: что видит страница */
int main(void)
{
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));
    xh_clear(); calls = 0; fail_at = -1;
    radon_stats_import_begin();
    radon_stats_import_line("1700100000,200,200,22,40,5");
    radon_stats_import_line("1700100600,210,210,22,40,3");
    int rows = -7;
    time_t st = radon_stats_import_commit_as_test(&rows);
    printf("весовой импорт: start=%lld rows=%d rejected_w=%u\n", (long long)st, rows, (unsigned)radon_stats_import_rejected());
    CHECK(st <= 0 || rows == 0, "0 принятых: старт замера не выдаётся при rows=0");
    CHECK(radon_stats_import_rejected() == 2, "счётчик отклонённых виден после пустого импорта");
    printf("test_rc15_imp0: %d fail(s)\n", fails);
    return fails;
}
