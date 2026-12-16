#pragma once
/* Заглушки ESP-IDF/FreeRTOS/NVS для хост-теста
   radon_stats.c (test/host/test_rs_behav.c). Состояние STUB_* задаёт тест. */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>

/* ===== 1. esp_err ===== */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_NVS_NOT_FOUND 0x1102

static inline const char *esp_err_to_name(esp_err_t e) {
    return (e == 0) ? "ESP_OK" : "ESP_ERR";
}

/* ===== 2. Log capture ===== */
static char STUB_LOG[65536] __attribute__((unused));
static size_t STUB_LOGN __attribute__((unused));

static inline void stub_log(char lvl, const char *tag, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "%c %s: %s\n", lvl, tag, buf);
    size_t len = strlen(buf);
    if (STUB_LOGN + len + 2 <= sizeof(STUB_LOG)) {
        memcpy(STUB_LOG + STUB_LOGN, buf, len);
        STUB_LOG[STUB_LOGN + len] = '\n';
        STUB_LOG[STUB_LOGN + len + 1] = '\0';
        STUB_LOGN += len + 1;   /* NUL — только в конце: поиск идёт по всему журналу */
    }
}

static inline void stub_log_clear(void) {
    STUB_LOGN = 0;
    STUB_LOG[0] = '\0';
}

static inline bool stub_log_has(const char *s) {
    return strstr(STUB_LOG, s) != NULL;
}

#define ESP_LOGE(tag, ...) stub_log('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) stub_log('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) stub_log('I', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) stub_log('D', tag, __VA_ARGS__)

/* ===== 3. Timer, random, heap ===== */
static int64_t STUB_US __attribute__((unused));
static inline int64_t esp_timer_get_time(void) {
    return (STUB_US += 1000);
}

static uint32_t STUB_RND __attribute__((unused)) = 12345;
static inline uint32_t esp_random(void) {
    return STUB_RND++;
}

#define MALLOC_CAP_SPIRAM (1u << 10)
#define MALLOC_CAP_8BIT   (1u << 2)

static inline void *heap_caps_malloc(size_t n, uint32_t caps) {
    (void)caps;
    return malloc(n);
}

static inline void *heap_caps_calloc(size_t c, size_t n, uint32_t caps) {
    (void)caps;
    return calloc(c, n);
}

/* ===== 4. FreeRTOS ===== */
typedef uint32_t    TickType_t;
typedef int         BaseType_t;
typedef unsigned    UBaseType_t;
typedef void       *TaskHandle_t;
typedef void       *SemaphoreHandle_t;
typedef void      (*TaskFunction_t)(void *);

#define pdTRUE  1
#define pdFALSE 0
#define pdPASS  1
#define pdFAIL  0
#define portMAX_DELAY ((TickType_t)0xffffffffu)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m)  ((void)(m))

static int STUB_SEM_OBJ __attribute__((unused));

static inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    return (SemaphoreHandle_t)&STUB_SEM_OBJ;
}

static inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t h, TickType_t t) {
    (void)h; (void)t;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t h) {
    (void)h;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t t) {
    (void)h; (void)t;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h) {
    (void)h;
    return pdTRUE;
}

static inline void vSemaphoreDelete(SemaphoreHandle_t h) {
    (void)h;
}

static BaseType_t STUB_TASK_CREATE __attribute__((unused)) = pdFAIL;

static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                                     uint32_t stack, void *arg,
                                     UBaseType_t prio, TaskHandle_t *out) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio;
    if (STUB_TASK_CREATE == pdPASS) {
        *out = (TaskHandle_t)&STUB_SEM_OBJ;
    }
    return STUB_TASK_CREATE;
}

static inline TaskHandle_t xTaskGetCurrentTaskHandle(void) {
    return (TaskHandle_t)NULL;
}

static int STUB_NOTIFY_GIVE __attribute__((unused));
static inline BaseType_t xTaskNotifyGive(TaskHandle_t h) {
    (void)h;
    STUB_NOTIFY_GIVE++;
    return pdPASS;
}

static inline void vTaskDelay(TickType_t t) {
    (void)t;
}

/* Уведомления — запись и longjmp для выхода из бесконечного цикла задачи */
static TickType_t STUB_WAITS[32] __attribute__((unused));
static int STUB_NWAIT __attribute__((unused));
static int STUB_WAIT_LIMIT __attribute__((unused));
static jmp_buf STUB_JB __attribute__((unused));
static void (*STUB_WAIT_HOOK)(int k) __attribute__((unused));

static inline uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait) {
    (void)clear;
    if (STUB_NWAIT < 32) STUB_WAITS[STUB_NWAIT] = wait;
    int k = STUB_NWAIT++;
    if (STUB_WAIT_LIMIT > 0 && k >= STUB_WAIT_LIMIT) longjmp(STUB_JB, 1);
    if (STUB_WAIT_HOOK) STUB_WAIT_HOOK(k);
    return 1u;
}

/* ===== 5. NVS ===== */
typedef uint32_t      nvs_handle_t;
typedef int           nvs_open_mode_t;
#define NVS_READONLY  0
#define NVS_READWRITE 1

static struct { char key[16]; int64_t v; bool used; } STUB_NVS[16] __attribute__((unused));

static inline void stub_nvs_clear(void) {
    memset(STUB_NVS, 0, sizeof(STUB_NVS));
}

static inline void stub_nvs_set(const char *k, int64_t v) {
    for (int i = 0; i < 16; i++) {
        if (STUB_NVS[i].used && strncmp(STUB_NVS[i].key, k, 15) == 0) {
            STUB_NVS[i].v = v;
            return;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (!STUB_NVS[i].used) {
            strncpy(STUB_NVS[i].key, k, 15);
            STUB_NVS[i].key[15] = '\0';
            STUB_NVS[i].v = v;
            STUB_NVS[i].used = true;
            return;
        }
    }
}

static inline esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h) {
    (void)ns; (void)m;
    *h = 1;
    return ESP_OK;
}

static inline void nvs_close(nvs_handle_t h) { (void)h; }

static inline esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

static inline esp_err_t nvs_get_i64(nvs_handle_t h, const char *key, int64_t *out) {
    (void)h;
    for (int i = 0; i < 16; i++) {
        if (STUB_NVS[i].used && strncmp(STUB_NVS[i].key, key, 15) == 0) {
            *out = STUB_NVS[i].v;
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

static inline esp_err_t nvs_set_i64(nvs_handle_t h, const char *key, int64_t v) {
    (void)h;
    stub_nvs_set(key, v);
    return ESP_OK;
}

static inline esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) {
    (void)h;
    for (int i = 0; i < 16; i++) {
        if (STUB_NVS[i].used && strncmp(STUB_NVS[i].key, key, 15) == 0) {
            *out = (uint8_t)STUB_NVS[i].v;
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

static inline esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) {
    (void)h;
    stub_nvs_set(key, (int64_t)v);
    return ESP_OK;
}

static inline esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    for (int i = 0; i < 16; i++) {
        if (STUB_NVS[i].used && strncmp(STUB_NVS[i].key, key, 15) == 0) {
            STUB_NVS[i].used = false;
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

/* хранится один блоб — первый замер списка rtests (ключ t00); остальные ключи отсутствуют */
static char STUB_T00[128] __attribute__((unused));
static size_t STUB_T00_LEN __attribute__((unused));

static inline esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    (void)h;
    if (strcmp(key, "t00") != 0 || STUB_T00_LEN == 0) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(out, STUB_T00, STUB_T00_LEN);
    *len = STUB_T00_LEN;
    return ESP_OK;
}

static inline esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len) {
    (void)h;
    if (strcmp(key, "t00") == 0 && len <= sizeof STUB_T00) { memcpy(STUB_T00, v, len); STUB_T00_LEN = len; }
    return ESP_OK;
}

/* ===== 6. SPIFFS VFS ===== */
typedef struct {
    const char *base_path;
    const char *partition_label;
    size_t      max_files;
    bool        format_if_mount_failed;
} esp_vfs_spiffs_conf_t;

static esp_err_t STUB_REG_RET __attribute__((unused)) = ESP_OK;
static esp_err_t STUB_REG_RET_FMT __attribute__((unused)) = ESP_OK;
static int STUB_REG_CALLS __attribute__((unused));
static bool STUB_REG_FMT[8] __attribute__((unused));

static inline esp_err_t esp_vfs_spiffs_register(const esp_vfs_spiffs_conf_t *c) {
    if (STUB_REG_CALLS < 8) STUB_REG_FMT[STUB_REG_CALLS] = c->format_if_mount_failed;
    STUB_REG_CALLS++;
    return c->format_if_mount_failed ? STUB_REG_RET_FMT : STUB_REG_RET;
}

static size_t STUB_FS_TOTAL __attribute__((unused)) = 1048576, STUB_FS_USED __attribute__((unused)) = 102400;
static inline esp_err_t esp_spiffs_info(const char *label, size_t *total, size_t *used) {
    (void)label;
    *total = STUB_FS_TOTAL;
    *used  = STUB_FS_USED;
    return ESP_OK;
}

static int STUB_GC __attribute__((unused));
static inline esp_err_t esp_spiffs_gc(const char *label, size_t n) {
    (void)label; (void)n;
    STUB_GC++;
    return ESP_OK;
}

static int STUB_CHECK __attribute__((unused));
static inline esp_err_t esp_spiffs_check(const char *label) {
    (void)label;
    STUB_CHECK++;
    return ESP_OK;
}

/* ===== 7. Partition ===== */
typedef enum { ESP_PARTITION_TYPE_APP = 0, ESP_PARTITION_TYPE_DATA = 1 } esp_partition_type_t;
typedef enum { ESP_PARTITION_SUBTYPE_DATA_SPIFFS = 0x82 } esp_partition_subtype_t;

typedef struct {
    esp_partition_type_t    type;
    esp_partition_subtype_t subtype;
    uint32_t                address;
    uint32_t                size;
    char                    label[17];
} esp_partition_t;

static bool     STUB_PART_PRESENT __attribute__((unused)) = true;
static uint32_t STUB_PART_SIZE    __attribute__((unused)) = 4096;
static long     STUB_PART_DIRTY   __attribute__((unused)) = -1; /* -1 → вся парта 0xFF */
static esp_partition_t STUB_PART  __attribute__((unused));
static int      STUB_PART_READS   __attribute__((unused));

static inline const esp_partition_t *esp_partition_find_first(
    esp_partition_type_t t, esp_partition_subtype_t st, const char *label) {
    if (!STUB_PART_PRESENT) return NULL;
    STUB_PART.type    = t;
    STUB_PART.subtype = st;
    STUB_PART.address = 0;
    STUB_PART.size    = STUB_PART_SIZE;
    snprintf(STUB_PART.label, sizeof(STUB_PART.label), "%s", label);
    return &STUB_PART;
}

static inline esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n) {
    STUB_PART_READS++;
    if ((long)(off + n) > (long)p->size) return ESP_FAIL;
    memset(dst, 0xFF, n);
    if (STUB_PART_DIRTY >= 0 &&
        (long)off <= STUB_PART_DIRTY &&
        STUB_PART_DIRTY < (long)(off + n)) {
        ((uint8_t *)dst)[(size_t)(STUB_PART_DIRTY - (long)off)] = 0x00;
    }
    return ESP_OK;
}

/* ===== 8. HTTP server types ===== */
typedef struct httpd_req { int dummy; } httpd_req_t;
typedef void *httpd_handle_t;
