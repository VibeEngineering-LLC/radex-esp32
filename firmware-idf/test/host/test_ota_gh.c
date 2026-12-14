#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "ota_gh.h"

// прежние кейсы: вариант Bluetooth берёт radex-gw-idf.bin
#define ota_gh_parse_release(j, l, o) ota_gh_parse_release(j, l, "radex-gw-idf", o)

static int nfail = 0;
#define CHECK(cond, name) do { if (!(cond)) { printf("FAIL %s\n", name); nfail++; } } while (0)

static const char *GOOD_DIGEST = "\"sha256:9569da3266c6678ffe2bdf4f45e5ae8d0e04031b2bee79f170fe2ff2c8a79821\"";
static const char *GOOD_URL   = "https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/v1.14.6/radex-gw-idf.bin";

static void mk(char *buf, size_t sz, const char *tag, int draft, int prerelease,
               const char *asset_name, const char *digest_json,
               unsigned long size_val, const char *url)
{
    snprintf(buf, sz,
        "{\"url\":\"u\",\"tag_name\":\"%s\",\"name\":\"%s\",\"draft\":%s,\"prerelease\":%s,"
        "\"author\":{\"login\":\"x\",\"id\":1},"
        "\"assets\":[{\"name\":\"%s\",\"uploader\":{\"login\":\"x\"},\"size\":%lu,"
        "\"digest\":%s,\"browser_download_url\":\"%s\"}],"
        "\"body\":\"text \\\"name\\\": \\\"radex-gw-idf.bin\\\" and braces } ] {\"}",
        tag, tag, draft ? "true" : "false", prerelease ? "true" : "false",
        asset_name, size_val, digest_json, url);
}

static int ends(const char *s, const char *e)
{
    size_t ls = strlen(s);
    size_t le = strlen(e);
    if (le > ls)
        return 0;
    return strcmp(s + ls - le, e) == 0;
}

/* Проверка подбора ассета по имени проекта: USB и BLE, ошибки отсутствия */
static void t_asset(void)
{
#define SHA_A "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define SHA_B "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"

    const char *json_full =
        "{\"tag_name\":\"v1.14.6\",\"draft\":false,\"prerelease\":false,\"assets\":["
        "{\"name\":\"radex-gw-idf.bin\",\"size\":2103440,\"digest\":\"sha256:" SHA_A "\","
        "\"browser_download_url\":\"https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/v1.14.6/radex-gw-idf.bin\"},"
        "{\"name\":\"radex-gw-idf-usb.bin\",\"size\":1700000,\"digest\":\"sha256:" SHA_B "\","
        "\"browser_download_url\":\"https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/v1.14.6/radex-gw-idf-usb.bin\"}"
        "]}";

    const char *json_ble =
        "{\"tag_name\":\"v1.14.6\",\"draft\":false,\"prerelease\":false,\"assets\":["
        "{\"name\":\"radex-gw-idf.bin\",\"size\":2103440,\"digest\":\"sha256:" SHA_A "\","
        "\"browser_download_url\":\"https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/v1.14.6/radex-gw-idf.bin\"}"
        "]}";

    const char *json_usb =
        "{\"tag_name\":\"v1.14.6\",\"draft\":false,\"prerelease\":false,\"assets\":["
        "{\"name\":\"radex-gw-idf-usb.bin\",\"size\":1700000,\"digest\":\"sha256:" SHA_B "\","
        "\"browser_download_url\":\"https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/v1.14.6/radex-gw-idf-usb.bin\"}"
        "]}";

    ota_gh_rel_t r;

    CHECK((ota_gh_parse_release)(json_full, strlen(json_full), "radex-gw-idf-usb", &r) == OTA_GH_OK, "asset_usb_ok");
    CHECK(r.size == 1700000U, "asset_usb_ok_size");
    CHECK(ends(r.url, "/radex-gw-idf-usb.bin"), "asset_usb_ok_url");
    CHECK(r.sha256[0] == 'b', "asset_usb_ok_sha");

    CHECK((ota_gh_parse_release)(json_full, strlen(json_full), "radex-gw-idf", &r) == OTA_GH_OK, "asset_ble_ok");
    CHECK(r.size == 2103440U, "asset_ble_ok_size");
    CHECK(ends(r.url, "/radex-gw-idf.bin"), "asset_ble_ok_url");
    CHECK(r.sha256[0] == 'a', "asset_ble_ok_sha");

    CHECK((ota_gh_parse_release)(json_ble, strlen(json_ble), "radex-gw-idf-usb", &r) == OTA_GH_E_ASSET, "asset_usb_missing");
    CHECK((ota_gh_parse_release)(json_usb, strlen(json_usb), "radex-gw-idf", &r) == OTA_GH_E_ASSET, "asset_ble_missing");
    CHECK(strstr(ota_gh_err(OTA_GH_E_ASSET, "radex-gw-idf-usb"), "radex-gw-idf-usb.bin") != NULL, "err_names_file");
}
int main(void)
{
    char buf[2048];
    ota_gh_rel_t r;

    /* good release */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", GOOD_DIGEST, 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_OK, "good_ok");
    CHECK(strcmp(r.tag, "v1.14.6") == 0, "good_tag");
    CHECK(r.size == 2002704u, "good_size");
    CHECK(strcmp(r.sha256, "9569da3266c6678ffe2bdf4f45e5ae8d0e04031b2bee79f170fe2ff2c8a79821") == 0, "good_sha");
    CHECK(strcmp(r.url, GOOD_URL) == 0, "good_url");

    /* draft */
    mk(buf, sizeof(buf), "v1.14.6", 1, 0, "radex-gw-idf.bin", GOOD_DIGEST, 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DRAFT, "draft");

    /* prerelease */
    mk(buf, sizeof(buf), "v1.14.6", 0, 1, "radex-gw-idf.bin", GOOD_DIGEST, 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DRAFT, "prerelease");

    /* wrong asset name */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "bootloader.bin", GOOD_DIGEST, 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_ASSET, "no_asset");

    /* digest null */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", "null", 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DIGEST, "digest_null");

    /* digest wrong algo */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin",
       "\"sha512:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DIGEST, "digest_sha512");

    /* digest 63 hex chars */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin",
       "\"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DIGEST, "digest_63");

    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin",
       "\"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", 2002704, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_DIGEST, "digest_65");
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", GOOD_DIGEST, 2002704,
       "https://github.com/evil-user-evil-user/radex-esp32-fake-repo/releases/download/v1.14.6/radex-gw-idf.bin");
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_URL, "url_long_evil");

    /* size 0 */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", GOOD_DIGEST, 0, GOOD_URL);
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_SIZE, "size_zero");

    /* wrong host url */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", GOOD_DIGEST, 2002704,
       "https://evil.example/radex-gw-idf.bin");
    CHECK(ota_gh_parse_release(buf, strlen(buf), &r) == OTA_GH_E_URL, "url_evil");

    /* not json */
    CHECK(ota_gh_parse_release("not json", 8, &r) == OTA_GH_E_JSON, "not_json");

    /* truncated */
    mk(buf, sizeof(buf), "v1.14.6", 0, 0, "radex-gw-idf.bin", GOOD_DIGEST, 2002704, GOOD_URL);
    size_t half = strlen(buf) / 2;
    CHECK(ota_gh_parse_release(buf, half, &r) != OTA_GH_OK, "truncated");

    /* is_newer */
    CHECK(ota_gh_is_newer("v1.14.6", "v1.14.5") == 1,  "newer_1");
    CHECK(ota_gh_is_newer("v1.14.5", "v1.14.5") == 0,  "newer_eq");
    CHECK(ota_gh_is_newer("v1.14.4", "v1.14.5") == 0,  "newer_lt");
    CHECK(ota_gh_is_newer("v1.15.0", "v1.14.9") == 1,  "newer_minor");
    CHECK(ota_gh_is_newer("v1.14.10","v1.14.9") == 1,  "newer_patch10");
    CHECK(ota_gh_is_newer("v1.14.5", "v1.14.5-rc2") == 1, "newer_rc");
    CHECK(ota_gh_is_newer("v1.14.5-rc2","v1.14.5") == 0,  "newer_rc2");
    CHECK(ota_gh_is_newer("latest", "v1.14.5") == -1,   "newer_bad");

    /* due */
    CHECK(ota_gh_due(119, -1) == false,  "due_119");
    CHECK(ota_gh_due(120, -1) == true,   "due_120");
    CHECK(ota_gh_due(1000 + 21599, 1000) == false, "due_21599");
    CHECK(ota_gh_due(1000 + 21600, 1000) == true,  "due_21600");

    /* hex */
    uint8_t d[32];
    for (int i = 0; i < 32; i++) d[i] = (uint8_t)i;
    char hx[65];
    ota_gh_hex(d, hx);
    CHECK(strcmp(hx, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f") == 0, "hex");

    t_asset();
    printf("test_ota_gh: %d fail(s)\n", nfail);
    return nfail;
}
