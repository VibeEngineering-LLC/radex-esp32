#define main previous_main
#define httpd_req httpd_req_dummy
#define httpd_req_t httpd_req_dummy_t
#include "rc15_fix.c"
#undef httpd_req
#undef httpd_req_t
#undef main
#include <stdlib.h>
#include <math.h>
typedef struct { size_t content_len; char uri[64]; } imp_req_t;
static const char *BODY; static size_t BPOS;
static int CODE; static char RESP[512];
static int imp_recv(imp_req_t *r, char *b, size_t n) { (void)r; size_t l = strlen(BODY) - BPOS; if (l > n) l = n; memcpy(b, BODY + BPOS, l); BPOS += l; return (int)l; }
static int imp_err(imp_req_t *r, int code, const char *msg) { (void)r; CODE = code; snprintf(RESP, sizeof RESP, "%s", msg); return 0; }
static int imp_send(imp_req_t *r, const char *b, long n) { (void)r; CODE = 200; if (n < 0) n = (long)strlen(b); snprintf(RESP, sizeof RESP, "%.*s", (int)n, b); return 0; }
static int imp_type(imp_req_t *r, const char *t) { (void)r; (void)t; return 0; }
#define httpd_req_t imp_req_t
#define httpd_req_recv imp_recv
#define httpd_resp_send_err imp_err
#define httpd_resp_send imp_send
#define httpd_resp_set_type imp_type
#define httpd_resp_send_500(r) imp_err((r), 500, "500")
#define httpd_req_get_url_query_str(r, b, n) (ESP_FAIL)
#define httpd_query_key_value(q, k, v, n) (ESP_FAIL)
#define HTTPD_400_BAD_REQUEST 400
#define HTTPD_500_INTERNAL_SERVER_ERROR 500
#ifndef HTTPD_SOCK_ERR_TIMEOUT
#define HTTPD_SOCK_ERR_TIMEOUT (-3)
#endif
#define RADON_IMPORT_MAX_BYTES (1024 * 1024)
#ifndef RADEX_LABEL_MAX_BYTES
#define RADEX_LABEL_MAX_BYTES 64
#endif
#define web_ota_refuse(r, w) (false)
#define radex_url_decode(a, b, c) ((void)0)
#define radex_json_escape(s, d, n) ((d)[0] = 0, 0)
#define radon_stats_test_label_set(s, l) ((void)0)
#define radon_stats_test_label_get(s, b, n) ((void)0)
#include "/tmp/imp_body.inc"

static const char HEAVY[] =
    "1700100000,200,200,22,40,5\n"
    "1700100600,210,210,22,40,3\n";
static const char GOOD[] =
    "1700100000,200,200,22,40,1\n"
    "1700100600,210,210,22,40,1\n";
static const char MIXED[] =
    "1700100000,200,200,22,40,5\n"
    "1700100600,210,210,22,40,1\n";
static const char JUNK[] =
    "мусор\n"
    "ещё мусор\n";

static void post(const char *uri, const char *body, int fail)
{
    xh_clear();
    calls = 0;
    fail_at = fail;
    BODY = body;
    BPOS = 0;
    CODE = 0;
    RESP[0] = 0;

    imp_req_t r;
    r.content_len = strlen(body);
    snprintf(r.uri, sizeof r.uri, "%s", uri);

    handle_history_import_body(&r);
    printf("  %s -> %d %s\n", uri, CODE, RESP);
}

int main(void)
{
    static const char * const uris[] = {
        "/api/tests/import",
        "/api/history/import"
    };

    radon_stats_mutex_create();
    s_c.cap = XLOG_CAP;
    s_c.r = calloc(XLOG_CAP, sizeof(xh_row_t));

    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; ++i) {
        const char *uri = uris[i];

        post(uri, HEAVY, -1);
        CHECK(CODE == 200 &&
              strstr(RESP, "\"rows\":0") != NULL &&
              strstr(RESP, "\"rejected_w\":2") != NULL,
              "все строки отклонены по содержимому: 200, rows:0, число отклонённых");

        post(uri, GOOD, 1);
        CHECK(CODE == 500, "отказ записи хранилища: 500");

        post(uri, MIXED, 1);
        CHECK(CODE == 500, "есть отклонённые, но годная строка не записалась: 500");

        post(uri, JUNK, -1);
        CHECK(CODE == 500, "ни одной строки данных и ни одной отклонённой: 500");

        radon_stats_import_begin();
        post(uri, HEAVY, -1);
        CHECK(CODE == 500, "хранилище занято: 500");
        radon_stats_import_abort();
    }

    printf("test_rc15_impcode: %d fail(s)\n", fails);
    return fails;
}