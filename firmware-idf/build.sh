#!/bin/sh
# build.sh — петля сборки radex-idf в Docker с КОМПАКТНЫМ отчётом об ошибках.
# Смысл: idf.py при ошибке линковки печатает километровую команду ld (десятки тысяч
# символов). Тащить это в контекст нельзя — скрипт выжимает только суть.
# Запуск (из PowerShell, путь с кириллицей): см. build.ps1 рядом.
set -e
LOG=/project/build_last.log
: > "$LOG"
. /opt/esp/idf/export.sh > /dev/null 2>&1
cd /project
# Страница собирается из web/index.src.html и web/styles/*.css скриптом
# build_page.py; готовый web/index.html — продукт сборки, в репозитории он не
# хранится (иначе каждая правка стиля давала бы конфликт в 370 КБ). CMake его
# встраивает через EMBED_FILES, поэтому генерация обязана идти ДО ЛЮБОГО запуска
# CMake, включая idf.py set-target: без неё свежий клон репозитория не собирается
# вовсе (проверено на git archive 19.09: set-target падал на «Cannot find source
# file: web/index.html.gz»).
if [ -f web/build_page.py ]; then
  (cd web && python3 build_page.py) >> "$LOG" 2>&1 || { echo "BUILD_FAILED: не собралась страница"; tail -5 "$LOG"; exit 1; }
fi
# Целевой чип: переменная окружения RADEX_TARGET (esp32s3 | esp32c3), дефолт esp32s3.
# Смена цели требует удалить build-<вариант>/sdkconfig — он привязан к чипу.
TARGET="${RADEX_TARGET:-esp32s3}"
# Вариант: usb (основной, без Bluetooth) | ble (универсальный). У каждого свой каталог и свой sdkconfig.
VARIANT="${RADEX_VARIANT:-usb}"
B="build-$VARIANT"
# Локальный режим: по умолчанию ВЫКЛЮЧЕН, то есть сетевые данные
# в образ не попадают. Значение передаётся в CMake ЯВНО при каждой сборке —
# ноль тоже: иначе единица осталась бы в кэше CMakeCache.txt и следующая
# «обычная» сборка молча собралась бы с кредами.
LOCAL_WIFI="${RADEX_GW_LOCAL_WIFI:-0}"
rm -f "/project/$B/LOCAL_BUILD_DO_NOT_PUBLISH"
if [ "$LOCAL_WIFI" != "0" ]; then
  echo "ВНИМАНИЕ: локальная сборка с сетевыми данными — ПУБЛИКАЦИИ НЕ ПОДЛЕЖИТ"
fi
if idf.py -B "$B" -DSDKCONFIG="$B/sdkconfig" -DIDF_TARGET="$TARGET" -DRADEX_VARIANT="$VARIANT" \
     -DRADEX_GW_LOCAL_WIFI="$LOCAL_WIFI" build >> "$LOG" 2>&1; then
  if [ "$LOCAL_WIFI" != "0" ]; then
    echo "локальная сборка: в образе реальная сеть, публиковать нельзя" \
      > "/project/$B/LOCAL_BUILD_DO_NOT_PUBLISH"
  fi
  # имя файла USB в релизе своё; внутри образа проект тот же (radex-gw-idf)
  if [ "$VARIANT" = usb ]; then cp "$B/radex-gw-idf.bin" "$B/radex-gw-idf-usb.bin"; fi
  echo "BUILD_OK ($VARIANT)"
  grep -E "Project build complete|Successfully created|binary size" "$LOG" | tail -3
  exit 0
fi
echo "BUILD_FAILED"
echo "--- compile errors ---"
grep -E "error:|Error |FAILED:" "$LOG" | grep -v "^ccache" | head -20
echo "--- undefined refs (уникальные символы) ---"
grep -oE "undefined reference to \`[^']+'" "$LOG" | sort -u | head -20
echo "--- context ---"
grep -B2 -A4 "error:" "$LOG" | grep -vE "^\s*ccache|^:|-I/opt|-L/opt" | head -30
exit 1
