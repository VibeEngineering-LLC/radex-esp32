// проверка исходников там, где поведение на хосте не собрать (код с ESP-IDF). Тело функции — от сигнатуры
// до парной закрывающей скобки; в телах проверяемых функций нет скобок в строках и комментариях.
//   - обратный вызов SNTP выполняется в потоке tcpip: в нём нет истории, файлов, журнала и ожиданий;
//   - обработчик событий Wi-Fi выполняется в цикле событий по умолчанию: в нём нет ожиданий;
//   - откат образа после неудачной проверки — только перезагрузка;
//   - сторожевой таймер задач на время проверки образа — с паникой;
//   - перенос меток идёт через hist_rb_run с буфером hist_rb_buffer, и каждая строка с относительной меткой учитывается;
//   - замок UART Improv (его берёт перехватчик журнала в любой задаче, в том числе tcpip) — с ограничением времени.
// Usage: из каталога firmware-idf: test_src_gate; exit code = число провалов.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[r] = 0;
    return b;
}

static char *body(const char *src, const char *sig)
{
    const char *p = src ? strstr(src, sig) : NULL;
    if (!p) return NULL;
    p = strchr(p, '{');
    if (!p) return NULL;
    int depth = 0;
    const char *q = p;
    for (; *q; q++) {
        if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) break;
    }
    if (!*q) return NULL;
    size_t n = (size_t)(q - p + 1);
    char *b = malloc(n + 1);
    memcpy(b, p, n);
    b[n] = 0;
    return b;
}

static int has(const char *b, const char *tok)
{
    return b && strstr(b, tok) != NULL;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct u_lvl {
    char line[512];
    int branch;
};

/*
 * Считает строки src, содержащие tok, не находящиеся под защитой
 * препроцессорных директив, заданных в on_if / on_else.
 * Возвращает -1, если src == NULL или tok не найден нигде.
 */
static int unguarded(const char *src, const char *tok,
                     const char *on_if, const char *on_else)
{
    if (src == NULL)
        return -1;

    struct u_lvl stack[32];
    int depth = 0;
    int count = 0;
    int tok_seen = 0;

    const char *p = src;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : (size_t)strlen(p);

        /* Убираем ведущие пробелы и табы */
        const char *ls = p;
        while (ls < p + len && (*ls == ' ' || *ls == '\t'))
            ls++;
        size_t slen = (size_t)((p + len) - ls);
        const char *line = ls;

        /* Пропускаем строки-комментарии: //, блок-комментарий, продолжение */
        if (slen >= 2 && line[0] == '/' && line[1] == '/')
            goto next_line;
        if (slen >= 2 && line[0] == '/' && line[1] == '*')
            goto next_line;
        if (slen >= 1 && line[0] == '*')
            goto next_line;

        /* Директивы препроцессора: ведём стек уровней */
        if (line[0] == '#' && slen >= 2 && strncmp(line, "#include", 8) != 0) {   /* #include проверяется как код */
            if (strncmp(line, "#ifndef", 7) == 0) {
                if (depth < 32) {
                    size_t cl = slen < 511 ? slen : 511;
                    memcpy(stack[depth].line, line, cl);
                    stack[depth].line[cl] = '\0';
                    stack[depth].branch = 0;
                    depth++;
                }
            }
            else if (strncmp(line, "#ifdef", 6) == 0) {
                if (depth < 32) {
                    size_t cl = slen < 511 ? slen : 511;
                    memcpy(stack[depth].line, line, cl);
                    stack[depth].line[cl] = '\0';
                    stack[depth].branch = 0;
                    depth++;
                }
            }
            else if (strncmp(line, "#if ", 4) == 0 ||
                     (slen == 3 && strncmp(line, "#if", 3) == 0)) {
                if (depth < 32) {
                    size_t cl = slen < 511 ? slen : 511;
                    memcpy(stack[depth].line, line, cl);
                    stack[depth].line[cl] = '\0';
                    stack[depth].branch = 0;
                    depth++;
                }
            }
            else if (strncmp(line, "#else", 5) == 0) {
                if (depth > 0)
                    stack[depth - 1].branch = 1;
            }
            else if (strncmp(line, "#elif", 5) == 0) {
                if (depth > 0)
                    stack[depth - 1].branch = 1;
            }
            else if (strncmp(line, "#endif", 6) == 0) {
                if (depth > 0)
                    depth--;
            }
            goto next_line;
        }

        /* Поиск tok в строке; хвост после // не учитываем (кроме URL) */
        {
            size_t eff = slen;
            const char *q = line;
            while (q < line + slen) {
                if (q[0] == '/' && q + 1 < line + slen && q[1] == '/') {
                    if (q > line && q[-1] == ':') {
                        q += 2;
                        continue;
                    }
                    eff = (size_t)(q - line);
                    break;
                }
                q++;
            }

            if (eff > 0 && tok[0] != '\0' && strlen(tok) <= eff) {
                char buf[4096];
                size_t blen = eff < sizeof(buf) - 1 ? eff : sizeof(buf) - 1;
                memcpy(buf, line, blen);
                buf[blen] = '\0';
                if (strstr(buf, tok) != NULL) {
                    tok_seen = 1;
                    /* Защищена ли строка хотя бы одним уровнем стека */
                    int protected_ = 0;
                    for (int i = 0; i < depth; i++) {
                        int prot = 0;
                        if (on_if != NULL && stack[i].branch == 0 &&
                            strncmp(stack[i].line, on_if, strlen(on_if)) == 0)
                            prot = 1;
                        if (on_else != NULL && stack[i].branch == 1 &&
                            strncmp(stack[i].line, on_else, strlen(on_else)) == 0)
                            prot = 1;
                        if (prot) {
                            protected_ = 1;
                            break;
                        }
                    }
                    if (!protected_)
                        count++;
                }
            }
        }

next_line:
        if (nl)
            p = nl + 1;
        else
            break;
    }

    if (!tok_seen)
        return -1;
    return count;
}

/*
 * Тест изоляции вариантов BT и USB в исходниках проекта.
 * Проверяет, что BT-специфичный код закрыт под CONFIG_BT_ENABLED,
 * USB-специфичный — под !CONFIG_RADEX_VARIANT_USB, и что
 * OTA-обновление не переходит на чужой вариант без проверки канала.
 */
static void t_variant(void)
{
    char *w = slurp("main/web_server.c");
    char *j = slurp("main/ble_radex_journal.h");
    char *l = slurp("main/radex_link.c");
    char *g = slurp("main/ota_github.c");
    char *o = slurp("main/ota_update.c");

    /* BT-зависимые токены в web_server закрыты под CONFIG_BT_ENABLED */
    CHECK(unguarded(w, "esp_ble_", "#if CONFIG_BT_ENABLED", NULL) == 0,
          "вариант: esp_ble_ должен быть под CONFIG_BT_ENABLED");
    CHECK(unguarded(w, "esp_bt.h", "#if CONFIG_BT_ENABLED", NULL) == 0,
          "вариант: esp_bt.h должен быть под CONFIG_BT_ENABLED");

    /* USB-специфичные обработчики закрыты под !CONFIG_RADEX_VARIANT_USB */
    CHECK(unguarded(w, ".handler = handle_bt_set",
                    "#if !CONFIG_RADEX_VARIANT_USB", NULL) == 0,
          "вариант: handle_bt_set вне USB-ветки");
    CHECK(unguarded(w, ".handler = handle_scan",
                    "#if !CONFIG_RADEX_VARIANT_USB", NULL) == 0,
          "вариант: handle_scan вне USB-ветки");
    CHECK(unguarded(w, ".handler = handle_target }",
                    "#if !CONFIG_RADEX_VARIANT_USB", NULL) == 0,
          "вариант: handle_target } вне USB-ветки");
    CHECK(unguarded(w, ".handler = handle_target_clear",
                    "#if !CONFIG_RADEX_VARIANT_USB", NULL) == 0,
          "вариант: handle_target_clear вне USB-ветки");

    /* BT-заголовки в журнале закрыты под CONFIG_BT_ENABLED */
    CHECK(unguarded(j, "esp_gattc_api.h", "#if CONFIG_BT_ENABLED", NULL) == 0,
          "вариант: esp_gattc_api.h вне BT-защиты");
    CHECK(unguarded(j, "esp_gattc_cb_event_t", "#if CONFIG_BT_ENABLED", NULL) == 0,
          "вариант: esp_gattc_cb_event_t вне BT-защиты");

    /* bleimpl_ в radex_link закрыт либо в USB-ветке, либо в BT-ветке */
    CHECK(unguarded(l, "bleimpl_",
                    "#if !CONFIG_RADEX_VARIANT_USB",
                    "#if CONFIG_RADEX_VARIANT_USB") == 0,
          "вариант: bleimpl_ вне защиты вариантов");

    /* ota_health_beat(OTA_H_LINK) ровно по одной в каждом варианте связи */
    {
        int cnt = 0;
        const char *tmp = l;
        const char *needle = "ota_health_beat(OTA_H_LINK)";
        size_t nlen = strlen(needle);
        while ((tmp = strstr(tmp, needle)) != NULL) {
            cnt++;
            tmp += nlen;
        }
        CHECK(cnt == 2,
              "вариант: ota_health_beat(OTA_H_LINK) должна встречаться 2 раза");
    }

    char *top = slurp("CMakeLists.txt");
    char *mc = slurp("main/CMakeLists.txt");
    { char *ic = body(g, "static void do_install(void)\n{");
      CHECK(has(ic,"ota_image_check_variant(buf, fill,") && has(ic,"radex_variant_desc.variant, NULL, false)"),
            "вариант: GitHub берёт только свой вариант");
    }
    CHECK(has(g,"ota_variant_base(radex_variant_desc.variant)"),
          "вариант: GitHub качает файл своего варианта");
    CHECK(has(o,"ota_image_check_variant(buf, fill,") && has(o,"own, xg,"),
          "вариант: ручная загрузка проверяет метку и crossgrade");
    CHECK(has(o,"radex_link_transport() == RADEX_TRANSPORT_USB);"),
          "вариант: переход на USB проверяет канал USB");
    CHECK(has(o,"section(\".rodata_custom_desc\")"),
          "вариант: метка в описании образа");
    CHECK(has(mc,"\"-u radex_variant_desc\""),
          "вариант: -u radex_variant_desc держит метку");
    CHECK(has(top,"\nproject(radex-gw-idf)") && !has(top,"project(radex-gw-idf-usb)"),
          "вариант: имя проекта общее для обоих вариантов");
}
int main(void)
{
    char *m = slurp("main/main.c"), *w = slurp("main/wifi_manager.c"), *o = slurp("main/ota_update.c");
    char *r = slurp("main/radon_stats.c"), *im = slurp("main/improv_serial.c");
    CHECK(m && w && o && r, "исходники: прочитаны (запуск из каталога firmware-idf)");

    char *cb = body(m, "static void on_time_synced(");
    CHECK(cb != NULL, "NTP: обратный вызов SNTP найден");
    CHECK(cb && !has(cb, "radon_stats") && !has(cb, "fopen") && !has(cb, "nvs_"),
          "NTP: в обратном вызове SNTP (поток tcpip) нет истории и файлов");
    CHECK(cb && !has(cb, "ESP_LOG") && !has(cb, "printf") && !has(cb, "vTaskDelay") && !has(cb, "Take("),
          "NTP: в обратном вызове SNTP нет журнала и ожиданий");
    CHECK(has(cb, "net_time_mark_sntp()") && has(cb, "xTaskNotifyGive(s_ts_task)"),
          "NTP: обратный вызов отмечает время и будит задачу time_sync");
    char *task = body(m, "static void time_sync_task(");
    CHECK(has(task, "radon_stats_rebase(") && has(task, "ts_rb_may_try("), "NTP: перенос истории — в задаче time_sync, с паузой после отказа");
    char *ini = body(m, "static void init_sntp(");
    CHECK(has(ini, "xTaskCreate(time_sync_task") && has(ini, "cfg.sync_cb = on_time_synced"),
          "NTP: задача time_sync создаётся до запуска SNTP");

    char *wh = body(w, "static void wifi_event_handler(");
    CHECK(wh != NULL, "Wi-Fi: обработчик событий найден");
    CHECK(wh && !has(wh, "vTaskDelay") && !has(wh, "Take(") && !has(wh, "Wait"),
          "Wi-Fi: в обработчике цикла событий нет ожиданий (пауза переподключения — таймером)");

    char *rb = body(o, "static void ota_rollback_now(");
    CHECK(rb != NULL, "OTA откат: функция найдена");
    CHECK(rb && !has(rb, "valid_cancel_rollback") && !has(rb, "return"), "OTA откат: работающий образ не подтверждается");
    CHECK(has(rb, "esp_restart();"), "OTA откат: отказ функции IDF — перезагрузка");
    char *bc = body(o, "void ota_boot_check(");
    char *ht = body(o, "static void ota_health_task(");
    CHECK(has(bc, "ota_twdt_panic(true)") && has(ht, "ota_twdt_panic(false)"),
          "OTA сторож: паника на время проверки образа, после подтверждения — выключена");
    char *oh = body(o, "esp_err_t ota_http_handler(httpd_req_t *req)\n{");   /* пароля OTA нет */
    CHECK(oh && has(oh, "ota_gate(s_ota_done, s_pending, ota_sta_ok());") && !has(oh, "Authorization") && !has(oh, "401"),
          "OTA без пароля: приём образа не требует Authorization, состояние платы — через ota_gate (тип тела — проверкой ниже)");
    {   /* тип тела — первым отказом, до проверки состояния платы и до приёма тела */
        /* разбор заголовка (размер буфера, обнуление при ошибке) проверяется запуском: test_ota_check.c, ota_req_type_ok; здесь —
           место вызова в обработчике и то, какой заголовок читает обёртка */
        const char *tk = oh ? strstr(oh, "if (!ota_req_type_ok(ota_ct_get, req)) {") : NULL;
        const char *tg = oh ? strstr(oh, "ota_gate(s_ota_done") : NULL;
        char *cg = body(o, "static int ota_ct_get(");
        CHECK(tk && tg && tk < tg && has(oh, "\"415 Unsupported Media Type\"") && cg && has(cg, "\"Content-Type\", buf, n)"),
              "OTA тип тела: Content-Type читается обёрткой и проверяется (415) до отказов по состоянию и до приёма тела");
    }
    CHECK(has(ht, "ota_health_decide(up, hb, lb, sta);"), "OTA без пароля: подтверждение образа без условия «пароль задан»");
    CHECK(has(o, "bool ota_enabled(void)        { return true; }"), "OTA без пароля: признак ota_enabled в образе — true");

    char *wr = body(r, "static void rs_write_line(");
    CHECK(has(wr, "if (ts < 0) ts_neg_produced(&s_neg);"), "история: строка с относительной меткой учитывается");
    char *op = body(r, "static FILE *rs_rb_open_in(");
    CHECK(has(op, "hist_rb_buffer(f, s_rb_buf)"), "история: файл истории для переноса открывается с крупным буфером");
    char *rl = body(r, "static int radon_stats_rebase_locked(time_t now) {");
    CHECK(has(rl, "hist_rb_run(&RS_RB_IO"), "история: перенос — через hist_rb_run");

    char *ws = slurp("main/web_server.c");
    char *ts = body(ws, "static esp_err_t handle_time_set(httpd_req_t *req) {");
    CHECK(ts != NULL, "время вручную: обработчик POST /api/time найден");
    CHECK(ts && !has(ts, "radon_stats_rebase") && !has(ts, "fopen") && has(ts, "net_time_rebase_kick();"),
          "время вручную: история не переписывается в потоке веб-сервера, задача time_sync разбужена");
    char *kk = body(m, "void net_time_rebase_kick(void)\n{");
    CHECK(has(kk, "xTaskNotifyGive(s_ts_task)") && !has(kk, "radon_stats"), "время вручную: только пробуждение задачи time_sync");
    CHECK(has(task, "if (ota_verify_pending()) {"), "NTP: перенос откладывается, пока образ на проверке после OTA");
    char *rr = body(r, "int radon_stats_rebase(time_t now)\n{");
    CHECK(has(rr, "if (!rs_wr_claim()) {") && has(rr, "rs_wr_release();"), "история: на время переноса раздел занят, точки идут в очередь");
    CHECK(has(rl, "if (!mounted) return HIST_RB_NOFILE;"), "история: раздел не смонтирован — не «занято»");
    char *ad = body(r, "void radon_stats_add(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum)\n{");
    const char *lk = ad ? strstr(ad, "if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {") : NULL;
    CHECK(lk && has(lk, "rs_wr_defer_new("), "история: точка, не дождавшаяся мьютекса, идёт в очередь, а не теряется");
    CHECK(has(op, "FILE *f = fopen(filename, \"r\");\n    if (f && hist_rb_buffer(f, s_rb_buf) != 0) {"),
          "история: буфер задаётся сразу после fopen, отказ — в журнал");
    CHECK(has(r, "{ rs_rb_open_in, rs_rb_patch, rs_rb_yield, rs_rb_begin, rs_rb_end };") && has(body(r, "static void rs_rb_yield(void *ctx)\n{"), "vTaskDelay(1);"),
          "история: перенос уступает ядро");
    char *gc = body(r, "static bool rs_wr_gc(void *c)\n{"), *ck = body(r, "static bool rs_wr_check(void *c)\n{");
    CHECK(has(gc, "rs_wr_wait_ota();") && has(ck, "rs_wr_wait_ota();"), "история: сборка мусора и проверка раздела — после подтверждения образа");
    CHECK(has(body(ws, "static esp_err_t handle_system(httpd_req_t *req)\n{"), "ota_enabled() ?"), "OTA: признак в /api/system");
    char *rn = body(w, "static void wifi_reconnect_now(void)");   /* wifi_manager.c — с CRLF */
    CHECK(has(rn, "esp_timer_start_once(s_reconnect_timer"), "Wi-Fi: отказ esp_wifi_connect — повтор по таймеру");
    char *lv = body(im, "static int improv_log_vprintf(");
    char *sd = body(im, "static void improv_send(uint8_t type, const uint8_t *data, uint8_t len)\n{");
    CHECK(lv && sd && !has(lv, "portMAX_DELAY") && !has(sd, "portMAX_DELAY"), "Improv: замок UART берётся с ограничением времени");

    // перенос на месте (без временного файла), смещение включения в NVS до правок, формат строки 
    char *pt = body(r, "static bool rs_rb_patch(void *ctx, const hist_rb_patch_t *p, int n)\n{");
    CHECK(has(pt, "open(filename, O_RDWR)") && has(pt, "lseek(") && has(pt, "write(") && !has(pt, "O_APPEND") && !has(pt, "O_TRUNC"),
          "история rc8: правка на месте — O_RDWR, lseek, write той же длины, без дописывания и усечения");
    CHECK(rl && !has(rl, "rs_swap_file") && !has(rl, "radon_rebase.csv") && !has(r, "hist_rb_fits"), "история rc8: перенос без временного файла и замены");
    const char *sv = rl ? strstr(rl, "rs_rb_offs_save(tab, nt)") : NULL, *ru = rl ? strstr(rl, "hist_rb_run(") : NULL;
    CHECK(sv && ru && sv < ru, "история rc8: смещение включения пишется в NVS до первой правки");
    CHECK(has(rl, "if (st.sent > 0) radon_stats_bump_generation();"), "история rc8/rc11 (3.1): строки отданы в запись — новое поколение (кеш /api/stats)");
    char *wrw = body(r, "static int rs_wr_write(void *c, hist_wr_item_t *it)\n{");
    CHECK(has(wrw, "rs_boot_off(") && has(wrw, "hist_wr_prepare(it, clk, off + up, up,"), "история rc8: перевод в очереди — тем же смещением включения, что у переноса");
    char *mh = body(r, "static void radon_stats_migrate_header(void)");
    CHECK(has(mh, "RADON_CSV_HEADER6_TXT"), "история rc8: заголовок шести колонок принимается без переписи файла");
    char *cp = body(r, "static int radon_stats_compact_locked(uint32_t raw_days, uint32_t hour_days) {");
    CHECK(has(cp, "if (ts < 0) {") && has(cp, "fputs(RADON_CSV_HEADER, fout);"), "уплотнение rc8: относительные строки не сворачиваются, заголовок канонический");
    char *eb = body(ws, "static esp_err_t handle_export_body(httpd_req_t *req, uint32_t gen0) {");   // opt1 (F3): + gen0
    CHECK(has(eb, "radon_stats_csv_header()"), "экспорт rc8: заголовок прежних версий заменяется каноническим");
    char *ms = body(m, "static void on_measurement(");
    CHECK(has(ms, "radex_usb_dev_clock_epoch(&dev)") && has(ms, "radon_stats_add(time(NULL), dev,"), "T-146: живая точка несёт часы прибора");
    char *aj = slurp("main/radex_archive_job.c");
    int nt8 = 0;
    for (const char *q = aj; q && (q = strstr(q, ", &s_tail);")) != NULL; q++) nt8++;
    CHECK(nt8 == 7 && has(aj, "s_tail = (hist_tail_t){ true, offset - (radex_s2000_epoch(x.hdr_dclk)"),
          "T-146: строки архива — с часами прибора и tsrc a во всех семи записях");
    char *hs = body(r, "int radon_stats_hist_store(radon_arch_row_t *rows, uint32_t n)\n{");
    CHECK(has(hs, "{ false, 0, \"j\" }") && has(hs, "&expect, &tl)") && has(hs, "&hs, &tl)") && has(hs, "&ts, &tl)"), "T-146: строки журнала — tsrc j");
    char *im2 = body(r, "bool radon_stats_import_line(const char *line)");
    CHECK(has(im2, "hist_tag_import(row.src"), "T-146: импорт обезличивает метки p/r чужого файла");
    const char *g9_v = pt ? strstr(pt, "hist_rb_verify(") : NULL, *g9_w = pt ? strstr(pt, "write(fd, p[i].text") : NULL;
    CHECK(g9_v && g9_w && g9_v < g9_w, "правка rc9: диск сверяется (hist_rb_verify) до записи правки");
    char *g9_in = body(r, "bool radon_stats_init(void) {");
    const char *g9_mr = g9_in ? strstr(g9_in, "rs_mrg_recover();") : NULL, *g9_rb = g9_in ? strstr(g9_in, "rs_rb_recover_boot();") : NULL, *g9_fp = g9_in ? strstr(g9_in, "fopen(filename, \"r\")") : NULL;
    CHECK(g9_mr && g9_rb && g9_fp && g9_rb < g9_mr && g9_mr < g9_fp, "восстановление rc9/rc11 (П-5): проверка после обрыва правки — до возврата слияния и до первого чтения истории");
    CHECK(has(g9_in, "for (int k = 0; k < 16 && hist_rb_off_find(tb, ntb, s_boot_id); k++) s_boot_id = esp_random();"), "включение rc9: номер выбирается заново, пока совпадает с таблицей NVS");
    const char *g9_os = rl ? strstr(rl, "if (ost < 0) {") : NULL;
    const char *g9_ru = rl ? strstr(rl, "hist_rb_run(") : NULL;
    CHECK(has(rl, "hist_rb_off_state(tab, nt, s_boot_id, off)") && g9_os && g9_ru && g9_os < g9_ru && has(g9_os, "return HIST_RB_FAIL;"), "включение rc9: номер в таблице с другим смещением — перенос не идёт");
    char *g9_th = body(r, "static void radon_stats_add_locked(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum) {");
    CHECK(has(g9_th, "bool rerr = ferror(f_in) != 0;") && has(g9_th, "werr = werr || rerr;"), "прореживание rc9: ошибка чтения — история не подменяется");
    const char *g9_fe = cp ? strstr(cp, "bool rerr = ferror(fin) != 0;") : NULL;
    const char *g9_sw = cp ? strstr(cp, "rs_swap_file(") : NULL;
    CHECK(g9_fe && g9_sw && g9_fe < g9_sw && has(g9_fe, "if (rerr) {"), "уплотнение rc9: ошибка чтения — история не подменяется");
    char *g9_wr = body(r, "static void radon_csv_write_row(FILE *f, const radon_row_t *r, unsigned w)");
    char *g9_ap = body(r, "static bool rs_append_rows(const char *path, const radon_arch_row_t *rows, uint32_t n, const hist_tail_t *tl)\n{");
    CHECK(has(g9_wr, "if (!hist_row_fmt_fit(") && has(g9_ap, "if (!hist_row_fmt_fit(") && !has(g9_wr, "hist_row_fmt(b") && !has(g9_ap, "hist_row_fmt(b"), "строка rc9: длинная строка истории не пишется обрезанной (hist_row_fmt_fit в обоих местах записи)");
    const char *g9_neg = cp ? strstr(cp, "if (ts < 0) {") : NULL;
    const char *g9_m0 = cp ? strstr(cp, "if (new_mode == 0) {") : NULL;
    const char *g9_m0put = g9_m0 ? strstr(g9_m0, "fprintf(fout, \"%s\", line);") : NULL;
    const char *g9_m0grp = g9_m0 ? strstr(g9_m0, "write_group(") : NULL;
    CHECK(g9_m0put && g9_m0grp && g9_m0grp < g9_m0put, "уплотнение rc9: накопленная группа закрывается раньше строки, что пишется как есть (режим 0)");
    // строка ts<0 не рвёт группу: в своей ветке группу не пишет, а запоминает диапазон;
    // после каждой из трёх записей группы — копия строк ts<0 (rs_cpt_neg); ошибка копии — как ошибка чтения
    const char *g10_age = g9_neg ? strstr(g9_neg, "int age_days") : NULL;
    const char *g10_keep = g9_neg ? strstr(g9_neg, "if (grp_key != -1) {   /* rc10 (P3-1)") : NULL;
    const char *g10_def = g9_neg ? strstr(g9_neg, "if (!hist_neg_defer(&def_from, &def_to, at, ftell(fin))) cerr = true;") : NULL;
    const char *g10_wg = g9_neg ? strstr(g9_neg, "write_group(") : NULL;
    int g10_ncp = 0;
    for (const char *q = cp; q && (q = strstr(q, "total_out += rs_cpt_neg(fin, fout, &def_from, def_to, &cerr);")) != NULL; q++) g10_ncp++;
    CHECK(g10_age && g10_keep && g10_keep < g10_age && g10_def && g10_def < g10_age && g10_wg && g10_wg > g10_age
          && g10_ncp == 3 && has(cp, "rerr = rerr || cerr;"),
          "уплотнение rc10: строка с отрицательной меткой не рвёт группу, копируется после каждой записи группы, ошибка копии — как ошибка чтения");
    char *g9_bg = body(r, "static int rs_rb_begin(void *ctx)\n{");
    CHECK(has(g9_bg, "    if (b < 0)\n") && has(g9_bg, "    return b;\n}"), "отметка rc9/rc12: отказ NVS — правки не пишутся (begin возвращает -1 от hist_rb_mark_up)");
    CHECK(has(g9_wr, "if (cut) ESP_LOGW(") && has(g9_ap, "if (cut) ESP_LOGW("),
          "строка rc10: укороченная строка (без хвоста) — строка журнала в обоих местах записи");
    CHECK(has(g9_bg, "int b = hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL);"),
          "отметка rc10/rc11: уже стоящая отметка не переписывается в NVS и не своя — проход её не снимает (П-2)");
    char *g10_rv = body(r, "static int rs_rec_verify(void *ctx)\n{");
    char *g10_rb = body(r, "static int rs_rb_recover_boot(void)\n{");
    CHECK(has(g10_rv, "if (fd < 0) return errno == ENOENT ? -1 : -2;") && has(g10_rv, "if (!b) { close(fd); return -2; }")
          && has(g10_rb, "if (r == HIST_RB_REC_UNCHECKED)"),
          "восстановление rc10: «нет файла» только по ENOENT, нехватка памяти — «не проверить», исход — в журнал");
    const char *g11_un = g9_in ? strstr(g9_in, "if (act == HIST_START_CREATE) {") : NULL;
    const char *g11_w = g9_in ? strstr(g9_in, "f = fopen(filename, \"w\");") : NULL;
    const char *g12_ke = g9_in ? strstr(g9_in, "} else if (act == HIST_START_KEEP_ERR) {") : NULL;
    const char *g12_or = g9_in ? strstr(g9_in, "FILE *f = fopen(filename, \"r\");\n    if (!f) {\n        int open_err = errno;") : NULL;
    const char *g12_hs = g9_in ? strstr(g9_in, "int act = hist_start_missing(open_err, rb_rec, recover_bad != 0 || !rs_main_create_allowed());") : NULL;
    CHECK(g12_or && g12_hs && g11_un && g11_w && g12_ke && g12_or < g12_hs && g12_hs < g11_un && g11_un < g11_w && g11_w < g12_ke,
          "старт rc11/rc12 (П-1, П-7): errno сразу после fopen, пустой файл — только при исходе CREATE (ENOENT, отметка проверена, копий нет)");
    char *g11_sn = body(r, "static void rs_rec_seen(void *ctx)\n{");
    CHECK(has(g11_sn, "rs_rb_dirty_put(2)") && has(r, "{ rs_rec_dirty, rs_rec_verify, rs_rec_fsck, rs_rec_clear, rs_rec_seen };")
          && has(g10_rb, "else if (r == HIST_RB_REC_NOFILE)"),
          "восстановление rc11 (П-3): уровень отметки «файл был» пишется в NVS, исход «файла нет» — своей строкой журнала");
    char *g11_ot = body(r, "static bool rs_ota_refuse(const char *what)\n{");
    CHECK(has(g11_ot, "if (!ota_verify_pending()) return false;"), "OTA rc11 (3.4): отказ долгой перезаписи — по проверке образа");
    CHECK(has(g9_th, "if (thin > 0 && rs_ota_refuse(\"прореживание\")) thin = 0;"), "OTA rc11 (3.4): прореживание откладывается");
    CHECK(has(body(r, "int radon_stats_compact(uint32_t raw_days, uint32_t hour_days)\n{"), "if (rs_ota_refuse(\"уплотнение\")) return -1;"),
          "OTA rc11 (3.4): уплотнение — отказ");
    CHECK(has(body(r, "bool radon_stats_import_begin(void)\n{"), "if (rs_ota_refuse(\"импорт\")) return false;"), "OTA rc11 (3.4): импорт — отказ");
    CHECK(has(body(r, "int radon_stats_hist_merge(const char *path,"), "if (rs_ota_refuse(\"слияние истории\")) return HIST_ERR_OTA;"),
          "OTA rc11 (3.4): слияние архива и журнала — отказ");
    char *g11_wr = body(ws, "static bool web_ota_refuse(httpd_req_t *req, const char *what)\n{");
    CHECK(has(g11_wr, "if (!ota_verify_pending()) return false;") && has(g11_wr, "\"503 Service Unavailable\""),
          "веб rc11: 503 — пока образ на проверке после OTA");
    CHECK(has(body(ws, "static esp_err_t handle_reboot(httpd_req_t *req) {"), "if (web_ota_refuse(req, \"перезагрузка\")) return ESP_OK;"),
          "веб rc11 (rc7 P2-3): перезагрузка — 503 в окне проверки образа");
    CHECK(has(body(ws, "static esp_err_t handle_compact(httpd_req_t *req) {"), "if (web_ota_refuse(req, \"уплотнение\")) return ESP_OK;"),
          "веб rc11 (3.4): уплотнение — 503");
    CHECK(has(body(ws, "static esp_err_t handle_archive_start(httpd_req_t *req)\n{"), "if (web_ota_refuse(req, \"загрузка архива\")) return ESP_OK;"),
          "веб rc11 (3.4): загрузка архива — 503");
    CHECK(has(body(ws, "static esp_err_t handle_journal_save(httpd_req_t *req) {"), "if (web_ota_refuse(req, \"сохранение журнала\")) return ESP_OK;"),
          "веб rc11 (3.4): сохранение журнала — 503");
    CHECK(has(body(ws, "static esp_err_t handle_history_import_body(httpd_req_t *req)\n{"), "if (web_ota_refuse(req, \"импорт\")) return ESP_OK;"),
          "веб rc11 (3.4): импорт — 503");
    char *g12_lv = body(r, "static int rs_rb_dirty_level(void)\n{");
    CHECK(has(g12_lv, "(e == ESP_ERR_NVS_NOT_FOUND ? HIST_RB_NVS_NONE : HIST_RB_NVS_ERR)") && has(g12_lv, "int lv = hist_rb_level(rc, v);")
          && has(g12_lv, "return lv;"),
          "отметка rc12 (П-2): уровень NVS — «нет ключа» отдельно от ошибки чтения, значение не сводится к 0/1");
    char *g12_me = body(r, "static void rs_rb_mark_read_error(const char *what)\n{");
    CHECK(has(g12_me, "if (hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL) < 0)") && !has(g12_me, "rs_rb_dirty_put("),
          "отметка rc12 (П-3): ошибка чтения во время работы ставит отметку через hist_rb_mark_up — уровень 2 не понижается");
    CHECK(has(g10_rb, "if (r == HIST_RB_REC_NOMARK) {"), "восстановление rc12 (П-2): уровень отметки не прочитан — своя строка журнала");
    int g12_n7 = 0, g12_n5 = 0;
    for (const char *q = g11_ot; q && (q = strstr(q, "return ")) != NULL; q++) g12_n7++;
    for (const char *q = g11_wr; q && (q = strstr(q, "return ")) != NULL; q++) g12_n5++;
    size_t g12_l7 = g11_ot ? strlen(g11_ot) : 0, g12_l5 = g11_wr ? strlen(g11_wr) : 0;
    CHECK(g12_n7 == 2 && g12_l7 > 18 && strcmp(g11_ot + g12_l7 - 18, "    return true;\n}") == 0,
          "OTA rc12 (O7): rs_ota_refuse в окне возвращает true (последняя строка), других выходов, кроме «не окно», нет");
    CHECK(g12_n5 == 2 && g12_l5 > 18 && strcmp(g11_wr + g12_l5 - 18, "    return true;\n}") == 0
          && strstr(g11_wr, "httpd_resp_send") < strstr(g11_wr, "    return true;\n}"),
          "веб rc12 (O5): web_ota_refuse после 503 возвращает true — обработчик останавливается");
    char *g12_rb = body(ws, "static esp_err_t handle_reboot(httpd_req_t *req) {");
    const char *g12_rr = g12_rb ? strstr(g12_rb, "if (web_ota_refuse(req, \"перезагрузка\")) return ESP_OK;") : NULL;
    const char *g12_tc = g12_rb ? strstr(g12_rb, "esp_timer_create(") : NULL, *g12_ts = g12_rb ? strstr(g12_rb, "esp_timer_start_once(") : NULL;
    CHECK(g12_tc && g12_ts && (!g12_rr || (g12_rr < g12_tc && g12_rr < g12_ts)),
          "веб rc12 (O1): отказ перезагрузки — раньше создания и запуска таймера");
    char *g12_ib = body(ws, "static esp_err_t handle_history_import_body(httpd_req_t *req)\n{");
    const char *g12_ir = g12_ib ? strstr(g12_ib, "if (web_ota_refuse(req, \"импорт\")) return ESP_OK;") : NULL;
    const char *g12_ip = g12_ib ? strstr(g12_ib, "radon_stats_import_begin(") : NULL, *g12_iv = g12_ib ? strstr(g12_ib, "httpd_req_recv(") : NULL;
    CHECK(g12_ip && g12_iv && (!g12_ir || (g12_ir < g12_ip && g12_ir < g12_iv)),
          "веб rc12 (O8): отказ импорта — раньше начала импорта и чтения тела");
    const char *g12_tr = g9_th ? strstr(g9_th, "if (thin > 0 && rs_ota_refuse(\"прореживание\")) thin = 0;") : NULL;
    const char *g12_tf = g9_th ? strstr(g9_th, "FILE *f_in = fopen(filename, \"r\");") : NULL;
    CHECK(g12_tf && (!g12_tr || g12_tr < g12_tf), "OTA rc12 (O6): прореживание откладывается раньше, чем открыт файл для него");
    char *g12_cw = body(ws, "static esp_err_t handle_compact(httpd_req_t *req) {");
    char *g12_aw = body(ws, "static esp_err_t handle_archive_start(httpd_req_t *req)\n{");
    char *g12_jw = body(ws, "static esp_err_t handle_journal_save(httpd_req_t *req) {");
    const char *g12_c1 = g12_cw ? strstr(g12_cw, "web_ota_refuse(") : NULL, *g12_c2 = g12_cw ? strstr(g12_cw, "radon_stats_compact(") : NULL;
    const char *g12_a1 = g12_aw ? strstr(g12_aw, "web_ota_refuse(") : NULL, *g12_a2 = g12_aw ? strstr(g12_aw, "radex_archive_request(") : NULL;
    const char *g12_j1 = g12_jw ? strstr(g12_jw, "web_ota_refuse(") : NULL, *g12_j2 = g12_jw ? strstr(g12_jw, "radon_stats_journal_save(") : NULL;
    CHECK(g12_c2 && g12_a2 && g12_j2 && (!g12_c1 || g12_c1 < g12_c2) && (!g12_a1 || g12_a1 < g12_a2) && (!g12_j1 || g12_j1 < g12_j2),
          "веб rc12: 503 раньше работы — уплотнение, загрузка архива, сохранение журнала");
    char *g12_cr = body(r, "int radon_stats_compact(uint32_t raw_days, uint32_t hour_days)\n{");
    char *g12_ib2 = body(r, "bool radon_stats_import_begin(void)\n{");
    char *g12_hm = body(r, "int radon_stats_hist_merge(const char *path,");
    const char *g12_r1 = g12_cr ? strstr(g12_cr, "rs_ota_refuse(") : NULL, *g12_r2 = g12_cr ? strstr(g12_cr, "radon_stats_lock(") : NULL;
    const char *g12_r3 = g12_ib2 ? strstr(g12_ib2, "rs_ota_refuse(") : NULL, *g12_r4 = g12_ib2 ? strstr(g12_ib2, "fopen(import_tmp") : NULL;
    const char *g12_r5 = g12_hm ? strstr(g12_hm, "rs_ota_refuse(") : NULL, *g12_r6 = g12_hm ? strstr(g12_hm, "heap_caps_calloc(") : NULL;
    CHECK(g12_r2 && g12_r4 && g12_r6 && (!g12_r1 || g12_r1 < g12_r2) && (!g12_r3 || g12_r3 < g12_r4) && (!g12_r5 || g12_r5 < g12_r6),
          "OTA rc12: отказ раньше работы — уплотнение, импорт, слияние истории");
    char *i3_tl = body(r, "static int radon_stats_tests_list_json_locked(char *buf, size_t len) {");
    CHECK(i3_tl && strstr(i3_tl, "? rs_agg_get(mfrom > 0 ? mfrom : (time_t)s_dev_start, 0) : NULL;") &&
          strstr(i3_tl, "hist_agg_test_counts(ag, is_active, &fc,"),
          "issue #3: числа идущего замера в списке — из агрегата истории (окно заключения), не из файла-снимка");
    char *c1h = slurp("main/radon_stats.h");
    CHECK(c1h && !has(c1h, "radon_stats_period(") && !has(c1h, "radon_stats_assess(") && !has(r, "radon_stats_period(") &&
          !has(r, "radon_stats_assess("), "opt1 (C1): radon_stats_period и radon_stats_assess удалены (вызовов не было)");
    char *c2p = body(ws, "static void ws_assess_params("), *c2s = body(ws, "static esp_err_t handle_stats(httpd_req_t *req)");
    char *c2a = body(ws, "static esp_err_t handle_assess(httpd_req_t *req)");
    CHECK(has(c2p, "int32_t crl = 200;") && has(c2p, "int32_t ud = 30;") && has(c2p, "int8_t restr = 0;") &&
          has(c2p, "nvs_open(\"radon\", NVS_READONLY, &h)") && has(c2p, "nvs_get_i32(h, \"crl\", &crl)") &&
          has(c2p, "nvs_get_i32(h, \"ud\", &ud)") && has(c2p, "nvs_get_i8(h, \"restr\", &restr)") && has(c2p, "nvs_close(h)"),
          "opt1 (C2): параметры оценки — дефолты 200/30/0 и прежние ключи NVS");
    CHECK(has(c2s, "ws_assess_params(&crl, &ud, &restr)") && has(c2a, "ws_assess_params(&crl, &ud, &restr)") &&
          !has(c2s, "nvs_open") && !has(c2a, "nvs_open"), "opt1 (C2): /api/stats и /api/assess читают параметры одной функцией");
    char *c3f = body(r, "static bool rs_fix_tail(const char *path)"), *c3l = body(r, "static bool rs_last_row(const char *path, int64_t *ts, float *v)\n{");
    CHECK(has(c3f, "hist_tail_read(path, buf, sizeof(buf), &want, &size)") && has(c3f, "if (r == 0) return true;") &&
          has(c3f, "if (r < 0) return false;") && has(c3l, "hist_tail_read(path, buf, sizeof(buf), &want, &size) != 1) return false;"),
          "opt1 (C3): хвост — общее чтение; нет файла: починка «нечего», последняя строка «нет»; ошибка — отказ обоих");
    char *f3b = body(ws, "static esp_err_t handle_export_body(httpd_req_t *req, uint32_t gen0) {");
    const char *f3s = f3b ? strstr(f3b, "hist_export_stream(") : NULL, *f3e = f3b ? strstr(f3b, "if (r != 0) {") : NULL;
    const char *f3g = f3b ? strstr(f3b, "radon_stats_generation() != gen0") : NULL, *f3t = f3b ? strstr(f3b, "httpd_resp_send_chunk(req, NULL, 0)") : NULL;
    CHECK(f3s && f3e && f3g && f3t && f3s < f3e && f3e < f3t && f3g < f3t, "opt1 (F3): выгрузка — ошибка потока и смена поколения обрывают ответ ДО завершающего чанка");
    char *f2b = body(ws, "static esp_err_t handle_history_range_body(httpd_req_t *req, uint32_t gen0)\n{");
    const char *f2e = f2b ? strstr(f2b, "hist_range_emit(") : NULL, *f2g = f2b ? strstr(f2b, "radon_stats_generation() != gen0") : NULL;
    const char *f2t = f2b ? strstr(f2b, "hist_range_tail(") : NULL, *f2z = f2b ? strstr(f2b, "httpd_resp_send_chunk(req, NULL, 0)") : NULL;
    CHECK(f2e && f2g && f2t && f2z && f2e < f2g && f2g < f2t && f2t < f2z && has(f2b, "if (sent < 0) {"),
          "opt1 (F2): график — точки пачками; отказ отправки и смена поколения обрывают ответ до закрытия JSON");
    {   /* Э1: журнал radexlog */
        char *om = body(m, "static void on_measurement(");
        const char *xa = om ? strstr(om, "xlog_add_live(") : NULL, *ra = om ? strstr(om, "radon_stats_add(") : NULL;
        CHECK(xa && ra && xa < ra, "Э1: в on_measurement xlog_add_live стоит раньше radon_stats_add");
        char *xc = slurp("main/xlog.c");
        int ns = 0, nb = 0;
        for (const char *q = xc; q && (q = strstr(q, "nvs_set")) != NULL; q++) ns++;
        for (const char *q = xc; q && (q = strstr(q, "nvs_set_u16(h, \"boot\"")) != NULL; q++) nb++;
        int nx = 0;   /* Э2.3: счётчик переформатирований xl_rst (только USB) */
        for (const char *q = xc; q && (q = strstr(q, "nvs_set_u32(h, \"xl_rst\"")) != NULL; q++) nx++;
        CHECK(xc && !has(xc, "fopen") && !has(xc, "\"/data") && ns == nb + nx && nb >= 1 && nx <= 1,
              "Э1/Э2: в xlog.c нет fopen и \"/data\", nvs_set — только ключи boot и xl_rst");
        CHECK(!has(r, "xlog_"), "Э1: radon_stats.c не зовёт xlog_ (журнал не зависит от SPIFFS-модуля)");
        CHECK(!has(m, "xlog_probe_run("), "Э1: диагностика Э0 (полное чтение областей) из запуска убрана");
    }
    t_variant();
    printf("test_src_gate: %d fail(s)\n", fails);
    return fails;
}
