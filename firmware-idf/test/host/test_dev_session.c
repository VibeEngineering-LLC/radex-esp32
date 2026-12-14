#include "dev_session.h"
#include <stdio.h>
#include <string.h>
static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else printf("ok: %s\n", msg); } while (0)

int main(void)
{
    /* С1: базовый сеанс прибора */
    {
        radex_arch_hdr_t h;
        radex_arch_rec_t r;
        uint16_t gidx;

        memset(&h, 0, sizeof(h));
        h.cur_session = 3;
        h.n_sess = 4;
        h.last_gidx = 2707;
        h.sess[0].count = 200;
        h.sess[0].end_s2000 = 850525213u;
        h.sess[1].count = 8;
        h.sess[1].end_s2000 = 843492208u;

        CHECK(dev_session_first_gidx(&h, &gidx) && gidx == 2508, "S1 first_gidx==2508");

        memset(&r, 0, sizeof(r));
        r.raw0 = 3;
        r.idx = 1;
        r.time_s2000 = 850405000u;
        CHECK(dev_session_rec_ok(&h, &r), "S1 rec_ok valid");

        r.idx = 2;
        CHECK(!dev_session_rec_ok(&h, &r), "S1 rec_ok idx!=1");

        r.idx = 1;
        r.raw0 = 2;
        CHECK(!dev_session_rec_ok(&h, &r), "S1 rec_ok wrong sess");
    }

    /* С2: перекос кольца и предельный count */
    {
        radex_arch_hdr_t h;
        uint16_t gidx;

        memset(&h, 0, sizeof(h));
        h.n_sess = 1;
        h.last_gidx = 5;
        h.sess[0].count = 10;
        CHECK(dev_session_first_gidx(&h, &gidx) && gidx == 9996, "S2 wrap gidx==9996");

        h.last_gidx = 2707;
        h.sess[0].count = 10000;
        CHECK(dev_session_first_gidx(&h, &gidx) && gidx == 2708, "S2 count==10000 gidx==2708");

        h.n_sess = 2;
        h.sess[0].count = 11722;
        h.sess[0].end_s2000 = 850525213u;
        h.sess[1].count = 8;
        h.sess[1].end_s2000 = 843492208u;
        CHECK(!dev_session_first_gidx(&h, &gidx), "S2 count>10000 -> false");
        CHECK(dev_session_prev_end(&h) == 843492208u + 540u, "S2 prev_end==843492748");
    }

    /* С3: отсутствие сеансов */
    {
        radex_arch_hdr_t h;
        uint16_t gidx;

        memset(&h, 0, sizeof(h));
        CHECK(!dev_session_first_gidx(&h, &gidx), "S3 n_sess==0 false");
        CHECK(dev_session_prev_end(&h) == 0, "S3 prev_end==0");

        h.n_sess = 1;
        h.sess[0].count = 11722;
        CHECK(!dev_session_first_gidx(&h, &gidx), "S3 count>10000 false");
        CHECK(dev_session_prev_end(&h) == 0, "S3 prev_end==0 (no past)");

        CHECK(dev_session_window_from(0, 0) == 0, "S3 window_from(0,0)==0");
    }

    /* С4: пустой прошлый сеанс пропускается */
    {
        radex_arch_hdr_t h;

        memset(&h, 0, sizeof(h));
        h.n_sess = 3;
        h.sess[0].count = 200;
        h.sess[0].end_s2000 = 850525213u;
        h.sess[1].count = 0; /* пусто — пропускаем */
        h.sess[2].count = 714;
        h.sess[2].end_s2000 = 843487200u;

        CHECK(dev_session_prev_end(&h) == 843487200u + 540u, "S4 prev_end==843487740");
    }

    /* С5: часы переводили назад */
    {
        radex_arch_hdr_t h;

        memset(&h, 0, sizeof(h));
        h.n_sess = 2;
        h.sess[0].count = 200;
        h.sess[0].end_s2000 = 840000000u;
        h.sess[1].count = 50;
        h.sess[1].end_s2000 = 850000000u; /* больше, чем sess[0] */

        CHECK(dev_session_prev_end(&h) == 0, "S5 prev_end==0 (clock rewound)");
    }

    /* С6: сброс на приборе и need_read */
    {
        dev_session_key_t k;
        radex_arch_hdr_t h;
        uint16_t gidx;

        memset(&k, 0, sizeof(k));
        k.have = true;
        k.session = 3;
        k.sessions = 4;
        k.at_s = 100;

        CHECK(!dev_session_need_read(&k, 3, 4, 700), "S6 need_read same sess false");
        CHECK(dev_session_need_read(&k, 4, 4, 700), "S6 need_read only session changed");
        CHECK(dev_session_need_read(&k, 3, 5, 700), "S6 need_read sessions changed");
        CHECK(dev_session_need_read(&k, 3, 4, 100 + 21600), "S6 need_read timeout");

        memset(&k, 0, sizeof(k)); /* have==false */
        CHECK(dev_session_need_read(&k, 3, 4, 700), "S6 need_read !have");

        /* после сброса: текущий сеанс пуст, прошлый — валиден */
        memset(&h, 0, sizeof(h));
        h.cur_session = 4;
        h.n_sess = 2;
        h.sess[0].count = 0;
        h.sess[1].count = 200;
        h.sess[1].end_s2000 = 850525213u;

        CHECK(!dev_session_first_gidx(&h, &gidx), "S6 first_gidx false (count==0)");
        CHECK(dev_session_prev_end(&h) == 850525213u + 540u, "S6 prev_end==850525753");
    }

    /* С7: оценка по умолчанию — с сеанса прибора; замер её не подменяет */
    {
        CHECK(dev_session_window_from(1789590000, 1788000000) == 1788000000, "S7 device wins over user_start");
        CHECK(dev_session_window_from(1789590000, 0) == 1789590000, "S7 user_start when device unknown");
        CHECK(dev_session_window_from(0, 1788000000) == 1788000000, "S7 dev_start fallback");
    }

    /* С8: пересчёт unix-времени */
    {
        CHECK(dev_session_unix(850000000u, 1797000000, 850000600u) == 1796999340, "S8 unix ok");
        CHECK(dev_session_unix(0, 1797000000, 850000600u) == 0, "S8 start==0 -> 0");
        CHECK(dev_session_unix(850000700u, 1797000000, 850000600u) == 0, "S8 start>dev -> 0");
    }

    printf("test_dev_session: %d fail(s)\n", fails);
    return fails;
}
