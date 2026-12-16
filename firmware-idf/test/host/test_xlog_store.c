#define XLOG_FMT 2u
#define main ring_prev_main
#include "test_xlog_ring.c"
#undef main

static void fill_full(void)
{
    uint8_t rec[32];
    uint32_t i;
    int ok = 1;

    model_reset();
    (void)xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0u; i < (uint32_t)XLOG_CAP; i++) {
        mk(rec, i);
        if (xlog_ring_append(&R, rec) != 0)
            ok = 0;
    }
    CHECK(ok && (unsigned)R.used_sect == (unsigned)XLOG_RING_N,
          "S0: ring is full");
    memcpy(snap, fl, REG);
}

static int recover_ok(int full)
{
    uint8_t rec[32];
    int n;

    restart();
    if (xlog_ring_open(&R, &OPS, sbuf, 0) != XS_OK)
        return 0;

    mk(rec, 200001u);
    if (xlog_ring_append(&R, rec) != 0)
        return 0;

    restart();
    if (xlog_ring_open(&R, &OPS, sbuf, 0) != XS_OK)
        return 0;

    mk(rec, 200002u);
    if (xlog_ring_append(&R, rec) != 0)
        return 0;

    if (violations != 0)
        return 0;

    if (!full)
        return 1;

    n = read_all(&R);
    return (n >= (int)(XLOG_CAP - 2u * 127u) && it_bad == 0) ? 1 : 0;
}

static void case_wrap_cut(void)
{
    uint8_t rec[32];
    int bad;
    unsigned cells;
    unsigned k;
    unsigned ck;
    size_t n;

    fill_full();

    bad = 0;
    for (cells = 0u; cells <= 128u; cells++) {
        memcpy(fl, snap, REG);
        violations = 0;
        memset(fl + 4u * 4096u, 0xFF, (size_t)cells * 32u);
        if (!recover_ok(cells % 16u == 2u))
            bad++;
    }
    printf("S1a bad cases: %d\n", bad);
    CHECK(bad == 0,
          "S1a: wrap erase cut at a cell boundary -> writing continues");

    bad = 0;
    for (n = 1u; n <= 4096u; n += 97u) {
        memcpy(fl, snap, REG);
        violations = 0;
        memset(fl + 4u * 4096u, 0xFF, n);
        if (!recover_ok(0))
            bad++;
    }
    CHECK(bad == 0,
          "S1b: wrap erase cut at a byte boundary -> writing continues");

    bad = 0;
    for (k = 0u; k < 8u; k++) {
        memcpy(fl, snap, REG);
        violations = 0;
        memset(fl + 4u * 4096u + (size_t)k * 512u, 0xFF,
               4096u - (size_t)k * 512u);
        if (!recover_ok(0))
            bad++;
    }
    CHECK(bad == 0,
          "S1c: wrap erase cut, tail erased first -> writing continues");

    bad = 0;
    for (k = 0u; k < 4u; k++) {
        memcpy(fl, snap, REG);
        violations = 0;
        restart();
        (void)xlog_ring_open(&R, &OPS, sbuf, 0);
        crash_at = ops_cnt;
        crash_k = (int)k;
        mk(rec, 200000u);
        (void)xlog_ring_append(&R, rec);
        if (!recover_ok(k == 0u))
            bad++;
    }
    CHECK(bad == 0,
          "S1d: power loss inside wrap erase -> writing continues");

    bad = 0;
    for (ck = 0u; ck <= 32u; ck += 4u) {
        memcpy(fl, snap, REG);
        violations = 0;
        restart();
        (void)xlog_ring_open(&R, &OPS, sbuf, 0);
        crash_at = ops_cnt + 1;
        crash_k = (int)ck;
        mk(rec, 200000u);
        (void)xlog_ring_append(&R, rec);
        if (!recover_ok(0))
            bad++;
    }
    CHECK(bad == 0,
          "S1e: power loss inside header write after wrap erase -> writing continues");

    bad = 0;
    for (cells = 1u; cells <= 128u; cells++) {
        memcpy(fl, snap, REG);
        violations = 0;
        memset(fl + 4u * 4096u, 0xFF, (size_t)cells * 32u);
        restart();
        (void)xlog_ring_open(&R, &OPS, sbuf, 0);
        mk(rec, 200001u);
        (void)xlog_ring_append(&R, rec);
        if (memcmp(fl + 5u * 4096u, snap + 5u * 4096u, REG - 5u * 4096u) != 0)
            bad++;
    }
    CHECK(bad == 0, "S1f: no sector except the evicted one is touched");
}

static void case_wrap_random(void)
{
    uint32_t bad = 0u;

    for (uint32_t t = 0u; t < 300u; ++t) {
        uint32_t p = 1u + (t % 99u);

        memcpy(fl, snap, REG);
        violations = 0u;
        for (uint32_t i = 0u; i < 4096u; ++i) {
            if (rnd() % 100u < p) {
                fl[4u * 4096u + i] = (uint8_t)0xFFu;
            }
        }
        if (!recover_ok(t % 50u == 0u)) {
            bad++;
        }
    }
    printf("S1g bad runs: %u\n", (unsigned)bad);
    CHECK(bad == 0u, "S1g: wrap erase cut, random bytes erased -> writing continues");

    bad = 0u;
    for (uint32_t t = 0u; t < 300u; ++t) {
        uint32_t p = 1u + (t % 99u);

        memcpy(fl, snap, REG);
        violations = 0u;
        for (uint32_t i = 0u; i < 4096u; ++i) {
            uint32_t m = 0u;
            for (uint32_t b = 0u; b < 8u; ++b) {
                if (rnd() % 100u < p) {
                    m |= (uint32_t)1u << b;
                }
            }
            fl[4u * 4096u + i] |= (uint8_t)m;
        }
        if (!recover_ok(t % 50u == 0u)) {
            bad++;
        }
    }
    printf("S1h bad runs: %u\n", (unsigned)bad);
    CHECK(bad == 0u, "S1h: wrap erase cut, random bits erased -> writing continues");
}
static void case_second_round(void)
{
    uint8_t rec[32];
    int bad = 0;
    int ok = 1;

    fill_full();
    for (uint32_t i = 0u; i < (uint32_t)XLOG_CAP; i++) {
        mk(rec, 300000u + i);
        if (xlog_ring_append(&R, rec) != 0)
            ok = 0;
    }

    memcpy(snap, fl, REG);
    for (unsigned cells = 1u; cells <= 128u; cells++) {
        memcpy(fl, snap, REG);
        memset(fl + 4u * 4096u, 0xFF, (size_t)cells * 32u);
        restart();
        (void)xlog_ring_open(&R, &OPS, sbuf, 0);
        mk(rec, 200001u);
        if (xlog_ring_append(&R, rec) != 0)
            bad++;
        else if (memcmp(fl + 5u * 4096u, snap + 5u * 4096u,
                        REG - 5u * 4096u) != 0)
            bad++;
    }

    printf("S1i bad cases: %d\n", bad);
    CHECK(ok && bad == 0,
          "S1i: second round, wrap erase cut -> writing continues, no other sector is touched");
}
static void case_busy_not_full(void)
{
    uint8_t rec[32];
    uint32_t i;
    int e0;
    int rc;

    model_reset();
    (void)xlog_ring_open(&R, &OPS, sbuf, 0);
    for (i = 0u; i < 127u; i++) {
        mk(rec, i);
        (void)xlog_ring_append(&R, rec);
    }

    mk(rec, 99999u);
    memcpy(fl + 5u * 4096u + 3u * 32u, rec, 32u);

    e0 = erases;
    mk(rec, 127u);
    rc = xlog_ring_append(&R, rec);
    CHECK(rc != 0 && R.state == XS_FULL && erases == e0,
          "S2: ring not full, next sector holds unknown records -> full, nothing erased");
}

static uint32_t rf_off = 0xFFFFFFFFu;
static int rf_cnt;

static int rd_f(void *ctx, uint32_t off, void *buf, size_t n)
{
    if (off == rf_off && n == (size_t)32u && rf_cnt > 0) {
        rf_cnt--;
        return -1;
    }
    return m_read(ctx, off, buf, n);
}

static const xlog_ops_t OPS_RF = { rd_f, m_write, m_erase, NULL };

static void case_readback(void)
{
    uint8_t rec[32];
    int rc;
    int n;
    int same;
    unsigned cells;

    model_reset();
    (void)xlog_ring_open(&R, &OPS_RF, sbuf, 0);
    mk(rec, 1u);
    (void)xlog_ring_append(&R, rec);
    rf_off = xlog_sect_off(R.head) + (uint32_t)R.pos * 32u;
    rf_cnt = 1;
    mk(rec, 42u);
    rc = xlog_ring_append(&R, rec);
    restart();
    (void)xlog_ring_open(&R, &OPS, sbuf, 0);
    n = read_all(&R);
    CHECK(rc == 0 && n == 2 && it_up[1] == 42u,
          "S3a: one failed read-back -> the record is stored once");

    model_reset();
    (void)xlog_ring_open(&R, &OPS_RF, sbuf, 0);
    mk(rec, 1u);
    (void)xlog_ring_append(&R, rec);
    rf_off = xlog_sect_off(R.head) + (uint32_t)R.pos * 32u;
    rf_cnt = 1000;
    mk(rec, 42u);
    rc = xlog_ring_append(&R, rec);
    rf_cnt = 0;

    same = 0;
    for (cells = 1u; cells < 128u; cells++) {
        if (memcmp(fl + 4u * 4096u + cells * 32u, rec, 32u) == 0)
            same++;
    }
    CHECK(rc != 0 && same == 1,
          "S3b: read-back keeps failing -> error, no second copy written");

    R.state = XS_OK;
    mk(rec, 43u);
    rc = xlog_ring_append(&R, rec);
    restart();
    (void)xlog_ring_open(&R, &OPS, sbuf, 0);
    n = read_all(&R);
    CHECK(rc == 0 && n == 3 && it_up[2] == 43u,
          "S3c: writing continues after the error");
}

static int ws_mode;

static int wr_s(void *ctx, uint32_t off, const void *buf, size_t n)
{
    int rc = m_write(ctx, off, buf, n);

    if (ws_mode > 0 && n == (size_t)32u) {
        ws_mode--;
        return -1;
    }

    return rc;
}

static const xlog_ops_t OPS_WS = { m_read, wr_s, m_erase, NULL };

static void case_write_stored(void)
{
    uint8_t rec[32];
    int rc;
    int n;

    model_reset();
    (void)xlog_ring_open(&R, &OPS_WS, sbuf, 0);
    mk(rec, 1u);
    (void)xlog_ring_append(&R, rec);

    ws_mode = 1;
    mk(rec, 42u);
    rc = xlog_ring_append(&R, rec);
    ws_mode = 0;

    restart();
    (void)xlog_ring_open(&R, &OPS, sbuf, 0);
    n = read_all(&R);

    CHECK(rc == 0 && n == 2 && it_up[1] == 42u,
          "S3d: write reported an error but is stored -> the record is stored once");
}
static int er_mode;
static int ev_cnt;
static int ev_blank;
static uint8_t ev_sec[4096];

static int er_f(void *ctx, uint32_t off, size_t n)
{
    if (er_mode == 1)
        return -1;

    if (er_mode == 2) {
        memset(fl + off + 64u, 0xFF, n - 64u);
        return 0;
    }

    return m_erase(ctx, off, n);
}

static const xlog_ops_t OPS_EF = { m_read, m_write, er_f, NULL };

static void ev_cb(void *u, const uint8_t *sec)
{
    (void)u;
    ev_cnt++;
    memcpy(ev_sec, sec, 4096u);
    ev_blank = xlog_blank(fl + 4u * 4096u, 4096u) ? 1 : 0;
}

static void case_evict(void)
{
    uint8_t rec[32];
    int mode;
    int rc;

    fill_full();

    for (mode = 1; mode <= 2; mode++) {
        memcpy(fl, snap, REG);
        restart();
        er_mode = 0;
        (void)xlog_ring_open(&R, &OPS_EF, sbuf, 0);
        R.evict = ev_cb;
        ev_cnt = 0;
        er_mode = mode;
        mk(rec, 200000u);
        rc = xlog_ring_append(&R, rec);
        CHECK(rc != 0 && R.state == XS_ERROR && ev_cnt == 0 &&
              (unsigned)R.evicted == 0u,
              mode == 1
                  ? "S5a: erase refused -> rows stay in the copy"
                  : "S5b: erase reported ok but sector not blank -> rows stay in the copy");
    }

    memcpy(fl, snap, REG);
    restart();
    er_mode = 0;
    (void)xlog_ring_open(&R, &OPS_EF, sbuf, 0);
    R.evict = ev_cb;
    ev_cnt = 0;
    ev_blank = 0;
    mk(rec, 200000u);
    rc = xlog_ring_append(&R, rec);
    CHECK(rc == 0 && ev_cnt == 1 && ev_blank == 1 &&
          (unsigned)R.evicted == 1u &&
          memcmp(ev_sec, snap + 4u * 4096u, 4096u) == 0,
          "S5c: confirmed erase -> eviction once, with the old sector content");
}

int main(void)
{
    case_wrap_cut();
    case_wrap_random();
    case_second_round();
    case_busy_not_full();
    case_readback();
    case_write_stored();
    case_evict();
    printf("test_xlog_store: %d fail(s)\n", fails);
    return fails;
}
