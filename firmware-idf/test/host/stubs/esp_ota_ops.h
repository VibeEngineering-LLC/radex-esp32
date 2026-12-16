/* заглушка для test_xlog_usb.c: состояние работающего образа и код ответа задаёт тест */
#pragma once
#include "idf_stubs.h"

typedef enum {
    ESP_OTA_IMG_NEW = 0,
    ESP_OTA_IMG_PENDING_VERIFY = 1,
    ESP_OTA_IMG_VALID = 2,
    ESP_OTA_IMG_INVALID = 3,
    ESP_OTA_IMG_ABORTED = 4,
} esp_ota_img_states_t;

typedef struct {
    uint32_t ota_seq;
    uint8_t seq_label[20];
    uint32_t ota_state;
    uint32_t crc;
} esp_ota_select_entry_t;

#define ESP_PARTITION_SUBTYPE_DATA_OTA 0x00

static esp_ota_img_states_t STUB_OTA_STATE __attribute__((unused)) = ESP_OTA_IMG_VALID;
static esp_err_t STUB_OTA_ERR __attribute__((unused)) = ESP_OK;

static inline const esp_partition_t *esp_ota_get_running_partition(void)
{
    return &STUB_PART;
}

static inline esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *st)
{
    (void)p;
    if (STUB_OTA_ERR != ESP_OK) {
        return STUB_OTA_ERR;
    }
    *st = STUB_OTA_STATE;
    return ESP_OK;
}
