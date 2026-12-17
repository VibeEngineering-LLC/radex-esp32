#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include "hist_merge.h"
#include "dev_clock.h"
#include "xh_fast.h"

static int fails;

static uint64_t xs_state = 0xDEADBEEFCAFEBABEULL;
static uint64_t xs64(void)
{
    xs_state ^= xs_state << 13;
    xs_state ^= xs_state >> 7;
    xs_state ^= xs_state << 17;
    return xs_state;
}

int main(void)
{
    /* ===== Section r2 ===== */
    {
        int msgs = 0;
        long long true_count = 0;
        for (uint32_t bits = 0u; bits < 0x48000000u; bits += 97u) {
            uint32_t u2[2];
            u2[0] = bits;
            u2[1] = bits | 0x80000000u;
            for (int s = 0; s < 2; s++) {
                float x, y;
                memcpy(&x, &u2[s], 4);
                if (xhf_r2(x, &y)) {
                    true_count++;
                    char buf[64];
                    snprintf(buf, sizeof buf, "%.2f", (double)x);
                    float e;
                    e = strtof(buf, NULL);
                    if (memcmp(&e, &y, 4) != 0) {
                        if (msgs < 10)
                            printf("FAIL: r2 bits=0x%08x x=%g y=%g ref=%g\n",
                                   (unsigned)u2[s], (double)x, (double)y, (double)e);
                        msgs++;
                        fails++;
                    }
                }
            }
        }
        if (true_count < 1000000LL) {
            printf("FAIL: r2 true_count=%lld < 1000000\n", true_count);
            fails++;
        }

        /* spot checks */
        {
            float y;
            if (xhf_r2(0.125f, &y))  { printf("FAIL: r2 0.125f must be false\n"); fails++; }
            if (xhf_r2(-0.625f, &y)) { printf("FAIL: r2 -0.625f must be false\n"); fails++; }
            if (xhf_r2(NAN, &y))     { printf("FAIL: r2 NAN must be false\n"); fails++; }
            if (xhf_r2(INFINITY, &y)){ printf("FAIL: r2 INFINITY must be false\n"); fails++; }
            if (xhf_r2(131072.0f, &y)){ printf("FAIL: r2 131072.0f must be false\n"); fails++; }
            if (!xhf_r2(289.0f, &y) || y != 289.0f) {
                printf("FAIL: r2 289.0f must be true with y==289.0f\n");
                fails++;
            }
        }
    }

    /* ===== Section row ===== */
    {
        int msgs = 0;
        long long fast_count = 0;
        char b[160];
        char ref[160];

        for (int i = 0; i < 400000; i++) {
            uint64_t r[5];
            r[0] = xs64();
            r[1] = xs64();
            r[2] = xs64();
            r[3] = xs64();
            r[4] = xs64();

            uint32_t ts = (uint32_t)(1700000000ULL + r[0] % 200000001ULL);
            int t10 = (int)(-400 + (long)(r[1] % 1001ULL));
            unsigned rh = (unsigned)(r[2] % 101ULL);
            bool has_dev = (r[3] & 1ULL) != 0;
            int64_t dev = (int64_t)ts - 3000 + (int64_t)(r[4] % 6000ULL);
            char tag = has_dev ? 'a' : 'i';

            float oa, avg;
            int pat = i % 3;
            if (pat == 0) {
                oa  = (float)(r[0] % 2000000ULL) / 100.0f;
                avg = (float)(r[1] % 2000000ULL) / 100.0f;
            } else if (pat == 1) {
                oa  = (float)(r[2] % 5000ULL);
                avg = (float)(r[3] % 5000ULL);
            } else {
                oa  = -(float)(r[4] % 1000ULL) / 1000.0f;
                avg = -(float)(r[0] % 1000ULL) / 1000.0f;
            }

            int len = xhf_row(b, 160, ts, oa, avg, t10, rh, has_dev, dev, tag);
            if (len == 0)
                continue;
            fast_count++;

            radon_arch_row_t a;
            memset(&a, 0, sizeof a);
            a.ts        = (int64_t)ts;
            a.radon     = oa;
            a.radon_avg = avg;
            a.temp      = (float)t10 / 10.0f;
            a.hum       = (float)rh;

            hist_tail_t tl;
            tl.has_dev = has_dev;
            tl.skew    = (int64_t)ts - dev;
            tl.tag     = tag == 'a' ? "a" : "i";

            int k = hist_row_fmt(ref, 160, &a, 1u, &tl);
            if (len != k || strcmp(b, ref) != 0) {
                if (msgs < 10)
                    printf("FAIL: row i=%d got=%s ref=%s", i, b, ref);
                msgs++;
                fails++;
            }
        }
        if (fast_count < 300000LL) {
            printf("FAIL: row fast_count=%lld < 300000\n", fast_count);
            fails++;
        }

        /* edge cases: xhf_row must return 0 */
        {
            int rc;
            rc = xhf_row(b, 160, 1700000000u, 1.125f, 1.0f, 10, 50, true, 100, 'a');
            if (rc != 0) { printf("FAIL: row oa=1.125f must return 0\n"); fails++; }

            rc = xhf_row(b, 160, 1700000000u, 1.0f, NAN, 10, 50, true, 100, 'a');
            if (rc != 0) { printf("FAIL: row avg=NAN must return 0\n"); fails++; }

            rc = xhf_row(b, 50, 1700000000u, 12345.67f, 12345.67f, 600, 100, true, 999999999, 'a');
            if (rc != 0) { printf("FAIL: row n=50 must return 0\n"); fails++; }
        }
    }

    /* ===== Section dev epoch ===== */
    {
        int msgs = 0;
        const char *tzs[] = {
            "MSK-3",
            "UTC0",
            "CET-1CEST,M3.5.0,M10.5.0/3",
            "AEST-10AEDT,M10.1.0,M4.1.0/3"
        };
        const uint32_t s0 = 757382400u;
        const uint32_t s1 = s0 + 2u * 366u * 86400u;
        const uint32_t span = s1 - s0;

        for (int tzi = 0; tzi < 4; tzi++) {
            setenv("TZ", tzs[tzi], 1);
            tzset();

            xhf_day_t c;
            memset(&c, 0, sizeof c);

            for (uint32_t s = s0; s < s1; s += 599u) {
                int64_t got = xhf_dev_epoch(&c, s);
                int64_t exp = radex_s2000_epoch(s);
                if (got != exp) {
                    if (msgs < 10)
                        printf("FAIL: dev_epoch TZ=%s s=%u got=%ld exp=%ld\n",
                               tzs[tzi], (unsigned)s, (long)got, (long)exp);
                    msgs++;
                    fails++;
                }
            }

            /* 2000 random non-monotonic s, same cache */
            for (int ri = 0; ri < 2000; ri++) {
                uint32_t s = s0 + (uint32_t)(xs64() % span);
                int64_t got = xhf_dev_epoch(&c, s);
                int64_t exp = radex_s2000_epoch(s);
                if (got != exp) {
                    if (msgs < 10)
                        printf("FAIL: dev_epoch random TZ=%s s=%u got=%ld exp=%ld\n",
                               tzs[tzi], (unsigned)s, (long)got, (long)exp);
                    msgs++;
                    fails++;
                }
            }
        }
    }

    printf("test_xh_fast: %d fail(s)\n", fails);
    return fails ? 1 : 0;
}
