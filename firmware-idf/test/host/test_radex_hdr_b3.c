// Поле текущей сессии в заголовке архива 0x0C0D — ОДИН байт (@2), байт @3 к нему не относится.
// Разобранное 16-битное поле = 0x0300 и 0x0303, а первая запись страницы 0x0C0E несёт сессию 0 и 3 (младший байт).
// Байтов самого 0x0C0D в логах пользователей НЕТ (в лог выводится только начало 0x0C0E, 32 байта), поэтому заголовки ниже
// СОБРАНЫ из известных полей: last_gidx — параметр 0x0C05 из лога (a100 = 161, 8002 = 640), байт @3 = 0x03 — из ожидаемых
// значений в логе (768 = 0x0300, 771 = 0x0303), число записей новейшей сессии — номер первой записи страницы (162, 9), число
// сессий — по 0x0BC2 («сессия 0/1», «сессия 3/4»). Страницы 0x0C0E — НАСТОЯЩИЕ байты из логов (первые 32 байта ответа).
// Usage: test_radex_hdr_b3; exit code = число провалов.
#include "radex_archive.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void putf(uint8_t *p, float f)     { uint32_t u; memcpy(&u, &f, 4); put32(p, u); }

static size_t unhex(const char *h, uint8_t *b, size_t cap)
{
    size_t n = 0;
    while (h[0] && h[1] && n < cap) {
        unsigned v;
        if (sscanf(h, "%2x", &v) != 1) break;
        b[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

// Заголовок: сессии от новой к старой; prev_hi — старший байт поля prev_session (у самой старой поле = 0xFFFF).
typedef struct { uint16_t count; uint16_t prev_gidx; uint8_t prev_sess; } sess_in_t;
static size_t make_hdr(uint8_t *res, uint16_t last_gidx, uint8_t sess, uint8_t b3, const sess_in_t *s, int ns, uint8_t prev_hi)
{
    memset(res, 0xFF, 4 + 486);
    put32(res, 486u);
    uint8_t *d = res + 4;
    put16(d, last_gidx);
    d[2] = sess;
    d[3] = b3;
    for (int i = 0; i < ns; i++) {
        uint8_t *e = d + 4 + i * 18;
        put16(e, s[i].count);
        put32(e + 2, 849593973u);
        putf(e + 6, 183.51f);
        putf(e + 10, 18.71f);
        put16(e + 14, s[i].prev_gidx);
        if (s[i].prev_gidx == 0xFFFF) put16(e + 16, 0xFFFF);
        else { e[16] = s[i].prev_sess; e[17] = prev_hi; }
    }
    return 4 + 486;
}

// ── Модель прибора для сквозного чтения ──
typedef struct {
    const uint8_t *hdr; size_t hdr_n;      // байты 0x0C0D
    const uint8_t *page0; size_t page0_n;  // если задано — каждая страница = эти байты из лога (настоящие)
    const uint16_t *cnt; int ns;           // синтетика: записей в сессиях, s = 0 — самая старая
    int32_t pos;
    int seeks;
} udev_t;

static bool io_header(void *c, radex_arch_hdr_t *h) { udev_t *d = c; return radex_parse_arch_hdr(d->hdr, d->hdr_n, h); }
static bool io_seek(void *c, uint16_t g) { udev_t *d = c; d->seeks++; d->pos = g; return true; }
static bool io_cancel(void *c) { (void)c; return false; }

static int io_page(void *c, radex_arch_rec_t *out, int max)
{
    udev_t *d = c;
    if (d->page0) return radex_parse_arch_page(d->page0, d->page0_n, out, max);
    static uint8_t res[4 + 484];
    memset(res, 0xFF, sizeof(res));
    put32(res, 484u);
    int k = 0;
    for (; k < 22 && d->pos >= 0; k++, d->pos--) {
        uint32_t g = (uint32_t)d->pos, acc = 0;
        int s = 0;
        while (s < d->ns - 1 && g >= acc + d->cnt[s]) acc += d->cnt[s++];
        uint8_t *p = res + 4 + k * 22;
        memset(p, 0, 22);
        put16(p, (uint16_t)s);                  // сессия — u16, старший байт 0 (как в обоих логах: 0000, 0300)
        put16(p + 2, (uint16_t)(g - acc + 1));
        put32(p + 4, 849000000u + g * 600u);
        putf(p + 8, 100.0f);
        putf(p + 12, 100.0f);
        put32(p + 16, 179u);
        p[20] = 40;
        p[21] = 0x10;
    }
    return radex_parse_arch_page(res, sizeof(res), out, max);
}

static const radex_arch_io_t IO = { io_header, io_seek, io_page, io_cancel, NULL };

int main(void)
{
    static uint8_t hdr[4 + 486], page[64];
    static radex_arch_hdr_t h;
    static radex_arch_pt_t pts[700];
    radex_arch_info_t info;
    size_t hn, pn;
    int rc;

    // Сессия 0, 162 записи; лог: 0x0C05(a100 = 161), ожидалось 768/162, получено 0/162.
    sess_in_t s1[] = { { 162, 0xFFFF, 0 } };
    hn = make_hdr(hdr, 161, 0x00, 0x03, s1, 1, 0);
    CHECK(radex_parse_arch_hdr(hdr, hn, &h) && h.cur_session == 0 && h.last_gidx == 161 && h.n_sess == 1 && h.chain_ok,
          "28.11: сессия 0 при байте @3 = 0x03 (было 768)");
    pn = unhex("e40100000000a200c6709d32fbff69431c473043e000000033100000a100b562", page, sizeof page);
    udev_t d1 = { hdr, hn, page, pn, NULL, 0, 0, 0 };
    memset(&info, 0, sizeof info);
    rc = radex_arch_read_all(&IO, &d1, &h, pts, 700, 1, &info);
    CHECK(rc == RADEX_ARCH_OK && info.read == 1 && info.reseeks == 0 && d1.seeks == 1,
          "28.11: первая запись страницы из лога (0/162) принята сразу, без повтора 0x0C05");

    // Четыре сессии, текущая 3 с 9 записями; лог: 0x0C05(8002 = 640), ожидалось 771/9, получено 3/9.
    sess_in_t s2[] = { { 9, 631, 2 }, { 200, 431, 1 }, { 200, 231, 0 }, { 232, 0xFFFF, 0 } };
    hn = make_hdr(hdr, 640, 0x03, 0x03, s2, 4, 0);
    CHECK(radex_parse_arch_hdr(hdr, hn, &h) && h.cur_session == 3 && h.last_gidx == 640 && h.n_sess == 4 && h.chain_ok,
          "03.12: сессия 3 при байте @3 = 0x03 (было 771)");
    pn = unhex("e40100000300090075c6a3321cc70943e4b83243b300000028100300080065b8", page, sizeof page);
    udev_t d2 = { hdr, hn, page, pn, NULL, 0, 0, 0 };
    memset(&info, 0, sizeof info);
    rc = radex_arch_read_all(&IO, &d2, &h, pts, 700, 1, &info);
    CHECK(rc == RADEX_ARCH_OK && info.read == 1 && info.reseeks == 0 && d2.seeks == 1,
          "03.12: первая запись страницы из лога (3/9) принята сразу, без повтора 0x0C05");

    // Эталонные данные (байт @3 = 0) неизменны: схема та же, сессия 1 и 0.
    sess_in_t s3[] = { { 14, 263, 0 }, { 264, 0xFFFF, 0 } };
    hn = make_hdr(hdr, 277, 0x01, 0x00, s3, 2, 0);
    CHECK(radex_parse_arch_hdr(hdr, hn, &h) && h.cur_session == 1 && h.sess[0].prev_session == 0 && h.sess[1].prev_session == 0xFFFF,
          "байт @3 = 0: сессия 1, ссылка на сессию 0, у самой старой 0xFFFF");

    // 4. Синтетика (НЕ из логов): старший байт ссылки prev_session тоже 0x03 — по аналогии с полем текущей сессии. Весь
    //    архив 641 запись читается сквозь четыре сессии. Байтов 0x0C0D пользователей нет, поэтому это защита, а не факт.
    static const uint16_t cnt[] = { 232, 200, 200, 9 };
    hn = make_hdr(hdr, 640, 0x03, 0x03, s2, 4, 0x03);
    udev_t d4 = { hdr, hn, NULL, 0, cnt, 4, 0, 0 };
    memset(&info, 0, sizeof info);
    rc = radex_arch_read_all(&IO, &d4, &h, pts, 700, 0, &info);
    CHECK(rc == RADEX_ARCH_OK && info.read == 641 && info.reseeks == 0,
          "синтетика: ссылка prev_session со старшим байтом 0x03 — весь архив 641 запись прочитан сквозь 4 сессии");

    printf(fails ? "\nПРОВАЛОВ: %d\n" : "\nвсе проверки прошли\n", fails);
    return fails;
}
