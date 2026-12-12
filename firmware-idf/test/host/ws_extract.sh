#!/bin/sh
# Тела функций обработчиков истории из main/web_server.c и main/radon_stats.c — дословно, для поведенческого
# хост-теста test/host/test_ws_out.c (заглушки httpd/NVS/кучи там). Запуск: ws_extract.sh <firmware-idf> <каталог>
# Каждая функция обязана найтись ровно один раз и закончиться строкой "}" — иначе код возврата 1 (тест не собирается).
F=$1; O=$2
mkdir -p "$O" || exit 1
rm -f "$O/ws_ext.inc" "$O/rs_ext.inc"
ex() {
    n=$(tr -d '\r' < "$1" | grep -c "$2")
    [ "$n" = 1 ] || { echo "EXTRACT FAILED: $2 ($n)" >&2; exit 1; }   # stdout ушёл бы в .inc
    tr -d '\r' < "$1" | sed -n "/$2/,/^}/p"
}
W="$F/main/web_server.c"; R="$F/main/radon_stats.c"
{ ex "$W" '^static void ws_assess_params(int32_t \*crl_out, int32_t \*ud_out, int8_t \*restr_out)$' || exit 1
  ex "$W" '^static int ws_send_chunk(void \*ctx, const char \*b, size_t n)$' || exit 1
  ex "$W" '^static esp_err_t handle_export_body(httpd_req_t \*req, uint32_t gen0) {$' || exit 1
  ex "$W" '^static esp_err_t handle_history_range_body(httpd_req_t \*req, uint32_t gen0)$' || exit 1; } > "$O/ws_ext.inc" || exit 1
{ ex "$R" '^static bool rs_fix_tail(const char \*path)$' || exit 1
  ex "$R" '^static bool rs_last_row(const char \*path, int64_t \*ts, float \*v)$' || exit 1; } > "$O/rs_ext.inc" || exit 1
[ "$(grep -c '^}' "$O/ws_ext.inc")" = 4 ] && [ "$(grep -c '^}' "$O/rs_ext.inc")" = 2 ] || { echo "EXTRACT FAILED: границы тел" >&2; exit 1; }
