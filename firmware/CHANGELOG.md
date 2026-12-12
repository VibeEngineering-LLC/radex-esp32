# История версий: конфигурации ESPHome

Конфигурации `radex_gateway.yaml`, `radex_gateway_v2.yaml` и `archive/v0.3.0-*/radex_gateway.yaml` основаны на
`esp32-generic.yaml` из [esphome/bluetooth-proxies](https://github.com/esphome/bluetooth-proxies) (Apache-2.0) и
изменены: добавлены опрос Radex MR107ion, веб-страница, narodmon.ru; Bluetooth-прокси отключён.

- **v0.5.0** — исправлено получение данных после подключения к прибору.
- **v0.4.2** — плата больше не прерывает настройку Wi-Fi через свою точку доступа.
- **v0.4.0** — конфигурация для ESP32-S3-DevKitC-1 N16R8: прибор находится сам, MAC при сборке не нужен.
- **v0.3** — стабильная версия для ESP32-DevKitC, веб-страница с группами «Данные» и «Сервис».
- **v0.1** — первая версия.
