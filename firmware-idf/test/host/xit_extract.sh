#!/bin/sh
# Тела читателей истории из main/ дословно для test_xh_it.c: один текст компилируется дважды (USB — курсор, иначе — CSV).
# Запуск: xit_extract.sh <firmware-idf> <каталог>
F=$1; O=$2
mkdir -p "$O" || exit 1
ex() {
    t=$(tr -d '\r' < "$1" | sed -n "/$2/,/^}/p")
    [ -n "$t" ] || { echo "EXTRACT FAILED: $2" >&2; exit 1; }
    printf '%s\n' "$t"
}
W="$F/main/web_server.c"; R="$F/main/radon_stats.c"
{ ex "$W" '^static int ws_send_chunk(void \*ctx, const char \*b, size_t n)$' || exit 1
  ex "$W" '^static esp_err_t handle_history_range_body(httpd_req_t \*req, uint32_t gen0)$' || exit 1; } > "$O/body.inc" || exit 1
{ ex "$R" '^\/\* тело расчёта. Источник — параметр' || exit 1
  ex "$R" '^static const hist_agg_t \*rs_agg_get(time_t t_from, time_t t_to)$' || exit 1; } > "$O/rs.inc" || exit 1
