# REQUIRES намеренно не задаётся. Компонент main по умолчанию зависит от всех компонентов сборки; явный список обрезал
# зависимости и ломал линковку Bluedroid — undefined reference to esp_ble_gattc_open.
# Два варианта (build.sh, RADEX_VARIANT): ble — в образе оба канала связи с прибором, usb — только USB, без Bluetooth.
# Внешние функции ble_radex.h / ble_radex_journal.h реализует radex_link.c; BLE- и USB-модули собираются
# с -include link_rename_*.h и получают внутренние имена bleimpl_* / usbimpl_*.
# Всё выше шва (веб, API, история, журнал) не меняется.
set(ble_srcs)
if(NOT CONFIG_RADEX_VARIANT_USB)   # Bluetooth: связь, журнал по BLE, смена прибора по MAC
    set(ble_srcs "ble_radex.c" "ble_radex_journal.c" "target_label.c" "target_switch.c")
else()                             # Э2: копия истории из журнала (PSRAM), замеры в NVS — только USB
    set(ble_srcs "xh.c")
endif()
idf_component_register(
    SRCS
        "main.c"
        "radex_link.c"            # выбор канала (USB есть -> USB, иначе BLE)
        ${ble_srcs}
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
        "xlog_probe.c"            # Э0: диагностика области (из запуска убрана в Э1, функция оставлена)
        "xlog.c"                  # Э1: журнал radexlog (логика — xlog_rec.h / xlog_ring.h, хост-тесты)
        "poll_cycle.c"
        "log_ring.c"
        "wifi_manager.c"
        "improv_serial.c"
        "net_time.c"
        "http_io_gate.c"
        "radex_journal_parse.c"   # чистый разбор, хост-тест test/host
        "radex_journal_track.c"   # привязка квитанций/notify к шагу, хост-тест
        "label_utf8.c"            # имя замера с кириллицей, хост-тест
        "ota_github.c"            # обновление с GitHub по кнопке (разбор — ota_gh.h, хост-тест)
        "ota_update.c"            # v1.14.2-rc2: прошивка по сети с паролем и откатом (логика — ota_check.h, хост-тест)
        # radon_test_guard.h — static inline, отдельного .c нет
    INCLUDE_DIRS "."
    EMBED_FILES
        "../web/index.html.gz"    # сжатая страница + web/index_etag.h от build_page.py
        "../web/setup.html"
)

if(NOT CONFIG_RADEX_VARIANT_USB)
    set_source_files_properties("ble_radex.c" "ble_radex_journal.c" PROPERTIES
        COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/link_rename_ble.h")
endif()
# метка варианта (проверка обновлений) обязана соответствовать составу образа; -u держит её в образе
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u radex_variant_desc")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if((RADEX_VARIANT STREQUAL "usb" AND NOT CONFIG_RADEX_VARIANT_USB)
            OR (NOT RADEX_VARIANT STREQUAL "usb" AND CONFIG_RADEX_VARIANT_USB))
        message(FATAL_ERROR "RADEX_VARIANT=${RADEX_VARIANT} не совпадает с CONFIG_RADEX_VARIANT_USB (удалите sdkconfig каталога сборки)")
    endif()
endif()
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
