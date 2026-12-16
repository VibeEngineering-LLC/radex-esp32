#define main previous_main
#include "rc15_fixb.c"
#undef main
#include <stdlib.h>

/* xh_clear во время пакета: отложенные строки не должны пережить очистку */
int main(void)
{
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));
    uint8_t rec[32];
    xlog_imp_t m = { .ts = 1700000000, .radon = 100.0f, .avg = 100.0f, .t10 = 200, .rh = 40 };
    xh_bulk_begin();
    for (int i = 0; i < 3; i++) { m.ts += 600; xlog_imp_pack(rec, &m); xh_add_rec(rec); }
    xh_clear();
    CHECK(xh_rows() == 0, "после очистки копия пуста");
    xh_bulk_end();
    CHECK(xh_rows() == 0, "отложенные строки не вернулись после конца пакета");
    printf("test_rc15_clear: %d fail(s)\n", fails);
    return fails;
}
