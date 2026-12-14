// Обновление прошивки с GitHub: проверка релиза раз в 6 часов и по кнопке, установка только по кнопке.
#pragma once
#include <esp_http_server.h>

void ota_github_start(void);                          // после менеджера сети
esp_err_t ota_gh_http_get(httpd_req_t *req);          // GET  /api/ota/github
esp_err_t ota_gh_http_check(httpd_req_t *req);        // POST /api/ota/github/check
esp_err_t ota_gh_http_install(httpd_req_t *req);      // POST /api/ota/github/install
