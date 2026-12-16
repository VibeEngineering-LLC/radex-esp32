#define main previous_main
#include "rc15_fixb.c"
#undef main
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define T 1700100000LL

static char j[1<<17];

static void t_assess_choice_usb(void)
{
    char b[8192];
    char w[128];

    /* 0. инициализация: история, сеанс, NVS-состояние */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    t_ast_len = 0;
    radon_stats_set_dev_session(T + 600);
    radon_stats_dev_session_seen(5, T + 600);

    /* 1. до выбора: verdict unset, choice none, критериев нет, средняя есть */
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "выбора нет: вопрос");
    CHECK(strstr(b, "\"crit1\"") == NULL, "выбора нет: оценка не считается");
    CHECK(strstr(b, "\"periods\":{\"d1\":{\"mean\"") != NULL, "выбора нет: средняя работает");

    /* 2. отклоняем невалидные аргументы */
    CHECK(!radon_stats_assess_start_set("abc"), "мусор не принят");
    CHECK(!radon_stats_assess_start_set("99999999999"), "дата из будущего не принята");

    /* 3. выбор сеанса: окно с T+600 */
    CHECK(radon_stats_assess_start_set("s"), "сеанс: принят");
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"session\",\"choice_from\":%lld}", T + 600);
    CHECK(strstr(b, w) != NULL, "сеанс: окно с начала сеанса");
    snprintf(w, sizeof w, "\"test\":{\"start\":%lld,", T + 600);
    CHECK(strstr(b, w) != NULL, "сеанс: start");

    /* 4. выбор своей даты T+900 */
    snprintf(w, sizeof w, "%lld", T + 1200);
    CHECK(radon_stats_assess_start_set(w), "своя: принята");
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 1200);
    CHECK(strstr(b, w) != NULL, "своя: дата");
    snprintf(w, sizeof w, "\"test\":{\"start\":%lld,", T + 1200);
    CHECK(strstr(b, w) != NULL, "своя: окно с даты");

    /* 5. прибор отключён — выбор остаётся */
    radon_stats_set_dev_session(0);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 1200);
    CHECK(strstr(b, w) != NULL, "нет прибора: выбор жив");

    /* 6. перезагрузка платы: выбор восстанавливается из NVS */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 1200);
    CHECK(strstr(b, w) != NULL, "перезагрузка: выбор из NVS");

    /* 7. прибор вернулся, начало не прочитано — выбор жив */
    radon_stats_dev_session_seen(5, 0);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 1200);
    CHECK(strstr(b, w) != NULL, "тот же сеанс без начала: выбор жив");

    /* 8. джиттер начала (+45 с) — выбор жив */
    radon_stats_dev_session_seen(5, T + 645);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 1200);
    CHECK(strstr(b, w) != NULL, "джиттер начала: выбор жив");

    /* 9. сброс прибора: новый номер сеанса — выбор снят */
    radon_stats_dev_session_seen(6, 0);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "сброс прибора: вопрос снова");

    /* 10. сброс сохранён в NVS: после перезагрузки снова unset */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast.mode = 2;
    s_ast.start = T;
    s_ast_loaded = false;
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "сброс прибора: сохранён в NVS");

    /* 11. тот же номер, но начало прыгнуло вперёд — выбор снят */
    radon_stats_set_dev_session(T + 600);
    radon_stats_dev_session_seen(6, T + 600);
    CHECK(radon_stats_assess_start_set("s"), "повторный выбор");
    radon_stats_dev_session_seen(6, T + 600 + 7 * 3600);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "скачок начала: вопрос снова");

    /* 12. BLE: сеанса нет — "s" недоступен; своя дата работает;
       первый poll привязывает, смена номера снимает выбор */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    s_ast_sess = -1;
    s_ast_sess_start = 0;
    t_ast_len = 0;
    radon_stats_set_dev_session(0);
    CHECK(!radon_stats_assess_start_set("s"), "BLE: сеанса нет — вариант недоступен");
    snprintf(w, sizeof w, "%lld", T + 300);
    CHECK(radon_stats_assess_start_set(w), "BLE: своя дата");
    radon_stats_dev_session_seen(9, 0);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    snprintf(w, sizeof w, "\"choice\":\"own\",\"choice_from\":%lld}", T + 300);
    CHECK(strstr(b, w) != NULL, "BLE: первый номер сеанса привязывается, выбор жив");
    radon_stats_dev_session_seen(10, 0);
    s_agg_ok = false;
    radon_stats_json(b, sizeof b, 200.0f, 0.3f, false);
    CHECK(strstr(b, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL, "BLE: после привязки смена сеанса снимает");

    /* 13. финальная очистка */
    radon_stats_set_dev_session(0);
    memset(&s_ast, 0, sizeof s_ast);
    t_ast_len = 0;
}
int main(void)
{
    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));

    for (int i = 0; i < 1000; ++i) {
        s_c.r[i] = (xh_row_t){
            .ts = T + 600 * i,
            .src = 'a',
            .t2000 = 800000000 + 600 * i,
            .oa = 289,
            .avg = 289,
            .t10 = 215,
            .rh = 45
        };
    }
    s_c.n = 1000;

    /* Сценарий 1: до выбора */
    j[0] = '\0';
    s_agg_ok = false;
    radon_stats_json(j, sizeof j, 200.0f, 0.3f, false);

    CHECK(strstr(j, "\"verdict\":\"unset\",\"choice\":\"none\"") != NULL,
          "Сценарий 1: до выбора должны быть verdict unset и choice none");
    CHECK(strstr(j, "\"crit1\"") == NULL,
          "Сценарий 1: до выбора не должно быть crit1");
    CHECK(strstr(j, "\"periods\":{\"d1\":{\"mean\"") != NULL,
          "Сценарий 1: средняя за период d1 должна работать без выбора");

    /* Сценарий 2: выбор начала по сеансу прибора */
    radon_stats_set_dev_session(T + 600);
    radon_stats_dev_session_seen(5, T + 600);

    CHECK(radon_stats_assess_start_set("s"),
          "Сценарий 2: выбор начала по сеансу прибора должен быть успешным");

    j[0] = '\0';
    s_agg_ok = false;
    radon_stats_json(j, sizeof j, 200.0f, 0.3f, false);

    CHECK(strstr(j, "\"choice\":\"session\",\"choice_from\":1700100600}") != NULL,
          "Сценарий 2: в JSON должен быть выбор сеанса с началом 1700100600");
    CHECK(strstr(j, "\"verdict\":\"unset\"") == NULL,
          "Сценарий 2: после выбора вердикт не должен быть unset");
    CHECK(strstr(j, "\"crit1\"") != NULL,
          "Сценарий 2: после выбора должен появиться crit1");

    /* Сценарий 3: хранение выбора */
    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    radon_stats_set_dev_session(0);

    CHECK(rs_ast_from() == T + 600,
          "Сценарий 3: выбор сеанса должен сохраняться после перезагрузки");

    /* Сценарий 4: смена номера сеанса снимает выбор */
    radon_stats_set_dev_session(T + 600 + 3600);
    radon_stats_dev_session_seen(6, T + 600 + 3600);

    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;
    radon_stats_set_dev_session(0);

    CHECK(rs_ast_from() == 0,
          "Сценарий 4: смена номера сеанса должна снимать выбор");

    /* Сценарий 5: своя дата */
    CHECK(radon_stats_assess_start_set("1700101000"),
          "Сценарий 5: выбор своей даты должен быть успешным");

    j[0] = '\0';
    s_agg_ok = false;
    radon_stats_json(j, sizeof j, 200.0f, 0.3f, false);

    CHECK(strstr(j, "\"choice\":\"own\",\"choice_from\":1700101000}") != NULL,
          "Сценарий 5: в JSON должен быть выбор своей даты 1700101000");

    memset(&s_ast, 0, sizeof s_ast);
    s_ast_loaded = false;

    CHECK(rs_ast_from() == 1700101000LL,
          "Сценарий 5: своя дата должна сохраняться после сброса состояния");

    /* Сценарий 6: сдвиг начала сеанса */
    /* начало сеанса при выборе — T+600+3600 (сценарий 4); граница джиттера ровно 21600 с */
    radon_stats_dev_session_seen(6, T + 600 + 3600 + 21600);
    CHECK(rs_ast_from() == 1700101000LL,
          "Сценарий 6: при сдвиге начала сеанса на 21600 с выбор своей даты должен оставаться");

    radon_stats_dev_session_seen(6, T + 600 + 3600 + 21601);
    CHECK(rs_ast_from() == 0,
          "Сценарий 6: при сдвиге начала сеанса на 21601 с выбор должен сниматься");

    /* Сценарий 7: длительность одинакова на двух путях */
    CHECK(radon_stats_assess_start_set("1700100000"),
          "Сценарий 7: выбор своей даты 1700100000 должен быть успешным");

    j[0] = '\0';
    s_agg_ok = false;
    radon_stats_json(j, sizeof j, 200.0f, 0.3f, false);

    const char *pdays = strstr(j, "\"days\":");
    CHECK(pdays != NULL,
          "Сценарий 7: в JSON должно присутствовать поле days");

    int days_json = pdays ? atoi(pdays + 7) : -1;

    radon_assess_t o;
    radon_stats_assess_range((time_t)1700100000, 0, 200.0f, 0.3f, false, &o);

    CHECK(days_json == o.days,
          "Сценарий 7: длительность в JSON должна совпадать с radon_stats_assess_range");

    t_assess_choice_usb();   /* перенос прежнего t_assess_choice из test_rs_behav.c (там он нигде не собирался) */

    /* замер с концом раньше начала (часы платы ушли назад): ноль точек, а не чтение за концом копии */
    int64_t ts0 = s_c.r[500].ts, ts1 = s_c.r[520].ts;
    stub_nvs_clear();
    t_ast_len = 0;
    CHECK(xh_test_close(ts0, ts1), "О-5 контроль: замер записан");
    xh_tests_list_json(j, sizeof j, 0);
    CHECK(strstr(j, "\"points\":21,") != NULL, "О-5 контроль: прямое окно - 21 точка");
    CHECK(xh_test_close(ts0, ts0 - 6000), "О-5: замер с концом раньше начала записан");
    xh_tests_list_json(j, sizeof j, 0);
    CHECK(strstr(j, "\"points\":0,\"span_sec\":0,") != NULL, "О-5: в списке ноль точек");
    fflush(stdout);
    xh_test_points_json(ts0, j, sizeof j);
    CHECK(strcmp(j, "{\"total\":0,\"step\":1,\"points\":[],\"n\":0}") == 0, "О-5: график пуст");

    printf("test_rc15_usb: %d fail(s)\n", fails);
    return fails;
}