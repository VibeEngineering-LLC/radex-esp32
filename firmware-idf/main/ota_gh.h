#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include "ota_github_parse.h"

// файл релиза — "<имя проекта>.bin": каждый вариант берёт только свой
#define OTA_GH_URL_PREFIX "https://github.com/VibeEngineering-LLC/radex-esp32/releases/download/"
#define OTA_GH_FIRST_S 120
#define OTA_GH_PERIOD_S (6 * 3600)

typedef struct { char tag[32]; char url[256]; char sha256[65]; uint32_t size; } ota_gh_rel_t;
enum { OTA_GH_OK = 0, OTA_GH_E_JSON, OTA_GH_E_DRAFT, OTA_GH_E_TAG, OTA_GH_E_ASSET, OTA_GH_E_DIGEST, OTA_GH_E_SIZE, OTA_GH_E_URL };

static inline int ota_gh_parse_release(const char *json, size_t len, const char *project, ota_gh_rel_t *out)
{
    char asset[48];
    snprintf(asset, sizeof(asset), "%.32s.bin", project);
    memset(out, 0, sizeof(*out));

    const char *os, *oe;
    if (!ota_gh__nth_object(json, len, 0, &os, &oe))
        return OTA_GH_E_JSON;

    if (ota_gh__bool_field(os, oe, "\"draft\"") ||
        ota_gh__bool_field(os, oe, "\"prerelease\""))
        return OTA_GH_E_DRAFT;

    size_t tl;
    const char *tv = ota_gh__string_field(os, oe, "\"tag_name\"", &tl);
    if (!tv || tl == 0 || tl > 31)
        return OTA_GH_E_TAG;
    memcpy(out->tag, tv, tl);
    out->tag[tl] = '\0';

    const char *ak = ota_gh__find_key(os, oe, "\"assets\"");
    if (!ak)
        return OTA_GH_E_ASSET;

    size_t alen = (size_t)(oe - ak);
    for (size_t i = 0; ; i++) {
        const char *as, *ae;
        if (!ota_gh__nth_object(ak, alen, i, &as, &ae))
            return OTA_GH_E_ASSET;

        size_t nl;
        const char *nv = ota_gh__string_field(as, ae, "\"name\"", &nl);
        if (!nv || nl != strlen(asset) ||
            memcmp(nv, asset, nl) != 0)
            continue;

        /* size */
        const char *sk = ota_gh__find_key(as, ae, "\"size\"");
        if (!sk)
            return OTA_GH_E_SIZE;
        const char *p = sk + 6;
        while (p < ae && *p == ' ') p++;
        if (p >= ae || *p != ':') return OTA_GH_E_SIZE;
        p++;
        while (p < ae && *p == ' ') p++;
        if (p >= ae || *p < '0' || *p > '9') return OTA_GH_E_SIZE;
        unsigned long sv = strtoul(p, NULL, 10);
        if (sv == 0) return OTA_GH_E_SIZE;
        out->size = (uint32_t)sv;

        /* digest */
        size_t dl;
        const char *dv = ota_gh__string_field(as, ae, "\"digest\"", &dl);
        if (!dv)
            return OTA_GH_E_DIGEST;
        if (dl != 7 + 64)
            return OTA_GH_E_DIGEST;
        if (memcmp(dv, "sha256:", 7) != 0)
            return OTA_GH_E_DIGEST;
        for (int j = 0; j < 64; j++) {
            if (!isxdigit((unsigned char)dv[7 + j]))
                return OTA_GH_E_DIGEST;
        }
        memcpy(out->sha256, dv + 7, 64);
        out->sha256[64] = '\0';

        /* browser_download_url */
        size_t ul;
        const char *uv = ota_gh__string_field(as, ae, "\"browser_download_url\"", &ul);
        if (!uv)
            return OTA_GH_E_URL;
        size_t plen = strlen(OTA_GH_URL_PREFIX);
        if (ul > 255 || ul < plen || memcmp(uv, OTA_GH_URL_PREFIX, plen) != 0)
            return OTA_GH_E_URL;
        memcpy(out->url, uv, ul);
        out->url[ul] = '\0';

        return OTA_GH_OK;
    }
}

static inline int ota_gh_is_newer(const char *latest_tag, const char *current)
{
    if (!latest_tag || !current)
        return -1;
    char lb[80], cb[80];
    snprintf(lb, sizeof(lb), "firmware-%s", latest_tag);
    snprintf(cb, sizeof(cb), "firmware-%s", current);
    ota_gh_version_t lv, cv;
    if (!ota_gh_version_parse_tag(lb, &lv))
        return -1;
    if (!ota_gh_version_parse_tag(cb, &cv))
        return -1;
    int c = ota_gh_version_cmp(&lv, &cv);
    return c > 0 ? 1 : 0;
}

static inline bool ota_gh_due(int64_t now_s, int64_t last_s)
{
    if (last_s < 0)
        return now_s >= OTA_GH_FIRST_S;
    return now_s - last_s >= OTA_GH_PERIOD_S;
}

static inline void ota_gh_hex(const uint8_t d[32], char out[65])
{
    static const char hc[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i]     = hc[d[i] >> 4];
        out[2 * i + 1] = hc[d[i] & 0x0f];
    }
    out[64] = '\0';
}

static inline const char *ota_gh_err(int rc, const char *project)
{
    static char miss[80];
    snprintf(miss, sizeof(miss), "в релизе нет %.32s.bin", project);
    switch (rc) {
    case OTA_GH_OK:      return "ok";
    case OTA_GH_E_JSON:  return "некорректный JSON";
    case OTA_GH_E_DRAFT: return "релиз draft или prerelease";
    case OTA_GH_E_TAG:   return "некорректный tag_name";
    case OTA_GH_E_ASSET: return miss;
    case OTA_GH_E_DIGEST:return "в релизе нет SHA256 образа";
    case OTA_GH_E_SIZE:  return "некорректный size образа";
    case OTA_GH_E_URL:   return "некорректный URL образа";
    default:             return "неизвестная ошибка";
    }
}
