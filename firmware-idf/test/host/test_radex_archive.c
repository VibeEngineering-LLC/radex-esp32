// хост-тест полной загрузки архива прибора по USB на СИНТЕТИКЕ большого объёма. Модель прибора собирает
// кадры в формате: запись 22 байта (u16 сессия, u16 номер, u32 время, f32 сырая ОА, f32 скользящее,
// u32 T x10, u8 RH, u8 флаги), страница = u32 длина 484 + записи + заполнитель 0xFF, заголовок = u32 длина 486 + u16
// сквозной индекс + u16 текущая сессия + сессии по 18 байт от новой к старой (у самой старой prev = 0xFFFF).
// Разбор идёт НАСТОЯЩИМИ radex_parse_arch_hdr / radex_parse_arch_page — как в прошивке. Порча потока (пропуск страницы,
// dубль, чужая сессия, порядок, потеря записи) обязана быть обнаружена; на исправном потоке — ноль срабатываний.
#include "radex_archive.h"
#include "hist_space.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

#define MAXS 300
typedef struct {
    int      n_sess;
    uint32_t count[MAXS];   // записей в сессии s (s = 0 — самая старая)
    uint32_t start[MAXS];   // сквозной индекс первой записи сессии
    uint32_t total;
    int32_t  pos;           // сквозной индекс следующей записи, которую отдаст page()
    int      pages, seeks, hdrs;
    int      fail_page_at, skip_page_at, dup_page_at, wrong_sess_at, swap_at, lose_one_at;
    int      drop_oldest, stale_first, stale_always, cancel_at, bad_sum;
    bool     fresh_seek;
    int      view_from;     // с какого по счёту запроса заголовка он показан «глазами» сессии view_sess (0 — всегда полный)
    int      view_sess;
    uint32_t progress_calls, last_read;
} sim_t;

static void dev_init(sim_t *d, const uint32_t *counts, int n)
{
    memset(d, 0, sizeof(*d));
    d->n_sess = n;
    uint32_t acc = 0;
    for (int s = 0; s < n; s++) {
        d->count[s] = counts[s];
        d->start[s] = acc;
        acc += counts[s];
    }
    d->total = acc;
}

static void loc(const sim_t *d, uint32_t g, int *s, uint32_t *idx)
{
    int found = 0;
    for (int i = d->n_sess - 1; i >= 0; i--) {
        if (d->count[i] > 0 && d->start[i] <= g) { found = i; break; }
    }
    *s = found;
    *idx = g - d->start[found] + 1;
}

#define T0 843000000u
static uint32_t rec_time(uint32_t g, int s) { return T0 + g * 600u + (uint32_t)s * 7200u; }
static float    rec_v(uint32_t g)           { return 50.0f + (float)(g % 200u) * 0.5f; }
static float    rec_raw(uint32_t g)         { return rec_v(g) + 20.0f; }

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void putf(uint8_t *p, float f)     { uint32_t u; memcpy(&u, &f, 4); put32(p, u); }

static void make_rec(const sim_t *d, uint32_t g, uint8_t *p, int wrong_sess)
{
    int s;
    uint32_t idx;
    loc(d, g, &s, &idx);
    put16(p, (uint16_t)(wrong_sess ? s + 1 : s));
    put16(p + 2, (uint16_t)idx);
    put32(p + 4, rec_time(g, s));
    putf(p + 8, rec_raw(g));
    putf(p + 12, rec_v(g));
    put32(p + 16, 200u + g % 50u);
    p[20] = (uint8_t)(30u + g % 40u);
    p[21] = 0x10;
}

static bool io_header(void *c, radex_arch_hdr_t *h)
{
    sim_t *d = c;
    d->hdrs++;
    uint8_t res[4 + 486];
    memset(res, 0xFF, sizeof(res));
    put32(res, 486u);
    uint8_t *b = res + 4;
    int top = d->n_sess - 1;   // самая новая сессия, показанная в заголовке
    if (d->view_from > 0 && d->hdrs >= d->view_from) top = d->view_sess;
    uint32_t eff_total = d->start[top] + d->count[top];
    put16(b, (uint16_t)(eff_total - 1u));
    put16(b + 2, (uint16_t)top);
    int listed = 0;
    for (int s = top; s >= 0 && listed < 26; s--, listed++) {
        uint8_t *e = b + 4 + listed * 18;
        uint32_t cnt = d->count[s] + ((d->bad_sum && listed == 0) ? 1u : 0u);
        put16(e, (uint16_t)cnt);
        uint32_t last_g = d->count[s] ? d->start[s] + d->count[s] - 1u : 0u;
        put32(e + 2, d->count[s] ? rec_time(last_g, s) : 0u);
        putf(e + 6, 80.0f);
        putf(e + 10, 5.0f);
        if (s == 0) {
            put16(e + 14, 0xFFFF);
            put16(e + 16, 0xFFFF);
        } else {
            put16(e + 14, (uint16_t)(d->start[s] - 1u));
            put16(e + 16, (uint16_t)(s - 1));
        }
    }
    return radex_parse_arch_hdr(res, sizeof(res), h);
}

static bool io_seek(void *c, uint16_t g)
{
    sim_t *d = c;
    d->seeks++;
    d->pos = g;
    d->fresh_seek = true;
    return true;
}

static int io_page(void *c, radex_arch_rec_t *out, int max)
{
    sim_t *d = c;
    d->pages++;
    if (d->fail_page_at == d->pages) return -1;
    static uint8_t res[4 + 484];
    memset(res, 0xFF, sizeof(res));
    put32(res, 484u);
    if (d->skip_page_at == d->pages) d->pos -= 22;
    int32_t base = d->pos;
    bool stale = false;
    if (d->stale_always || (d->stale_first && d->fresh_seek)) {
        base = d->pos - 22;
        stale = true;
        d->stale_first = 0;
    }
    if (d->dup_page_at == d->pages) base = d->pos + 22;
    d->fresh_seek = false;
    int k = 0;
    for (int i = 0; i < 22; i++) {
        int32_t g = base - i;
        if (g < 0) break;
        if (d->drop_oldest && g == 0) break;
        if (d->lose_one_at == d->pages && i == 5) continue;
        make_rec(d, (uint32_t)g, res + 4 + k * 22, d->wrong_sess_at == d->pages && i == 2);
        k++;
    }
    if (d->swap_at == d->pages && k > 4) {
        uint8_t tmp[22];
        memcpy(tmp, res + 4 + 3 * 22, 22);
        memcpy(res + 4 + 3 * 22, res + 4 + 4 * 22, 22);
        memcpy(res + 4 + 4 * 22, tmp, 22);
    }
    if (!stale) d->pos = base - 22;
    return radex_parse_arch_page(res, sizeof(res), out, max);
}

static bool io_cancel(void *c)
{
    sim_t *d = c;
    return d->cancel_at > 0 && d->pages >= d->cancel_at;
}

static void io_progress(void *c, uint32_t r, uint32_t w)
{
    sim_t *d = c;
    (void)w;
    d->progress_calls++;
    d->last_read = r;
}

static const radex_arch_io_t IO = { io_header, io_seek, io_page, io_cancel, io_progress };

static radex_arch_hdr_t H;
static radex_arch_pt_t *PTS;

static int run(sim_t *d, uint32_t want_max, uint32_t cap, radex_arch_info_t *info)
{
    d->pos = 12345;   // «прошлая» позиция указателя прибора — не последняя запись
    return radex_arch_read_all(&IO, d, &H, PTS, cap, want_max, info);
}

// Каждая прочитанная запись — ровно то, что лежит в модели по сквозному индексу (новейшая первой).
static bool verify(const sim_t *d, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t g = d->total - 1u - i;
        int s;
        uint32_t idx;
        loc(d, g, &s, &idx);
        if (PTS[i].t != rec_time(g, s) || PTS[i].t10 != (int16_t)(200u + g % 50u) ||
            PTS[i].rh != (uint8_t)(30u + g % 40u) || PTS[i].skip != 0) return false;
    }
    return true;
}

static uint32_t pages_for(uint32_t n) { return (n + 21u) / 22u; }

static void t_big(const char *name, const uint32_t *counts, int ns, bool chain_ok_expected)
{
    sim_t d;
    radex_arch_info_t info;
    char m[160];
    dev_init(&d, counts, ns);
    int rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
    snprintf(m, sizeof(m), "%s: прочитано %u записей, код OK", name, (unsigned)d.total);
    CHECK(rc == RADEX_ARCH_OK && info.read == d.total && info.total == d.total, m);
    snprintf(m, sizeof(m), "%s: каждая запись совпала с моделью, порядок новейшая-первой", name);
    CHECK(verify(&d, info.read), m);
    snprintf(m, sizeof(m), "%s: страниц %u = ceil(N/22), повторов 0, один 0x0C05, один заголовок", name, (unsigned)info.pages);
    CHECK(info.pages == pages_for(d.total) && info.reseeks == 0 && d.seeks == 1 && d.hdrs == 1, m);
    snprintf(m, sizeof(m), "%s: список сессий %s (сессий в заголовке %u)", name, chain_ok_expected ? "полный" : "усечён на 26", (unsigned)info.n_sess);
    CHECK(info.chain_ok == chain_ok_expected && info.n_sess == (ns > 26 ? 26 : ns), m);
    snprintf(m, sizeof(m), "%s: прогресс вызывался после каждой страницы, последний = N", name);
    CHECK(d.progress_calls == info.pages && d.last_read == d.total, m);
}

static int expect_rc(const char *name, sim_t *d, int want_rc)
{
    radex_arch_info_t info;
    char m[160];
    int rc = run(d, 0, RADEX_ARCH_MAX_RECORDS, &info);
    snprintf(m, sizeof(m), "%s: код %d (ожидался %d), прочитано %u", name, rc, want_rc, (unsigned)info.read);
    CHECK(rc == want_rc, m);
    return rc;
}

int main(void)
{
    PTS = malloc(RADEX_ARCH_MAX_RECORDS * sizeof(radex_arch_pt_t));
    if (!PTS) { printf("FAIL: нет памяти\n"); return 1; }
    CHECK(sizeof(radex_arch_pt_t) == 20, "запись буфера — 20 байт (oa и avg раздельно; Э2: +idx, sess, dflags для ключа синхронизации)");

    // 1. Большие объёмы: год записей раз в 10 минут = 52 560
    static uint32_t c1[1] = { 52560 };
    t_big("одна сессия 52560", c1, 1, true);
    static uint32_t c20[20];
    for (int i = 0; i < 20; i++) c20[i] = 2628;
    t_big("20 сессий по 2628 (52560)", c20, 20, true);
    static uint32_t c26[26];
    for (int i = 0; i < 26; i++) c26[i] = 2000 + (uint32_t)i;
    t_big("ровно 26 сессий (предел списка сессий в заголовке)", c26, 26, true);
    static uint32_t c40[40];
    for (int i = 0; i < 40; i++) c40[i] = 1314;
    t_big("40 сессий по 1314 (52560): 26 в заголовке, остальные — по цепочке", c40, 40, false);
    static uint32_t c65k[3] = { 30000, 20000, 15536 };
    t_big("65536 записей — предел сквозного индекса", c65k, 3, true);
    static uint32_t cmix[8] = { 5, 0, 3, 0, 0, 7, 22, 1 };
    t_big("пустые сессии и границы страниц", cmix, 8, true);
    static uint32_t c22[2] = { 22, 44 };
    t_big("кратно странице", c22, 2, true);

    // 2. Ограничение «последние N»
    {
        sim_t d;
        radex_arch_info_t info;
        dev_init(&d, c20, 20);
        int rc = run(&d, 1000, RADEX_ARCH_MAX_RECORDS, &info);
        CHECK(rc == RADEX_ARCH_OK && info.read == 1000 && info.want == 1000 && info.total == 52560, "want_max 1000: прочитано 1000 новейших, всего 52560");
        CHECK(info.pages == pages_for(1000) && verify(&d, 1000), "want_max 1000: 46 страниц, записи верны");
        dev_init(&d, c20, 20);
        rc = run(&d, 0, 1000, &info);
        CHECK(rc == RADEX_ARCH_ERR_CAP && d.pages == 0, "буфер меньше нужного — отказ до чтения страниц");
    }

    // 2a. Случай платы 19.09 (replace): в приборе 408 записей, две сессии 264 + 144; второй запрос заголовка показал только
    // старшую сессию (264). Старый путь (read_all перечитывает заголовок) прочитал 264 и заменил info.total — проверка
    // «прочитано == заявлено» прошла бы. Теперь: чтение по первому заголовку, проверка против его total.
    {
        static uint32_t c2s[2] = { 264, 144 };
        sim_t d;
        radex_arch_info_t info, i0;
        dev_init(&d, c2s, 2);
        d.view_from = 2;
        d.view_sess = 0;
        int rc = radex_arch_header(&IO, &d, &H, &i0);
        CHECK(rc == RADEX_ARCH_OK && i0.total == 408 && i0.n_sess == 2 && i0.chain_ok, "две сессии 264+144: первый заголовок — 408 записей, 2 сессии");
        d.pos = 12345;
        rc = radex_arch_read_all(&IO, &d, &H, PTS, RADEX_ARCH_MAX_RECORDS, 0, &info);
        CHECK(rc == RADEX_ARCH_OK && info.read == 264 && info.total == 264 && d.hdrs == 2 && info.pages == 12,
              "воспроизведение: read_all со вторым заголовком читает 264 записи (12 страниц) и подменяет total — как на плате");
        CHECK(radex_arch_replace_check(PTS, info.read, &info, i0.total) == RADEX_ARCH_ERR_PARTIAL,
              "замена: 264 из 408 (total перезаписан вторым заголовком) — отказ PARTIAL по total первого заголовка");
        dev_init(&d, c2s, 2);
        d.view_from = 2;
        d.view_sess = 0;
        rc = radex_arch_header(&IO, &d, &H, &i0);
        d.pos = 12345;
        rc = rc == RADEX_ARCH_OK ? radex_arch_read_body(&IO, &d, &H, PTS, i0.total, 0, &i0) : rc;
        CHECK(rc == RADEX_ARCH_OK && i0.read == 408 && i0.total == 408 && d.hdrs == 1 && d.seeks == 1 && verify(&d, 408),
              "чтение по первому заголовку: обе сессии, 408 записей, второго заголовка нет, записи совпали с моделью");
        CHECK(radex_arch_replace_check(PTS, i0.read, &i0, 408) == RADEX_ARCH_OK, "замена: 408 из 408 по первому заголовку — можно");
        radex_arch_info_t part = i0;
        part.read = 264;
        CHECK(radex_arch_replace_check(PTS, 264, &part, 408) == RADEX_ARCH_ERR_PARTIAL, "замена: прочитано 264, в заголовке 408 — отказ PARTIAL");
        part = i0;
        part.total = part.read = 264;
        CHECK(radex_arch_replace_check(PTS, 264, &part, 408) == RADEX_ARCH_ERR_PARTIAL, "замена: total и read = 264, а первый заголовок 408 — отказ PARTIAL");
    }

    // 2b. Строгий разбор строки запроса: любой лишний, неизвестный, усечённый или повторный параметр — отказ
    {
        uint32_t v = 7;
        CHECK(radex_arch_parse_query("", &v) == RADEX_ARCH_Q_LOAD && v == 0 && radex_arch_parse_query(NULL, &v) == RADEX_ARCH_Q_LOAD,
              "запрос: пустой — обычная загрузка");
        CHECK(radex_arch_parse_query("max=384", &v) == RADEX_ARCH_Q_LOAD && v == 384, "запрос: max=384 — загрузка последних 384");
        CHECK(radex_arch_parse_query("mode=replace", &v) == RADEX_ARCH_Q_REPLACE && radex_arch_parse_query("mode=replace&dry=1", &v) == RADEX_ARCH_Q_REPLACE_DRY &&
              radex_arch_parse_query("dry=1&mode=replace", &v) == RADEX_ARCH_Q_REPLACE_DRY, "запрос: замена и её подсчёт, порядок ключей любой");
        CHECK(radex_arch_parse_query("dry=1", &v) == RADEX_ARCH_Q_BAD_MODE, "запрос: dry без mode=replace — отказ (раньше стартовала настоящая загрузка)");
        CHECK(radex_arch_parse_query("mode=replaceXXXXXXXXXXXXXXXXXXXX", &v) == RADEX_ARCH_Q_BAD_MODE &&
              radex_arch_parse_query("mode=replaceXXXXXXX", &v) == RADEX_ARCH_Q_BAD_MODE && radex_arch_parse_query("mode=REPLACE", &v) == RADEX_ARCH_Q_BAD_MODE,
              "запрос: mode длиннее 15 символов и не replace — отказ (раньше усечение молча давало обычную загрузку)");
        CHECK(radex_arch_parse_query("mode=replace&max=1", &v) == RADEX_ARCH_Q_BAD_MODE && radex_arch_parse_query("mode=replace&max=12345678", &v) < 0,
              "запрос: max вместе с mode — отказ, в том числе длиной >= 8");
        CHECK(radex_arch_parse_query("mode=replace&dry=2", &v) == RADEX_ARCH_Q_BAD_MODE && radex_arch_parse_query("mode=replace&dry=", &v) == RADEX_ARCH_Q_BAD_MODE &&
              radex_arch_parse_query("mode=replace&dry", &v) == RADEX_ARCH_Q_BAD_MODE, "запрос: dry не равен 1 или без значения — отказ");
        CHECK(radex_arch_parse_query("foo=1", &v) == RADEX_ARCH_Q_BAD_MODE && radex_arch_parse_query("mode=replace&foo=1", &v) == RADEX_ARCH_Q_BAD_MODE &&
              radex_arch_parse_query("max=5&foo=1", &v) == RADEX_ARCH_Q_BAD_MODE, "запрос: неизвестный параметр — отказ");
        CHECK(radex_arch_parse_query("mode=replace&mode=replace", &v) == RADEX_ARCH_Q_BAD_MODE && radex_arch_parse_query("max=5&max=6", &v) == RADEX_ARCH_Q_BAD_MAX &&
              radex_arch_parse_query("mode=replace&dry=1&dry=1", &v) == RADEX_ARCH_Q_BAD_MODE, "запрос: повтор параметра — отказ");
        CHECK(radex_arch_parse_query("max=", &v) == RADEX_ARCH_Q_BAD_MAX && radex_arch_parse_query("max=0", &v) == RADEX_ARCH_Q_BAD_MAX &&
              radex_arch_parse_query("max=abc", &v) == RADEX_ARCH_Q_BAD_MAX && radex_arch_parse_query("max=65537", &v) == RADEX_ARCH_Q_BAD_MAX &&
              radex_arch_parse_query("max=99999999999999999999999999", &v) == RADEX_ARCH_Q_BAD_MAX, "запрос: max нечисловой, 0, больше 65536 или слишком длинный — bad max");
        CHECK(radex_arch_parse_query("max", &v) == RADEX_ARCH_Q_BAD_MAX && radex_arch_parse_query("mode", &v) == RADEX_ARCH_Q_BAD_MODE &&
              radex_arch_parse_query("&", &v) == RADEX_ARCH_Q_BAD_MODE, "запрос: ключ без значения и пустой параметр — отказ");
    }

    // 3. Порча потока обязана быть обнаружена (на средней модели, ~91 страница)
    static uint32_t cm[3] = { 300, 700, 1000 };
    {
        sim_t d;
        dev_init(&d, cm, 3); d.skip_page_at = 10;  expect_rc("пропуск страницы", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, cm, 3); d.dup_page_at = 10;   expect_rc("дубль страницы", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, cm, 3); d.wrong_sess_at = 10; expect_rc("чужая сессия в записи", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, cm, 3); d.swap_at = 10;       expect_rc("неверный порядок записей", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, cm, 3); d.lose_one_at = 10;   expect_rc("потеря записи посреди потока", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, cm, 3); d.drop_oldest = 1;    expect_rc("потеря последней (самой старой) записи", &d, RADEX_ARCH_ERR_SHORT);
        dev_init(&d, cm, 3); d.bad_sum = 1;        expect_rc("сумма сессий не равна сквозному индексу", &d, RADEX_ARCH_ERR_HEADER);
        dev_init(&d, cm, 3); d.fail_page_at = 10;
        radex_arch_info_t info;
        int rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
        CHECK(rc == RADEX_ARCH_ERR_IO && info.read == 9u * 22u, "обрыв USB посреди: код IO, принято 9 страниц (198), остальное не читалось");
        dev_init(&d, cm, 3); d.cancel_at = 10;
        rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
        CHECK(rc == RADEX_ARCH_ERR_CANCEL && info.read == 220 && d.pages == 10, "отмена посреди: код CANCEL, после 10-й страницы чтение остановлено");
        static uint32_t cz[2] = { 0, 0 };
        dev_init(&d, cz, 2); expect_rc("в приборе нет записей", &d, RADEX_ARCH_ERR_EMPTY);
    }
    // порча в неперечисленной части (сессий больше 26): чужая сессия и пропуск страницы
    {
        static uint32_t ct[40];
        for (int i = 0; i < 40; i++) ct[i] = 60;
        sim_t d;
        dev_init(&d, ct, 40); d.wrong_sess_at = 80; expect_rc("неперечисленные сессии: чужая сессия", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, ct, 40); d.skip_page_at = 90;  expect_rc("неперечисленные сессии: пропуск страницы", &d, RADEX_ARCH_ERR_SEQ);
        dev_init(&d, ct, 40); expect_rc("неперечисленные сессии: исправный поток — без срабатываний", &d, RADEX_ARCH_OK);
    }

    // 4. Первая страница не с той позиции: один повтор 0x0C05
    {
        sim_t d;
        radex_arch_info_t info;
        dev_init(&d, cm, 3); d.stale_first = 1;
        int rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
        CHECK(rc == RADEX_ARCH_OK && info.reseeks == 1 && d.seeks == 2 && verify(&d, info.read) && info.read == 2000, "чужая первая страница: повтор 0x0C05, затем весь архив верен");
        dev_init(&d, cm, 3); d.stale_always = 1;
        rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
        CHECK(rc == RADEX_ARCH_ERR_SEQ && info.reseeks == 1 && d.seeks == 2, "позиция чужая и после повтора: ровно один повтор, затем отказ");
    }

    // 5. Дедупликация: ±180 с против истории и внутри архива; недопустимое время
    {
        enum { N = 1000 };
        static radex_arch_pt_t p[N];
        static hist_pt_t ex[8];
        static uint8_t exu[8];
        const int64_t off = 946684800;
        for (int i = 0; i < N; i++) { p[i].t = T0 + (uint32_t)(N - 1 - i) * 600u; p[i].oa = 100.0f; p[i].avg = 100.0f; p[i].skip = 0; }
        int64_t newest = (int64_t)p[0].t + off;
        // история — по возрастанию времени (p[i] идут от новых к старым: p[40] старее p[10])
        ex[0].ts = (int64_t)p[40].t + off + 181; ex[0].v = 100.0f;    // за границей окна — НЕ дубль
        ex[1].ts = (int64_t)p[30].t + off - 180; ex[1].v = 100.0f;    // граница окна — дубль
        ex[2].ts = (int64_t)p[20].t + off + 180; ex[2].v = 100.0f;    // граница окна — дубль
        ex[3].ts = (int64_t)p[10].t + off; ex[3].v = 100.0f;          // ровно
        p[50].t = p[49].t - 100u;                // повтор внутри архива — дубль
        p[60].t = p[59].t - 181u;                // за границей — не дубль
        p[80].t = p[79].t - 180u;                // ровно окно — дубль
        p[70].t = 1u;                            // время < 2023
        p[71].t = p[0].t + 1000u;                // будущее
        radex_arch_mark_t mk;
        radex_arch_mark(p, N, off, newest + 300, ex, exu, 4, 180, 0, &mk);
        CHECK(mk.dup_existing == 3 && mk.dup_self == 2 && mk.bad_time == 2 && mk.novel == N - 7, "дедуп: 3 против истории (0/+180/-180), 2 внутри (100 с и ровно 180 с), 2 вне времени, остальные новые");
        CHECK(p[10].skip && p[20].skip && p[30].skip && !p[40].skip && p[50].skip && !p[60].skip && p[80].skip && p[70].skip && p[71].skip, "дедуп: границы окна ±180 включительно, 181 — новая");
        CHECK(p[10].skip == 2 && p[20].skip == 2 && p[30].skip == 2 && p[50].skip == 1 && p[70].skip == 3 && p[80].skip == 1 && p[40].skip == 0,
              "дедуп: уже бывшие в истории помечены 2 (годятся для файла замера), дубли внутри архива и плохое время — 1, новые — 0");
        radex_arch_mark(p, N, off, newest + 300, NULL, NULL, 0, 180, 0, &mk);
        CHECK(mk.dup_existing == 0 && mk.novel == N - 4, "дедуп с пустой историей: остаются только дубли внутри архива и плохое время");
        static radex_arch_pt_t big[RADEX_ARCH_MAX_RECORDS];
        static hist_pt_t exb[RADEX_ARCH_MAX_RECORDS];
        static uint8_t exbu[RADEX_ARCH_MAX_RECORDS];
        uint32_t nb = 52560;
        for (uint32_t i = 0; i < nb; i++) { big[i].t = T0 + (nb - 1u - i) * 600u; big[i].oa = 1.0f; big[i].avg = 1.0f; big[i].skip = 0; }
        for (uint32_t i = 0; i < nb; i++) { exb[i].ts = (int64_t)T0 + (int64_t)i * 600 + off + 60; exb[i].v = 1.0f; }   // история по возрастанию, сдвиг 60 с
        radex_arch_mark(big, nb, off, (int64_t)big[0].t + off + 300, exb, exbu, nb, 180, 0, &mk);
        CHECK(mk.dup_existing == nb && mk.novel == 0, "52560 записей, вся история уже загружена (сдвиг 60 с): новых 0");
        for (uint32_t i = 0; i < nb; i++) { exb[i].ts = (int64_t)T0 + (int64_t)(i * 2u) * 600 + off; exb[i].v = 1.0f; }   // история — каждая вторая
        radex_arch_mark(big, nb, off, (int64_t)big[0].t + off + 300, exb, exbu, nb / 2, 180, 0, &mk);
        CHECK(mk.dup_existing == nb / 2 && mk.novel == nb / 2, "52560 записей, в истории каждая вторая: новых ровно половина");
    }

    // 6. Ёмкость истории и прореживание
    {
        const size_t total = 1920150;
        uint32_t cap = hist_capacity_rows(8700, total, 8700);
        printf("   ёмкость при пустой истории (8,7 КБ): %u строк\n", (unsigned)cap);
        CHECK(cap >= 19700 && cap <= 20300, "ёмкость ~20000 строк при почти пустой истории (rc8: строка до 58 Б; год = 52560 не помещается)");
        CHECK(radex_arch_fit(52560, cap) == RADEX_ARCH_ERR_FULL && radex_arch_fit(cap, cap) == RADEX_ARCH_OK && radex_arch_fit(0, 0) == RADEX_ARCH_OK, "отказ по ёмкости: 52560 не помещается, cap помещается, 0 всегда");
        CHECK(hist_capacity_rows(1100000, total, 1100000) < 1800 && hist_capacity_rows(1300000, total, 1300000) == 0, "ёмкость падает вместе со свободным местом и обнуляется");
        CHECK(hist_capacity_rows(0, 0, 0) == 0, "место неизвестно — ёмкость 0 (не грузить)");
        CHECK(hist_thin_decision(8700, total, 8700) == 0 && hist_thin_decision(1200000, total, 1200000) == 1, "прореживание: малая история не трогается, 1,2 МБ — прореживаем заранее");
        CHECK(hist_thin_decision(1900000, total, 1900000) == -1 && hist_thin_decision(1900000, 0, 0) == 1 && hist_thin_decision(1000000, 0, 0) == 0, "прореживание: места на временный файл нет — пропуск (не стирать); без сведений о месте — прежний порог");
        bool ok = true;
        for (size_t f = 0; f <= 1900000 && ok; f += 10000) {
            uint32_t c = hist_capacity_rows(f, total, f);
            size_t nf = f + (size_t)c * HIST_ROW_BYTES_MAX;
            if (c > 0 && hist_thin_decision(nf, total, nf) != 0) ok = false;
            if (hist_thin_decision(f, total, f) == 0 && f > HIST_THIN_MAX_BYTES) ok = false;
        }
        CHECK(ok, "инвариант: после записи cap строк прореживание не срабатывает (перебор 0..1,9 МБ)");
        CHECK(radex_arch_eta_s(100, 50000, 2390) == 1145 && radex_arch_eta_s(0, 1000, 10) == 0 && radex_arch_eta_s(10, 1000, 10) == 0, "оценка оставшегося времени");
    }

    // 8. Плохие значения (P3-7): NaN, inf и отрицательная ОА в историю не идут и учитываются отдельно от плохого времени
    {
        static radex_arch_pt_t p[8];
        radex_arch_mark_t mk;
        for (int i = 0; i < 8; i++) { p[i].t = T0 + (uint32_t)(7 - i) * 600u; p[i].oa = 50.0f; p[i].avg = 60.0f; p[i].skip = 0; }
        p[1].oa = NAN;
        p[2].avg = INFINITY;
        p[3].oa = -1.0f;
        p[4].avg = -0.5f;
        p[5].oa = 0.0f;   // ноль — допустимая ОА
        radex_arch_mark(p, 8, 946684800, (int64_t)p[0].t + 946684800 + 300, NULL, NULL, 0, 180, 0, &mk);
        CHECK(mk.bad_val == 4 && mk.bad_time == 0 && mk.novel == 4 && p[1].skip && p[2].skip && p[3].skip && p[4].skip && !p[5].skip,
              "плохие значения: NaN, inf, отрицательные oa/avg пропускаются (4), ноль допустим");
    }

    // 7. Значения: radon = oa (сырая ОА), radon_avg = avg (скользящее) — как у живых точек (main.c: radon_stats_add(...,
    //    radon_last, radon_avg, ...)). Раньше в историю уходило сглаженное avg (найдено на плате 19.09).
    {
        sim_t d;
        radex_arch_info_t info;
        radon_arch_row_t r;
        static uint32_t cv[2] = { 30, 41 };
        dev_init(&d, cv, 2);
        int rc = run(&d, 0, RADEX_ARCH_MAX_RECORDS, &info);
        bool ok = rc == RADEX_ARCH_OK && info.read == 71;
        for (uint32_t i = 0; ok && i < info.read; i++) {
            uint32_t g = d.total - 1u - i;
            ok = PTS[i].oa == rec_raw(g) && PTS[i].avg == rec_v(g) && PTS[i].oa != PTS[i].avg;
        }
        CHECK(ok, "значения: в буфере oa = сырая ОА (USB @8), avg = скользящее (@12), у каждой записи они различны");
        radex_arch_pt_to_row(&PTS[3], 1000, &r);
        CHECK(r.radon == rec_raw(d.total - 4u) && r.radon_avg == rec_v(d.total - 4u) && r.radon != r.radon_avg && r.ts == (int64_t)PTS[3].t + 1000,
              "значения: строка истории radon = oa (сырая), radon_avg = avg (скользящее), время = t + смещение");
    }

    // 7a. Температура и влажность вне допустимого — «нет данных» (NAN), как у живых точек
    {
        radon_arch_row_t r;
        radex_arch_pt_t bad = { 1, 5.0f, 5.0f, 999, 150, 0, 0, 0, 0 };   // 99,9 C, влажность 150 %
        radex_arch_pt_to_row(&bad, 0, &r);
        CHECK(isnan(r.temp) && isnan(r.hum), "значения: температура вне -60..90 и влажность вне 0..100 — NAN («нет данных»)");
        radex_arch_pt_t ok = { 1, 5.0f, 5.0f, 215, 55, 0, 0, 0, 0 };
        radex_arch_pt_to_row(&ok, 0, &r);
        CHECK(r.temp > 21.49f && r.temp < 21.51f && r.hum == 55.0f, "значения: допустимые температура 21,5 и влажность 55 сохраняются");
    }

    // 9. План записи: дописать в конец только в упорядоченный файл и не старше его хвоста; иначе слияние
    {
        hist_an_t an;
        hist_an_init(&an);
        hist_an_feed(&an, true, 1000);
        hist_an_feed(&an, true, 2000);
        CHECK(radex_arch_plan_write(&an, 2000, 3) == RADEX_ARCH_PLAN_APPEND && radex_arch_plan_write(&an, 3000, 1) == RADEX_ARCH_PLAN_APPEND,
              "план: новые не старше хвоста (включая равную метку) — дописать в конец");
        CHECK(radex_arch_plan_write(&an, 1999, 3) == RADEX_ARCH_PLAN_MERGE && radex_arch_plan_write(&an, 10, 100) == RADEX_ARCH_PLAN_MERGE,
              "план: хоть одна новая старше хвоста — слияние по времени, не дописывание");
        CHECK(radex_arch_plan_write(&an, 0, 0) == RADEX_ARCH_PLAN_NONE, "план: писать нечего, файл в порядке — ничего");
        hist_an_feed(&an, true, 1500);   // обратный шаг: файл нарушен
        CHECK(!an.sorted && an.first_inv == 3 && an.max_ts == 2000, "анализ: обратный шаг найден на строке 3, наибольшая метка 2000");
        CHECK(radex_arch_plan_write(&an, 5000, 2) == RADEX_ARCH_PLAN_MERGE && radex_arch_plan_write(&an, 0, 0) == RADEX_ARCH_PLAN_MERGE,
              "план: файл нарушен — слияние даже для новых позже хвоста и даже без новых записей (починка)");
    }

    // 10. ?max=: строгий разбор; ошибка — 400, а не «весь архив»
    {
        uint32_t v = 7;
        CHECK(radex_arch_parse_max("1", &v) && v == 1 && radex_arch_parse_max("65536", &v) && v == 65536 && radex_arch_parse_max("384", &v) && v == 384,
              "?max=: 1, 384, 65536 принимаются");
        CHECK(!radex_arch_parse_max("", &v) && !radex_arch_parse_max("0", &v) && !radex_arch_parse_max("abc", &v) && !radex_arch_parse_max("12x", &v) &&
              !radex_arch_parse_max("-5", &v) && !radex_arch_parse_max("65537", &v) && !radex_arch_parse_max("99999999999", &v) && v == 384,
              "?max=: пусто, 0, не число, хвост мусора, минус, больше 65536, переполнение — отказ (значение не тронуто)");
    }

    free(PTS);
    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
