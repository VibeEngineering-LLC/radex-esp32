#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "xlog_rec.h"

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

static uint32_t ref_crc(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) {
            c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
        }
    }
    return ~c;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(void) {
    uint8_t r[32];
    uint8_t h[32];
    uint8_t m[64];
    xlog_live_t o;
    uint32_t s;
    uint16_t b;

    /* --- 1. CRC32 --- */
    CHECK(xlog_crc32(0, "123456789", 9) == 0xCBF43926u, "CRC32 библиотека: \"123456789\" = 0xCBF43926");
    CHECK(ref_crc((const uint8_t *)"123456789", 9) == 0xCBF43926u, "CRC32 референс: \"123456789\" = 0xCBF43926");

    /* --- 2. Pack a real record and verify every field --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);

    CHECK(r[0] == 0xA1, "тип записи = XLOG_T_LIVE (0xA1)");
    CHECK(r[1] == (XLOG_F_TS_OK | XLOG_F_DEV_OK), "флаги = TS_OK | DEV_OK");
    CHECK(r[2] == 'n', "tsrc = 'n'");
    CHECK(r[3] == 45, "влажность = 45");

    CHECK(le32(r + 4) == 1765700000u, "ts поле = 1765700000");
    CHECK(le32(r + 8) == 12345u, "up поле = 12345");
    CHECK(le32(r + 20) == 1765699990u, "dev поле = 1765699990");

    int16_t t10_val = (int16_t)(uint16_t)(r[24] | (r[25] << 8));
    CHECK(t10_val == 215, "t10 = 215 (21.5 C)");
    uint16_t boot_val = (uint16_t)(r[26] | (r[27] << 8));
    CHECK(boot_val == 7, "boot = 7");

    uint32_t u_radon = le32(r + 12); float f_radon; memcpy(&f_radon, &u_radon, 4);
    CHECK(f_radon == 297.3f, "radon = 297.3f (точное совпадение)");
    uint32_t u_avg = le32(r + 16); float f_avg; memcpy(&f_avg, &u_avg, 4);
    CHECK(f_avg == 276.4f, "avg = 276.4f (точное совпадение)");

    CHECK(le32(r + 28) == ref_crc(r, 28), "CRC по 28 байтам совпадает с референсом");

    CHECK(xlog_classify(r) == XR_LIVE, "классификация = XR_LIVE");
    CHECK(xlog_live_unpack(r, &o) == true, "unpack вернул true");
    CHECK(o.radon == 297.3f, "o.radon = 297.3f");
    CHECK(o.avg == 276.4f, "o.avg = 276.4f");
    CHECK(o.t10 == 215, "o.t10 = 215");
    CHECK(o.rh == 45, "o.rh = 45");
    CHECK(o.ts == 1765700000u, "o.ts = 1765700000");
    CHECK(o.up == 12345u, "o.up = 12345");
    CHECK(o.dev == 1765699990u, "o.dev = 1765699990");
    CHECK(o.boot == 7, "o.boot = 7");
    CHECK(o.tsrc == 'n', "o.tsrc = 'n'");

    /* --- 3. Temperature NaN and rounding --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, nanf(""), 45.0f, 7);
    int16_t t10_nan = (int16_t)(uint16_t)(r[24] | (r[25] << 8));
    CHECK(t10_nan == -32768, "t10 = -32768 при NaN температуре");
    xlog_live_unpack(r, &o);
    CHECK(o.t10 == XLOG_T10_NONE, "o.t10 = XLOG_T10_NONE при NaN");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.54f, 45.0f, 7);
    int16_t t10_2154 = (int16_t)(uint16_t)(r[24] | (r[25] << 8));
    CHECK(t10_2154 == 215, "t10 = 215 при temp 21.54 (округление)");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, -5.06f, 45.0f, 7);
    int16_t t10_neg = (int16_t)(uint16_t)(r[24] | (r[25] << 8));
    CHECK(t10_neg == -51, "t10 = -51 при temp -5.06 (округление)");

    /* --- 4. Humidity edge cases --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 101.0f, 7);
    CHECK(r[3] == 0xFF, "влажность 101.0 -> 0xFF (XLOG_RH_NONE)");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, nanf(""), 7);
    CHECK(r[3] == 0xFF, "влажность NaN -> 0xFF (XLOG_RH_NONE)");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 0.0f, 7);
    CHECK(r[3] == 0, "влажность 0.0 -> 0");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 100.0f, 7);
    CHECK(r[3] == 100, "влажность 100.0 -> 100");

    /* --- 5. Invalid time --- */
    xlog_live_pack(r, 0, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);
    CHECK(le32(r + 4) == 0, "ts_valid=0: поле ts = 0");
    CHECK((r[1] & XLOG_F_TS_OK) == 0, "ts_valid=0: флаг TS_OK сброшен");
    CHECK(r[2] == 'p', "ts_valid=0: tsrc = 'p'");

    xlog_live_pack(r, 1, -5, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);
    CHECK(le32(r + 4) == 0, "ts=-5: поле ts = 0");
    CHECK((r[1] & XLOG_F_TS_OK) == 0, "ts=-5: флаг TS_OK сброшен");
    CHECK(r[2] == 'p', "ts=-5: tsrc = 'p'");

    /* --- 6. dev = 0 and dev = -1 --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 0, 21.5f, 45.0f, 7);
    CHECK(le32(r + 20) == 0, "dev=0: поле dev = 0");
    CHECK((r[1] & XLOG_F_DEV_OK) == 0, "dev=0: флаг DEV_OK сброшен");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, -1, 21.5f, 45.0f, 7);
    CHECK(le32(r + 20) == 0, "dev=-1: поле dev = 0");
    CHECK((r[1] & XLOG_F_DEV_OK) == 0, "dev=-1: флаг DEV_OK сброшен");

    /* --- 7. Unknown type (valid CRC, type 0xA4; 0xA2/0xA3 заняты в Э2) --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);
    r[0] = 0xA4;
    xlog_seal(r);
    CHECK(xlog_classify(r) == XR_SKIP, "верный CRC, неизвестный тип — пропустить, не порча");
    CHECK(xlog_live_unpack(r, &o) == false, "unpack записи с типом 0xA4 вернул false");

    /* --- 8. Torn write --- */
    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);
    r[13] ^= 0x04;
    CHECK(xlog_classify(r) == XR_TORN, "бит в байте 13 повреждён (без переподписи) -> XR_TORN");

    xlog_live_pack(r, 1, 1765700000, 'n', 12345, 297.3f, 276.4f, 1765699990, 21.5f, 45.0f, 7);
    r[27] ^= 0x01;
    CHECK(xlog_classify(r) == XR_TORN, "бит в байте 27 (покрыт CRC) -> XR_TORN");

    /* --- 9. Not our type (0x31, valid CRC) --- */
    memset(r, 0, 32);
    r[0] = 0x31;
    xlog_seal(r);
    CHECK(xlog_classify(r) == XR_TORN, "тип 0x31 с валидным CRC -> XR_TORN");

    /* --- 10. Blank (all 0xFF) --- */
    memset(r, 0xFF, 32);
    CHECK(xlog_classify(r) == XR_EMPTY, "все 0xFF -> XR_EMPTY");

    /* --- 11. Header --- */
    xlog_hdr_pack(h, 5, 9);
    CHECK(h[0] == 0xAE, "hdr: тип = 0xAE");
    CHECK(h[1] == 1, "hdr: версия = 1");
    CHECK(le32(h + 4) == 0x43535852u, "hdr: magic = 0x43535852");
    CHECK(le32(h + 8) == 5, "hdr: seq = 5");
    CHECK(xlog_hdr_ok(h, &s, &b) == true, "hdr: ok вернул true");
    CHECK(s == 5, "hdr: seq из ok = 5");
    CHECK(b == 9, "hdr: boot из ok = 9");
    CHECK(xlog_classify(h) == XR_HDR, "hdr: классификация = XR_HDR");
    CHECK(le32(h + 28) == ref_crc(h, 28), "hdr: CRC по 28 байтам совпадает с референсом");

    h[9] ^= 1;
    CHECK(xlog_hdr_ok(h, &s, &b) == false, "hdr: повреждение байта 9 -> ok вернул false");

    /* --- 12. Superblock --- */
    xlog_meta_pack(m, 1, 3);
    CHECK(memcmp(m, "RXLGMETA", 8) == 0, "meta: сигнатура \"RXLGMETA\"");
    CHECK(le32(m + 16) == 0x400000u, "meta: поле по смещению 16 = 0x400000");
    CHECK(le32(m + 60) == ref_crc(m, 60), "meta: CRC по 60 байтам совпадает с референсом");
    CHECK(xlog_meta_ok(m) == true, "meta: ok вернул true");

    m[20] ^= 1;
    CHECK(xlog_meta_ok(m) == false, "meta: повреждение байта 20 -> ok вернул false");

    xlog_meta_pack(m, 1, 3);
    m[26] = 0;
    uint32_t rc = ref_crc(m, 60);
    m[60] = (uint8_t)(rc & 0xFF);
    m[61] = (uint8_t)((rc >> 8) & 0xFF);
    m[62] = (uint8_t)((rc >> 16) & 0xFF);
    m[63] = (uint8_t)((rc >> 24) & 0xFF);
    CHECK(xlog_meta_ok(m) == false, "meta: ring_n != 1020 -> ok вернул false");

    {
    xlog_arch_t a1;
    xlog_arch_t ao;
    uint8_t ar[32];
    uint8_t ae[32];
    uint8_t ar2[32];
    xlog_imp_t i1;
    xlog_imp_t io;
    uint8_t ip[32];
    float foa;
    float favg;

    /* 1 — ARCH round-trip */
    a1.flags  = (uint8_t)XLOG_A_BAD;
    a1.sess   = 3;
    a1.dflags = 0x5A;
    a1.rh     = 45;
    a1.idx    = 1729;
    a1.gidx   = 2707;
    a1.t2000  = 818000000u;
    a1.ts     = 1764684803u;
    a1.oa     = 297.3f;
    a1.avg    = 276.4f;
    a1.t10    = 215;

    xlog_arch_pack(ar, &a1);

    CHECK(ar[0] == 0xA2, "ar[0]=0xA2");
    CHECK(ar[1] == 0x01, "ar[1]=0x01");
    CHECK(ar[2] == 3, "ar[2] sess=3");
    CHECK(ar[3] == 0x5A, "ar[3] dflags=0x5A");
    CHECK(ar[26] == 45, "ar[26] rh=45");
    CHECK(ar[27] == 0xFF, "ar[27] flags=0xFF");
    CHECK(le32(ar + 8) == 818000000u, "ar t2000 LE32");
    CHECK(le32(ar + 12) == 1764684803u, "ar ts LE32");
    (void)memcpy(&foa, ar + 16, 4);
    CHECK(foa == 297.3f, "ar oa=297.3f");
    (void)memcpy(&favg, ar + 20, 4);
    CHECK(favg == 276.4f, "ar avg=276.4f");
    CHECK(le32(ar + 28) == ref_crc(ar, 28), "ar CRC-32");
    CHECK(xlog_classify(ar) == XR_ARCH, "classify=XR_ARCH");

    CHECK(xlog_arch_unpack(ar, &ao), "arch unpack ok");
    CHECK(ao.flags == (uint8_t)XLOG_A_BAD, "ao.flags");
    CHECK(ao.sess == 3, "ao.sess");
    CHECK(ao.dflags == 0x5A, "ao.dflags");
    CHECK(ao.rh == 45, "ao.rh");
    CHECK(ao.idx == 1729, "ao.idx");
    CHECK(ao.gidx == 2707, "ao.gidx");
    CHECK(ao.t2000 == 818000000u, "ao.t2000");
    CHECK(ao.ts == 1764684803u, "ao.ts");
    CHECK(ao.oa == 297.3f, "ao.oa");
    CHECK(ao.avg == 276.4f, "ao.avg");
    CHECK(ao.t10 == 215, "ao.t10");

    /* 2 — ARCH edges & dev helpers */
    a1.t10 = (int16_t)XLOG_T10_NONE;
    a1.rh  = (uint8_t)XLOG_RH_NONE;
    xlog_arch_pack(ae, &a1);
    CHECK(xlog_arch_unpack(ae, &ao), "edge unpack ok");
    CHECK(ao.t10 == (int16_t)XLOG_T10_NONE, "edge t10=NONE");
    CHECK(ao.rh  == (uint8_t)XLOG_RH_NONE, "edge rh=NONE");

    CHECK(xlog_t10_dev(-601) == (int16_t)XLOG_T10_NONE, "t10_dev(-601)");
    CHECK(xlog_t10_dev(900) == 900, "t10_dev(900)");
    CHECK(xlog_t10_dev(-600) == -600, "t10_dev(-600)");
    CHECK(xlog_rh_dev(101) == (uint8_t)XLOG_RH_NONE, "rh_dev(101)");
    CHECK(xlog_rh_dev(100) == 100, "rh_dev(100)");

    /* 3 — Corruption → TORN */
    (void)memcpy(ar2, ar, 32);
    ar2[17] ^= 0x01;
    CHECK(xlog_classify(ar2) == XR_TORN, "corrupt→TORN");
    CHECK(!xlog_arch_unpack(ar2, &ao), "corrupt unpack fail");

    /* 4 — IMP round-trip */
    i1.ts     = 1700003600;
    i1.radon  = 12.5f;
    i1.avg    = 11.25f;
    i1.t10    = -35;
    i1.rh     = 80;
    i1.batch  = 1765700000u;

    xlog_imp_pack(ip, &i1);

    CHECK(ip[0] == 0xA3, "ip[0]=0xA3");
    CHECK(ip[1] == 0, "ip[1]=0");
    CHECK(ip[2] == 0xFF, "ip[2]=0xFF");
    CHECK(ip[3] == 0xFF, "ip[3]=0xFF");
    CHECK(ip[19] == 0xFF, "ip[19]=0xFF");
    CHECK(ip[24] == 0xFF, "ip[24]=0xFF");
    CHECK(ip[25] == 0xFF, "ip[25]=0xFF");
    CHECK(ip[26] == 0xFF, "ip[26]=0xFF");
    CHECK(ip[27] == 0xFF, "ip[27]=0xFF");
    CHECK(le32(ip + 4) == 1700003600u, "ip ts LE32");
    CHECK(le32(ip + 20) == 1765700000u, "ip batch LE32");
    CHECK(le32(ip + 28) == ref_crc(ip, 28), "ip CRC-32");
    CHECK(xlog_classify(ip) == XR_IMP, "classify=XR_IMP");

    CHECK(xlog_imp_unpack(ip, &io), "imp unpack ok");
    CHECK(io.ts == 1700003600, "io.ts");
    CHECK(io.radon == 12.5f, "io.radon");
    CHECK(io.avg == 11.25f, "io.avg");
    CHECK(io.t10 == -35, "io.t10");
    CHECK(io.rh == 80, "io.rh");
    CHECK(io.batch == 1765700000u, "io.batch");

    CHECK(!xlog_arch_unpack(ip, &ao), "cross arch_unpack(imp)=false");
    CHECK(!xlog_imp_unpack(ar, &io), "cross imp_unpack(arch)=false");

    /* 5 — xlog_is_rec */
    CHECK(xlog_is_rec(XR_ARCH) && xlog_is_rec(XR_IMP)
      && xlog_is_rec(XR_LIVE) && !xlog_is_rec(XR_TORN), "xlog_is_rec");
}
    printf("test_xlog_rec: %d fail(s)\n", fails);
    return fails;
}
