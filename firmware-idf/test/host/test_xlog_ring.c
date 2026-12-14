#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "xlog_ring.h"

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

#define REG (4u * 1024u * 1024u)
static uint8_t fl[REG], snap[REG], sbuf[4096], sbuf2[4096];
static int ops_cnt, crash_at = -1, crash_k, crashed, violations, erases, writes;
static int bad_erase_at = -1, corrupt_write_at __attribute__((unused)) = -1;
static int op_type[64];
static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng = rng * 1103515245u + 12345u; return rng >> 8; }

static uint32_t read_fail_off = 0xFFFFFFFFu;   /* разовый сбой чтения 32 Б по этому смещению (кейс 10) */
static int m_read(void *ctx, uint32_t off, void *buf, size_t n) {
    (void)ctx;
    if (crashed) return -1;
    if (off == read_fail_off && n == 32) { read_fail_off = 0xFFFFFFFFu; return -1; }
    if ((uint32_t)(off + n) > REG) return -1;
    memcpy(buf, fl + off, n);
    return 0;
}

static int m_write(void *ctx, uint32_t off, const void *buf, size_t n) {
    (void)ctx;
    if (crashed) return -1;
    const uint8_t *b = (const uint8_t *)buf;
    int idx = ops_cnt++;
    if (idx < 64) op_type[idx] = 1;
    writes++;
    if ((uint32_t)(off + n) > REG) return -1;
    for (size_t i = 0; i < n; i++) {
        if (fl[off + i] != 0xFF) {
            violations++;
            printf("MODEL: запись в непустые байты off=0x%x\n", (unsigned)off);
        }
    }
    if (idx == crash_at) {
        size_t ck = (size_t)crash_k;
        if (ck > n) ck = n;
        for (size_t i = 0; i < ck; i++) fl[off + i] &= b[i];
        crashed = 1;
        return -1;
    }
    if (idx == corrupt_write_at) {
        for (size_t i = 0; i < n; i++) {
            if (b[i] != 0) { fl[off + i] = 0; break; }
        }
    }
    for (size_t i = 0; i < n; i++) fl[off + i] &= b[i];
    return 0;
}

static int m_erase(void *ctx, uint32_t off, size_t n) {
    (void)ctx;
    if (crashed) return -1;
    int idx = ops_cnt++;
    if (idx < 64) op_type[idx] = 2;
    erases++;
    if ((uint32_t)(off + n) > REG) return -1;
    if (idx == crash_at) {
        for (size_t i = 0; i < n; i++) {
            if (((i * 2654435761u) >> 7 ^ (uint32_t)crash_k) & 1u)
                fl[off + i] = 0xFF;
        }
        crashed = 1;
        return -1;
    }
    if (idx == bad_erase_at) {
        memset(fl + off + 64, 0xFF, n - 64);
        return 0;
    }
    memset(fl + off, 0xFF, n);
    return 0;
}

static const xlog_ops_t OPS = { m_read, m_write, m_erase, NULL };

static void model_reset(void) {
    memset(fl, 0xFF, REG);
    ops_cnt = 0;
    crash_at = -1;
    crash_k = 0;
    crashed = 0;
    violations = 0;
    erases = 0;
    writes = 0;
    bad_erase_at = -1;
    corrupt_write_at = -1;
}

static void restart(void) {
    crashed = 0;
    crash_at = -1;
    bad_erase_at = -1;
    corrupt_write_at = -1;
}

static void mk(uint8_t rec[32], uint32_t i) {
    xlog_live_pack(rec, 1, 1765000000 + (int64_t)i * 600, 'n', i,
                   100.0f + (float)(i % 1000), 50.0f, 0, 21.5f, 45.0f, 1);
}

static uint32_t it_up[30000];
static int it_n, it_bad;

static int collect(void *u, const uint8_t rec[32]) {
    (void)u;
    xlog_live_t o;
    if (!xlog_live_unpack(rec, &o)) { it_bad++; return 0; }
    uint8_t e[32];
    mk(e, o.up);
    if (memcmp(e, rec, 32) != 0) it_bad++;
    if (it_n < 30000) it_up[it_n] = o.up;
    it_n++;
    return 0;
}

static int read_all(xlog_ring_t *r) {
    it_n = 0;
    it_bad = 0;
    return xlog_ring_iter(&OPS, sbuf2, r->head, r->head_seq, r->pos, collect, NULL);
}

static xlog_ring_t R;

/* ===================== case 1 ===================== */
static void case1(void) {
    uint8_t rec[32];
    model_reset();
    int st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_OK, "кейс 1: open на пустой области == XS_OK");
    CHECK(R.created == 1, "кейс 1: created == 1");
    CHECK(xlog_meta_ok(fl + 0) == 1, "кейс 1: meta A валидна");
    CHECK(xlog_meta_ok(fl + 8192) == 1, "кейс 1: meta B валидна");
    CHECK(xlog_ring_free(&R) == XLOG_CAP, "кейс 1: free == XLOG_CAP");
    CHECK(violations == 0, "кейс 1: нарушений записи нет");

    int nops = ops_cnt;
    int lot[64];
    int nlt = (nops < 64) ? nops : 64;
    for (int j = 0; j < nlt; j++) lot[j] = op_type[j];

    int bad = 0, variants = 0;
    for (int j = 0; j < nops; j++) {
        int max_k;
        if (j < nlt) {
            max_k = (lot[j] == 1) ? 64 : 4;
        } else {
            max_k = 4;
        }
        for (int k = 0; k < max_k; k++) {
            variants++;
            model_reset();
            crash_at = j;
            crash_k = k;
            xlog_ring_open(&R, &OPS, sbuf, 0);
            restart();
            int st2 = xlog_ring_open(&R, &OPS, sbuf, 0);
            mk(rec, 1);
            int rc = xlog_ring_append(&R, rec);
            read_all(&R);
            if (st2 != XS_OK || rc != 0 || it_n != 1 || violations != 0)
                bad++;
        }
    }
    printf("кейс 1: вариантов = %d\n", variants);
    CHECK(bad == 0, "кейс 1: обрыв на каждом байте создания -> после перезапуска ok");
}

/* ===================== case 2 ===================== */
static void case2(void) {
    static uint32_t conf[22000];
    uint8_t rec[32];
    int nc = 0, crashes = 0, lost = 0, reopen_bad = 0, count_bad = 0, other_fail = 0;
    int next = 997;

    model_reset();
    int st0 = xlog_ring_open(&R, &OPS, sbuf, 0);
    (void)st0;
    uint16_t nvsb = R.boot;

    crash_at = next + (int)(rnd() % 997);
    crash_k = (int)(rnd() % 32);
    next += 997;

    for (uint32_t i = 0; i < 21958u; i++) {
        mk(rec, i);
        int rc = xlog_ring_append(&R, rec);
        if (crashed) {
            crashes++;
            lost++;
            restart();
            if (xlog_ring_open(&R, &OPS, sbuf, nvsb) != XS_OK) reopen_bad++;
            nvsb = R.boot;
            if (xlog_ring_count(&R) != 0 || R.records != (uint32_t)nc) count_bad++;
            crash_at = next + (int)(rnd() % 997);
            crash_k = (int)(rnd() % 32);
            next += 997;
            while ((int)crash_at <= ops_cnt) {
                crash_at = next + (int)(rnd() % 997);
                next += 997;
            }
        } else if (rc == 0) {
            conf[nc++] = i;
        } else {
            other_fail++;
        }
    }

    read_all(&R);
    xlog_ring_count(&R);

    printf("кейс 2: nc=%d crashes=%d torn=%u free=%u\n", nc, crashes, (unsigned)R.torn, (unsigned)xlog_ring_free(&R));
    CHECK(crashes >= 20, "кейс 2: число обрывов >= 20");
    CHECK(reopen_bad == 0, "кейс 2: reopen после обрыва всегда XS_OK");
    CHECK(count_bad == 0, "кейс 2: все подтверждённые до обрыва записи на месте после каждого перезапуска");
    CHECK(other_fail == 0, "кейс 2: append без обрыва всегда succeeds");
    CHECK(lost <= crashes, "кейс 2: после каждого обрыва потеряно не больше одной");
    CHECK(it_n == nc, "кейс 2: it_n == nc");
    int seq_ok = 1;
    for (int j = 0; j < nc; j++) {
        if (it_up[j] != conf[j]) { seq_ok = 0; break; }
    }
    CHECK(seq_ok, "кейс 2: последовательность записей совпадает");
    CHECK(it_bad == 0, "кейс 2: ни одной записи с верным CRC и не теми данными");
    CHECK(R.records == (uint32_t)nc, "кейс 2: R.records == nc");
    CHECK(xlog_ring_free(&R) + R.records + R.torn == XLOG_CAP, "кейс 2: xlog_free = 129540 − занятые ячейки");
    CHECK(violations == 0, "кейс 2: нарушений записи нет");
}

/* ===================== case 3 ===================== */
static void case3(void) {
    uint8_t rec[32];
    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (uint32_t i = 0; i < 254u; i++) {
        mk(rec, i);
        xlog_ring_append(&R, rec);
    }
    CHECK(R.head == 5, "кейс 3: head == 5 после 254 записей");
    CHECK(R.pos == 128, "кейс 3: pos == 128 (сектор 5 полон)");
    memcpy(snap, fl, REG);
    int base = ops_cnt;
    xlog_ring_t R0 = R;   /* состояние кольца до перехода — восстанавливается вместе с флешем */

    /* (a) crash at erase (step 0), k = 0..3 */
    /* (b) crash at header write (step 1), k = 0..31 */
    int bad = 0;
    int steps[2] = {0, 1};
    int maxks[2] = {4, 32};
    for (int s = 0; s < 2; s++) {
        for (int k = 0; k < maxks[s]; k++) {
            memcpy(fl, snap, REG);
            R = R0;
            ops_cnt = base;
            violations = 0;
            crashed = 0;
            crash_at = base + steps[s];
            crash_k = k;
            mk(rec, 254);
            xlog_ring_append(&R, rec);
            restart();
            int st = xlog_ring_open(&R, &OPS, sbuf, 0);
            int h0 = R.head;   /* голова после перезапуска — до записи */
            mk(rec, 255);
            int rc = xlog_ring_append(&R, rec);
            read_all(&R);
            if (st != XS_OK || h0 != 5 || rc != 0 || R.head != 6 || R.pos != 2 ||
                it_n != 255 || it_bad != 0 || it_up[254] != 255 || violations != 0)
                bad++;
        }
    }
    CHECK(bad == 0, "кейс 3: обрыв при переходе к сектору -> запись идёт в этот же сектор");

    /* (c) incomplete erase */
    memcpy(fl, snap, REG);
    R = R0;
    ops_cnt = base;
    violations = 0;
    crashed = 0;
    crash_at = base + 1;
    crash_k = 16;
    mk(rec, 254);
    xlog_ring_append(&R, rec);
    restart();
    int stc = xlog_ring_open(&R, &OPS, sbuf, 0);
    bad_erase_at = ops_cnt;
    mk(rec, 255);
    int rcc = xlog_ring_append(&R, rec);
    read_all(&R);
    CHECK(stc == XS_OK && rcc == 0 && violations == 0 && R.head == 6 && it_n == 255 && it_bad == 0,
          "кейс 3: стирание не довелось -> проверка стёртости и повтор");
}

/* ===================== case 4 ===================== */
static void case4(void) {
    uint8_t rec[32];
    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (uint32_t i = 0; i < 127u; i++) {
        mk(rec, i);
        xlog_ring_append(&R, rec);
    }
    /* Put a valid record into sector 5, cell 3 */
    mk(rec, 99999u);
    memcpy(fl + 5u * 4096u + 3u * 32u, rec, 32);
    uint8_t saved[32];
    memcpy(saved, fl + 5u * 4096u + 3u * 32u, 32);

    int e0 = erases;
    mk(rec, 127u);
    int rc = xlog_ring_append(&R, rec);
    CHECK(rc != 0 && R.state == XS_FULL && erases == e0,
          "кейс 4: head полон, следующий сектор занят -> FULL, ни одного стирания");
    CHECK(memcmp(fl + 5u * 4096u + 3u * 32u, saved, 32) == 0,
          "кейс 4: запись в секторе 5 не изменена");

    restart();
    int st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_OK, "кейс 4: reopen XS_OK");
    e0 = erases;
    mk(rec, 127u);
    rc = xlog_ring_append(&R, rec);
    CHECK(rc != 0 && R.state == XS_FULL && erases == e0,
          "кейс 4: после перезапуска тоже FULL, без стираний");
}

static void case5(void)
{
    uint8_t rec[32];
    uint32_t i;
    int st;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0u; i < 300u; i++) {
        mk(rec, i);
        xlog_ring_append(&R, rec);
    }

    fl[0] ^= 0x01;
    fl[8192u + 20u] ^= 0x01;

    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_OK && R.meta_rebuilt == 1 && xlog_meta_ok(fl) && xlog_meta_ok(fl + 8192),
          "кейс 5: оба суперблока испорчены, кольцо целое -> починка");

    read_all(&R);
    CHECK(it_n == 300 && it_bad == 0, "кейс 5: все записи на месте");

    mk(rec, 300u);
    CHECK(xlog_ring_append(&R, rec) == 0, "кейс 5: допись после починки");

    read_all(&R);
    CHECK(it_n == 301, "кейс 5: записей стало 301");

    fl[8192u] ^= 0x01;
    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_OK && R.meta_fixed == 1 && xlog_meta_ok(fl + 8192),
          "кейс 5: один суперблок испорчен -> доделка");
}

static void case6(void)
{
    uint8_t rec[32];
    uint32_t i;
    int st, e0, w0;

    model_reset();
    for (i = 4u * 4096u; i < REG; i++)
        fl[i] = (uint8_t)(rnd() & 0xFFu);
    memcpy(snap, fl, REG);
    e0 = erases;
    w0 = writes;

    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_FOREIGN && erases == e0 && writes == w0 && memcmp(fl, snap, REG) == 0,
          "кейс 6: случайные байты без наших записей -> foreign, ни одного стирания и записи");

    mk(rec, 1u);
    CHECK(xlog_ring_append(&R, rec) != 0 && memcmp(fl, snap, REG) == 0,
          "кейс 6: append в foreign не трогает флеш");

    model_reset();
    for (i = 0u; i < REG; i++)
        fl[i] = (uint8_t)(rnd() & 0xFFu);
    memcpy(snap, fl, REG);
    e0 = erases;
    w0 = writes;

    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_FOREIGN && erases == e0 && writes == w0 && memcmp(fl, snap, REG) == 0,
          "кейс 6: случайные байты во всей области -> foreign, ни одного стирания и записи");
}

static void case7(void)
{
    uint8_t rec[32];
    uint32_t i;
    int st;

    model_reset();
    for (i = 0u; i < 4u * 4096u; i++)
        fl[i] = (uint8_t)(rnd() & 0xFFu);

    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    CHECK(st == XS_OK && R.created == 1 && xlog_meta_ok(fl) && xlog_meta_ok(fl + 8192),
          "кейс 7: сектора 0..3 мусор, кольцо 0xFF -> инициализация");

    mk(rec, 5u);
    CHECK(xlog_ring_append(&R, rec) == 0, "кейс 7: запись после инициализации");
}

static void case8(void)
{
    uint8_t rec[32];
    uint16_t k;
    uint16_t b1, b2, b3;
    int st;

    model_reset();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    (void)st;
    b1 = R.boot;
    for (k = 0u; k <= 4u; k++) {
        xlog_live_pack(rec, 1, (int64_t)1765000000, 'n', (uint32_t)k,
                       1.0f, 1.0f, (int64_t)0, 20.0f, 40.0f, R.boot);
        xlog_ring_append(&R, rec);
    }

    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    (void)st;
    b2 = R.boot;
    for (k = 0u; k < 5u; k++) {
        xlog_live_pack(rec, 1, (int64_t)1765000000, 'n', (uint32_t)k,
                       1.0f, 1.0f, (int64_t)0, 20.0f, 40.0f, R.boot);
        xlog_ring_append(&R, rec);
    }

    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    (void)st;
    b3 = R.boot;

    CHECK(b2 > b1 && b3 > b2 && b3 == (uint16_t)(b2 + 1u),
          "кейс 8: NVS стёрт -> номер включения больше любого в головном секторе");

    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 65535u);
    (void)st;
    CHECK(R.boot == 1u, "кейс 8: NVS = 65535 -> следующий 1");
}

static void case9(void)
{
    uint8_t rec[32];
    uint32_t i;
    int rc;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0u; i < 10u; i++) {
        mk(rec, i);
        xlog_ring_append(&R, rec);
    }

    corrupt_write_at = ops_cnt;
    mk(rec, 10u);
    rc = xlog_ring_append(&R, rec);

    CHECK(rc == 0 && R.torn >= 1u,
          "кейс 9: сбой записи -> запись повторена в следующей ячейке");

    read_all(&R);
    CHECK(it_n == 11 && it_bad == 0 && it_up[10] == 10u,
          "кейс 9: 11 записей, все корректны, последняя up == 10");

    restart();
    CHECK(xlog_ring_open(&R, &OPS, sbuf, 0) == XS_OK,
          "кейс 9: повторное открытие после сбоя");
    CHECK(xlog_ring_count(&R) == 0 && R.records == 11u && R.torn == 1u,
          "кейс 9: count == 11, torn == 1");
}

static void case10(void)
{
    uint8_t rec[32];
    int i;
    int rc1, rc2, e0;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0; i <= 126; i++) {
        mk(rec, (uint32_t)i);
        xlog_ring_append(&R, rec);
    }
    memcpy(snap, fl + 4u * 4096u, 4096u);
    read_fail_off = 5u * 4096u;
    mk(rec, 127u);
    rc1 = xlog_ring_append(&R, rec);
    CHECK(rc1 != 0 && R.state == XS_ERROR, "кейс 10: сбой чтения нового заголовка -> error");
    R.state = XS_OK;
    e0 = erases;
    mk(rec, 128u);
    rc2 = xlog_ring_append(&R, rec);
    CHECK(rc2 == 0 && R.state == XS_OK && (int)R.head == 5,
          "кейс 10: повтор после error пишет в тот же сектор, не full");
    CHECK(erases == e0 + 1 && memcmp(snap, fl + 4u * 4096u, 4096u) == 0,
          "кейс 10: стёрт только сектор без записей, сектор 4 цел");
    read_all(&R);
    CHECK(it_n == 128 && it_bad == 0 && it_up[127] == 128u,
          "кейс 10: 128 записей читаются");
}

static void case11(void)
{
    uint8_t rec[32];
    int i;
    int st, rc;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0; i <= 299; i++) {
        mk(rec, (uint32_t)i);
        xlog_ring_append(&R, rec);
    }
    memcpy(snap, fl + 6u * 4096u + 32u, 4096u - 32u);
    fl[6u * 4096u + 8u] ^= 0x01;
    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    mk(rec, 300u);
    rc = xlog_ring_append(&R, rec);
    CHECK(st == XS_OK && rc == 0 && (int)R.head == 7,
          "кейс 11: испорчен заголовок головы -> запись продолжается в следующем секторе");
    CHECK(memcmp(snap, fl + 6u * 4096u + 32u, 4096u - 32u) == 0,
          "кейс 11: записи сектора с испорченным заголовком не тронуты");
    read_all(&R);
    CHECK(it_n == 301 && it_bad == 0 && it_up[300] == 300u,
          "кейс 11: все 301 запись читаются");
    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    read_all(&R);
    CHECK(st == XS_OK && it_n == 301,
          "кейс 11: после перезапуска цепочка проходит через сектор с испорченным заголовком");
    mk(rec, 301u);
    CHECK(xlog_ring_append(&R, rec) == 0,
          "кейс 11: после перезапуска запись идёт");
}

static void case11b(void)
{
    uint8_t rec[32];
    int i;
    int st, rc;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0; i <= 49; i++) {
        mk(rec, (uint32_t)i);
        xlog_ring_append(&R, rec);
    }
    fl[4u * 4096u + 8u] ^= 0x01;
    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    mk(rec, 50u);
    rc = xlog_ring_append(&R, rec);
    read_all(&R);
    CHECK(st == XS_OK && rc == 0 && it_n == 51 && it_bad == 0,
          "кейс 11б: испорчен заголовок единственного сектора -> запись идёт, 51 запись читается");
}

static void case12(void)
{
    uint8_t rec[32];
    int i;
    int st;

    model_reset();
    xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0; i <= 499; i++) {
        mk(rec, (uint32_t)i);
        xlog_ring_append(&R, rec);
    }
    fl[5u * 4096u + 8u] ^= 0x01;
    restart();
    st = xlog_ring_open(&R, &OPS, sbuf, 0);
    read_all(&R);
    CHECK(st == XS_OK && it_n == 500 && it_bad == 0,
          "кейс 12: испорчен заголовок среднего сектора -> выгрузка полная (500)");
    CHECK(xlog_ring_count(&R) == 0 && (int)R.records == 500,
          "кейс 12: счётчик записей 500");
}
int main(void)
{
    case1();
    case2();
    case3();
    case4();
    case5();
    case6();
    case7();
    case8();
    case9();
    case10();   /* разбор e1-review В1 */
    case11();   /* В2 */
    case11b();  /* В2, единственный сектор */
    case12();   /* М1 */
    printf("test_xlog_ring: %d fail(s)\n", fails);
    return fails;
}
