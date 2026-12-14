#include <inttypes.h>
#include "esp_partition.h"
#include "esp_flash.h"
#include "esp_flash_partitions.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xlog_part.h"

static const char *TAG = "xlog";

/* --- Колбэки ops --- */
static const void *probe_find(void *ctx, const char *label) {
    (void)ctx;
    return (const void *)esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
}

static int probe_reg(void *ctx, uint32_t off, uint32_t size, const char *label, int subtype, const void **out) {
    (void)ctx;
    const esp_partition_t *p = NULL;
    esp_err_t e = esp_partition_register_external(NULL, (size_t)off, (size_t)size, label,
                                                  ESP_PARTITION_TYPE_DATA,
                                                  (esp_partition_subtype_t)subtype, &p);
    *out = (const void *)p;
    return (int)e;
}

/* --- Контекст чтения для xlog_scan --- */
typedef struct {
    const esp_partition_t *part;
    uint32_t call_idx;   /* сколько секторов уже прочитано */
} probe_rd_ctx_t;

static int probe_rd(void *ctx, uint32_t off, void *buf, size_t n) {
    probe_rd_ctx_t *c = (probe_rd_ctx_t *)ctx;
    esp_err_t e = esp_partition_read(c->part, (size_t)off, buf, n);
    if (e != ESP_OK) {
        return (int)e;
    }
    c->call_idx++;
    if ((c->call_idx % 64u) == 0u) {
        vTaskDelay(1);   /* разгрузка сторожа */
    }
    return 0;
}

void xlog_probe_run(void) {
    /* 1. Размер флеша */
    uint32_t flash_sz = 0;
    esp_err_t fe = esp_flash_get_size(NULL, &flash_sz);
    if (fe != ESP_OK) {
        ESP_LOGE(TAG, "xlog: флеш get_size: %s", esp_err_to_name(fe));
    } else {
        ESP_LOGI(TAG, "xlog: флеш %" PRIu32 " байт", flash_sz);
    }

    static const struct {
        const char *label;
        uint32_t off;
        uint32_t size;
        int subtype;
    } areas[2] = {
        { "radexlog", XLOG_OFF,  XLOG_SIZE,  XLOG_SUBTYPE },
        { "radexbak", XBAK_OFF,  XBAK_SIZE,  XBAK_SUBTYPE },
    };

    const xlog_part_ops_t ops = { .find = probe_find, .reg = probe_reg, .ctx = NULL };

    for (int i = 0; i < 2; i++) {
        const char *label = areas[i].label;
        const void *out = NULL;
        int rc = xlog_part_open(&ops, label, areas[i].off, areas[i].size, areas[i].subtype, &out);
        if (rc != 0) {
            /* reg вернул код ошибки — переводим в имя */
            esp_err_t ee = (esp_err_t)rc;
            ESP_LOGI(TAG, "xlog: %s reg=%s", label, esp_err_to_name(ee));
            continue;
        }
        /* успех регистрации/нахождения */
        const esp_partition_t *part = (const esp_partition_t *)out;
        ESP_LOGI(TAG, "xlog: %s reg=OK", label);

        uint8_t *buf = (uint8_t *)heap_caps_malloc((size_t)XLOG_SECTOR, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            ESP_LOGE(TAG, "xlog: %s нет памяти для буфера, пропуск", label);
            continue;
        }

        probe_rd_ctx_t rctx;
        rctx.part = part;
        rctx.call_idx = 0;

        int64_t t0 = esp_timer_get_time();
        xlog_scan_t sc = xlog_scan(probe_rd, &rctx, areas[i].size, buf);
        int64_t t1 = esp_timer_get_time();
        int64_t ms = (t1 - t0) / 1000;

        ESP_LOGI(TAG, "xlog: %s секторов=%" PRIu32 " пустых=%" PRIu32
                 " первый_непустой=0x%08x crc=0x%08x err=%d время_мс=%lld",
                 label, sc.sectors, sc.blank,
                 (unsigned)sc.first_nonblank, (unsigned)sc.crc32,
                 sc.err, (long long)ms);

        heap_caps_free(buf);
    }

    /* 3. Проверка пересечения */
    {
        const esp_partition_t *pp = NULL;
        esp_err_t pe = esp_partition_register_external(NULL, (size_t)(XLOG_OFF - 0x1000u), 0x2000u,
                                                       "xprobe", ESP_PARTITION_TYPE_DATA,
                                                       (esp_partition_subtype_t)0x42, &pp);
        ESP_LOGI(TAG, "xlog: пересечение reg=%s", esp_err_to_name(pe));
        if (pe == ESP_OK && pp != NULL) {
            esp_partition_deregister_external(pp);
        }
    }

    /* 4. region_safe */
    size_t safe_addr = (size_t)XLOG_OFF;
    size_t safe_size = (size_t)(XBAK_OFF + XBAK_SIZE - XLOG_OFF);
    bool safe = esp_partition_main_flash_region_safe(safe_addr, safe_size);
    ESP_LOGI(TAG, "xlog: region_safe=%d", (int)safe);
}
