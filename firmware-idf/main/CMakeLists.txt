# REQUIRES намеренно не задаётся. Компонент main по умолчанию зависит от всех компонентов сборки; явный список обрезал
# зависимости и ломал линковку Bluedroid — undefined reference to esp_ble_gattc_open.
# Универсальная сборка: в образе оба канала связи с прибором. Внешние функции ble_radex.h / ble_radex_journal.h
# реализует диспетчер radex_link.c; BLE- и USB-модули собираются с -include link_rename_*.h и получают внутренние
# имена bleimpl_* / usbimpl_*.
# Всё выше шва (веб, API, история, журнал) не меняется.
idf_component_register(
    SRCS
        "main.c"
        "radex_link.c"            # выбор канала (USB есть -> USB, иначе BLE)
        "ble_radex.c"
        "ble_radex_journal.c"
        "radex_usb.c"             # USB-host, прибор CDC-ACM ABBA:A204
        "radex_ekosf.c"           # кадр EKOSF + RPC, хост-тест test/host
        "radex_archive.c"         # v1.14.0: чтение архива потоком, дедуп, ёмкость — хост-тест test/host
        "radex_archive_job.c"     # v1.14.0: задание «загрузить весь архив по USB» (PSRAM, задача radex_usb)
        "hist_merge.c"            # v1.14.0 r2: слияние истории по времени (чистая логика, хост-тест test/host)
        "hist_swap.c"             # v1.14.0 r4: безопасная замена файла и восстановление (чистая логика, хост-тест test/host)
        "radex_data.c"
        "web_server.c"
        "ha_mqtt.c"
        "narodmon.c"
        "radon_stats.c"
        "poll_cycle.c"
        "log_ring.c"
        "wifi_manager.c"
        "improv_serial.c"
        "net_time.c"
        "http_io_gate.c"
        "radex_journal_parse.c"   # чистый разбор, хост-тест test/host
        "radex_journal_track.c"   # привязка квитанций/notify к шагу, хост-тест
        "target_label.c"          # имя замера и сравнение MAC, хост-тест
        "target_switch.c"         # смена прибора с сохранением замера
        "label_utf8.c"            # имя замера с кириллицей, хост-тест
        "ota_update.c"            # v1.14.2-rc2: прошивка по сети с паролем и откатом (логика — ota_check.h, хост-тест)
        # radon_test_guard.h — static inline, отдельного .c нет
    INCLUDE_DIRS "."
    EMBED_FILES
        "../web/index.html.gz"    # сжатая страница + web/index_etag.h от build_page.py
        "../web/setup.html"
)

set_source_files_properties("ble_radex.c" "ble_radex_journal.c" PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/link_rename_ble.h")
set_source_files_properties("radex_usb.c" PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/link_rename_usb.h")

# ── Локальная сборка «для себя» ───────────────────────────────────
# Определение RADEX_GW_LOCAL_WIFI включает в main.c подключение
# main/secrets_local.h, то есть кладёт в образ реальные SSID и пароль.
# Задаётся ТОЛЬКО кэш-переменной CMake из build.sh (`idf.py -DRADEX_GW_LOCAL_WIFI=1`);
# значение всегда передаётся явно (0 или 1), поэтому старое значение в кэше
# не переживает следующую сборку — «забыл сбросить» здесь невозможно.
# Публиковать такой образ нельзя: он помечен маркером в .rodata и отвергается
# гейтом scripts/check_binary_secrets.py.
if(RADEX_GW_LOCAL_WIFI)
    message(WARNING
        "RADEX_GW_LOCAL_WIFI=1: в образ попадут сетевые данные из "
        "main/secrets_local.h. Такой образ НЕ ПУБЛИКОВАТЬ.")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RADEX_GW_LOCAL_WIFI=1)
endif()
