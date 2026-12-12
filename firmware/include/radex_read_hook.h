// ══════════════════════════════════════════════════════════════════════
//  radex_read_hook.h — BLEClientNode для READ_CHAR_EVT
//
//  Radex MR107ion отдаёт значения по чтению (READ), а не уведомлениями.
//  Штатной платформы периодического чтения в ESPHome нет, поэтому узел
//  регистрируется через BLEClientBase::register_ble_node(), а разбор
//  данных выполняется по handle. Типы значений: float32 LE (радон,
//  Бк/м³), int16 LE (температура × 10), uint8 (влажность, %).
// ══════════════════════════════════════════════════════════════════════
#pragma once

#include "esphome/components/ble_client/ble_client.h"
#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include <esp_gattc_api.h>
#include <esp_gap_ble_api.h>
#include <esp_heap_caps.h>// heap_caps_* для лога кучи в interval-лямбде
#include <cstring>

// Bluedroid сам запускает discovery на каждом соединении (auto_disc=TRUE
// по умолчанию); READ встают в очередь за ним, и связь рвётся. Отключается
// недокументированной функцией ESP-IDF.
extern "C" uint8_t BTA_GATTC_AutoDiscoverEnable(uint8_t enable);

namespace esphome {
namespace radex_hook {

// Forward callback — устанавливается из YAML lambda при on_boot
using radex_value_cb_t = void(*)(uint16_t handle, const uint8_t* data, uint16_t len);

// Увеличенный supervision timeout задаётся ПЕРЕД подключением: значения по
// умолчанию (около 6-7 с) не хватает. Функцию вызывать до
// esp_ble_gattc_open(), поэтому она вызывается при определении MAC прибора,
// а не в обработчике OPEN_EVT.
inline void set_long_supervision_timeout(uint64_t mac_u64) {
  esp_bd_addr_t addr;
  for (int i = 0; i < 6; i++) {
    addr[5 - i] = (uint8_t) ((mac_u64 >> (8 * i)) & 0xFF);
  }
  // min/max interval как MEDIUM (7-9 * 1.25ms), latency=0,
  // supervision_tout=3000 * 10ms = 30s (было ~6-7s дефолт).
  esp_err_t e = esp_ble_gap_set_prefer_conn_params(addr, 0x07, 0x09, 0, 3000);
  if (e != ESP_OK) {
    ESP_LOGW("radex_hook", "set_prefer_conn_params failed, ret=%d", e);
  } else {
    ESP_LOGI("radex_hook", "set_prefer_conn_params OK: supervision_timeout=30s");
  }
}

// Цепочка READ по ESP_GATTC_OPEN_EVT, без ожидания on_connect.
//
// Полный service discovery не успевает завершиться за время жизни связи, а
// ATT Read Request по известному handle не требует discovery. BLEClient
// передаёт каждое событие всем BLEClientNode, поэтому чтение запускается
// прямо из OPEN_EVT.
//
// Следующий handle запрашивается сразу после ответа на текущий (успех или
// ошибка), а не по таймеру.
class RadexReadHook : public ble_client::BLEClientNode {
 public:
  void set_callback(radex_value_cb_t cb) { this->cb_ = cb; }
  uint32_t get_read_count() const { return this->read_count_; }
  uint32_t get_err_count() const { return this->err_count_; }
  uint32_t get_open_count() const { return this->open_count_; }

  void gattc_event_handler(esp_gattc_cb_event_t event,
                           esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t* param) override {
    if (!this->auto_disc_off_) {
      // Один раз, на первом событии: приложение уже зарегистрировано, и
      // bta_gattc_enable() больше не сбросит auto_disc.
      BTA_GATTC_AutoDiscoverEnable(0);
      this->auto_disc_off_ = true;
      ESP_LOGW("radex_hook", "*** BTA_GATTC_AutoDiscoverEnable(0) — авто-discovery ВЫКЛЮЧЕН");
    }
    if (event == ESP_GATTC_OPEN_EVT) {
      if (param->open.status != ESP_GATT_OK) return;
      this->open_count_++;
      ESP_LOGI("radex_hook", "OPEN_EVT - starting immediate chained READ (conn_id=%u)",
               param->open.conn_id);
      this->gattc_if_ = gattc_if;
      this->conn_id_ = param->open.conn_id;
      this->cursor_ = 0;
      // Счётчик значений за один цикл (read_count_ накопительный).
      this->cycle_reads_ = 0;
      this->issue_read_(this->cursor_);
      return;
    }
    if (event != ESP_GATTC_READ_CHAR_EVT) return;
    if (param->read.status != ESP_GATT_OK) {
      this->err_count_++;
      ESP_LOGW("radex_hook", "READ h=0x%04X status=%d (err#%u)",
               param->read.handle, param->read.status, this->err_count_);
    } else {
      this->read_count_++;
      this->cycle_reads_++;
      if (this->cb_) {
        this->cb_(param->read.handle, param->read.value, param->read.value_len);
      } else {
        // Debug fallback: hex-dump если callback не зарегистрирован
        char hex[64]; size_t pos = 0;
        for (size_t i = 0; i < param->read.value_len && pos < 60; i++)
          pos += snprintf(hex + pos, 64 - pos, "%02X ", param->read.value[i]);
        ESP_LOGI("radex_hook", "h=0x%04X len=%u %s",
                 param->read.handle, param->read.value_len, hex);
      }
    }
    // Следующий handle сразу: ошибка на одном не останавливает цепочку.
    this->cursor_++;
    if (this->cursor_ < HANDLE_COUNT_) {
      this->issue_read_(this->cursor_);
    } else {
      // Цикл опроса завершён — связь разрывается. Прибор обновляет значения
      // редко, поэтому короткая сессия экономит его батарею и освобождает
      // эфир для Wi-Fi.
      // Разрыв отложен в loop(): разрыв прямо из обработчика GATTC-события
      // оставляет стек в несогласованном состоянии.
      ESP_LOGI("radex_hook", "цикл опроса завершён: %u из %u значений (всего за сеанс %u) — планирую отключение",
               (unsigned) this->cycle_reads_, (unsigned) HANDLE_COUNT_,
               (unsigned) this->read_count_);
      this->want_disconnect_ = true;
    }
  }

  // Вызывается компонентом вне контекста GATTC-события — здесь разрыв связи безопасен.
  void loop() override {
    if (!this->want_disconnect_) return;
    this->want_disconnect_ = false;
    if (this->parent() != nullptr) {
      ESP_LOGI("radex_hook", "отключаюсь до следующего планового опроса");
      this->parent()->disconnect();
    }
  }

 private:
  static constexpr uint8_t HANDLE_COUNT_ = 4;

  void issue_read_(uint8_t idx) {
    // Радон (0x0049) первым - максимальный шанс получить хотя бы его в короткой сессии.
    static const uint16_t handles[HANDLE_COUNT_] = {0x0049, 0x0058, 0x005E, 0x0040};
    esp_err_t e = esp_ble_gattc_read_char(this->gattc_if_, this->conn_id_, handles[idx],
                                          ESP_GATT_AUTH_REQ_NONE);
    if (e != ESP_OK) {
      ESP_LOGW("radex_hook", "issue READ h=0x%04X ret=%d", handles[idx], e);
    }
  }

  radex_value_cb_t cb_ = nullptr;
  uint32_t read_count_ = 0;
  uint32_t cycle_reads_ = 0;  // H55: успешных чтений в ТЕКУЩЕМ цикле
  uint32_t err_count_ = 0;
  uint32_t open_count_ = 0;
  esp_gatt_if_t gattc_if_ = 0;
  uint16_t conn_id_ = 0;
  uint8_t cursor_ = 0;
  bool auto_disc_off_ = false;  // BTA_GATTC_AutoDiscoverEnable(0) вызван
  bool want_disconnect_ = false;  // H51: разрыв запрошен, ждём loop()
};

// Утилиты декодирования (LE)
inline float decode_float_le(const uint8_t* d, uint16_t len) {
  if (len < 4) return NAN;
  float v;
  std::memcpy(&v, d, 4);
  return v;
}
// Signed 16-bit LE (температура × 10, в том числе отрицательная).
// При len < 2 возвращает 0: длину проверяет вызывающий код.
inline int16_t decode_i16_le(const uint8_t* d, uint16_t len) {
  if (len < 2) return 0;
  int16_t v;
  std::memcpy(&v, d, 2);
  return v;
}


}  // namespace radex_hook
}  // namespace esphome
