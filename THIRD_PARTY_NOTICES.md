# Third-party notices / Сторонние компоненты

Условия ниже относятся к сторонним частям конфигураций и бинарных прошивок, собранных из этого репозитория. Собственный код проекта — по `LICENSE`.
The terms below apply to third-party parts of the configurations and of the binary firmware built from this repository. The project's own code is covered by `LICENSE`.

Перечень компонентов может быть неполным; условия каждого компонента действуют независимо от того, назван ли он здесь.
The list of components may be incomplete; the terms of each component apply whether or not it is named here.

## esphome/bluetooth-proxies — Apache-2.0

Конфигурации `firmware/radex_gateway.yaml`, `firmware/radex_gateway_v2.yaml` и `firmware/archive/v0.3.0-*/radex_gateway.yaml` построены на `esp32-generic/esp32-generic.yaml` из https://github.com/esphome/bluetooth-proxies и изменены (изменения описаны в заголовках файлов и в `firmware/CHANGELOG.md`).
The configurations are based on `esp32-generic/esp32-generic.yaml` from that repository and have been modified (changes are described in the file headers and in `firmware/CHANGELOG.md`).

Text: [`LICENSES/Apache-2.0.txt`](LICENSES/Apache-2.0.txt).

## Прошивки, собранные из конфигураций ESPHome / ESPHome firmware

- **ESPHome** — Copyright (c) 2019 ESPHome. C++/runtime — GPL-3.0, Python — MIT. Бинарная прошивка, собранная из этих конфигураций, распространяется на условиях GPL-3.0 / such binaries are distributed under GPL-3.0. Text: [`LICENSES/GPL-3.0.txt`](LICENSES/GPL-3.0.txt).
  Соответствующие исходные тексты / corresponding source: этот репозиторий и https://github.com/esphome/esphome.
- **Arduino core for ESP32** (конфигурации с `framework: arduino`) — LGPL-2.1-or-later. https://github.com/espressif/arduino-esp32. Text: [`LICENSES/LGPL-2.1.txt`](LICENSES/LGPL-2.1.txt).
- **ESPAsyncWebServer, AsyncTCP** (веб-сервер в сборках arduino) — LGPL-3.0. Text: [`LICENSES/LGPL-3.0.txt`](LICENSES/LGPL-3.0.txt), [`LICENSES/GPL-3.0.txt`](LICENSES/GPL-3.0.txt).
- **ArduinoJson** — MIT, Copyright (c) Benoit Blanchon. Text: [MIT](#mit).
- **ESP-IDF и его компоненты** — см. ниже / see below.

## Прошивки ESP-IDF / ESP-IDF firmware

- **ESP-IDF** (скрипты сборки этого репозитория используют образ `espressif/idf:v6.1`) — Apache-2.0, Espressif Systems (Shanghai) CO LTD. https://github.com/espressif/esp-idf
- **espressif/mdns**, **espressif/mqtt**, **espressif/usb_host_cdc_acm**, **espressif/usb** — Apache-2.0, Espressif Systems (Shanghai) CO LTD. https://components.espressif.com
- **espressif/cjson** — MIT, Copyright (c) 2009-2017 Dave Gamble and cJSON contributors.
- **SPIFFS** (файловая система раздела истории / file system of the history partition) — MIT, Copyright (c) 2013-2017 Peter Andersson. https://github.com/pellepl/spiffs. Text: [`LICENSES/ESP-IDF-components.md`](LICENSES/ESP-IDF-components.md#text-65).

## ESP-IDF и компоненты в составе прошивок / ESP-IDF and bundled components

FreeRTOS (MIT), lwIP (BSD-3-Clause), Mbed TLS (Apache-2.0), wpa_supplicant (BSD-3-Clause), библиотеки Wi-Fi, PHY и Bluetooth от Espressif (Apache-2.0), стек Bluetooth Bluedroid или NimBLE (Apache-2.0; в USB-версии ESP-IDF его нет), библиотека языка C из тулчейна (лицензии типа BSD) и другие.
Тексты / texts: [`LICENSES/ESP-IDF-components.md`](LICENSES/ESP-IDF-components.md), [`LICENSES/Apache-2.0.txt`](LICENSES/Apache-2.0.txt).

<a id="mit"></a>
## MIT License

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
