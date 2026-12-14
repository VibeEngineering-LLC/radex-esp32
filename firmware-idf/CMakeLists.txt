cmake_minimum_required(VERSION 3.16)
# Вариант сборки: usb (основной, без Bluetooth) | ble (универсальный). Файл USB в релизе — копия с именем radex-gw-idf-usb.bin (build.sh).
if(NOT DEFINED RADEX_VARIANT)
    set(RADEX_VARIANT "usb")
endif()
if(NOT RADEX_VARIANT MATCHES "^(usb|ble)$")
    message(FATAL_ERROR "RADEX_VARIANT=${RADEX_VARIANT}: допустимо usb или ble")
endif()
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.${RADEX_VARIANT}")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(radex-gw-idf)   # имя проекта общее: v1.14.3-v1.14.5 принимают по Wi-Fi только его
