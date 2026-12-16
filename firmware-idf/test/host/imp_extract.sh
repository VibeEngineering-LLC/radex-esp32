#!/bin/sh
# Текст обработчика импорта из web_server.c для test_rc15_impcode.c
tr -d '\r' < main/web_server.c | sed -n '/^static esp_err_t import_zero_reply/,/^}/p;/^static esp_err_t handle_history_import_body(httpd_req_t \*req)$/,/^}/p' > /tmp/imp_body.inc
[ -s /tmp/imp_body.inc ]
