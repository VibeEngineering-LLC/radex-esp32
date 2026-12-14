// ══════════════════════════════════════════════════════════════════════════
//  main.c — точка входа шлюза Radex MR107ion → Wi-Fi.
//
//  Порядок инициализации важен: NVS нужен и Wi-Fi, и BLE; Wi-Fi поднимается
//  до web-сервера; BLE запускается последним, потому что дальше он живёт
//  своей задачей и переподключается сам.
// ══════════════════════════════════════════════════════════════════════════
#include "sdkconfig.h"
#include "net_config.h"
#include "ble_radex.h"
#include "radex_data.h"
#include "ha_mqtt.h"
#include "log_ring.h"
#include "narodmon.h"
#include "radon_stats.h"
#include "net_time.h"/* net_time_mark_sntp() */
#include "improv_serial.h"/* шаг Б: настройка Wi-Fi по проводу */
#include "poll_cycle.h"
#include "radex_link.h"/* часы прибора для живой точки истории */
#include "http_io_gate.h"/* */
#include "hist_rebase.h"/* пауза переноса меток после отказа записи */
#include "ota_github.h"
#include "xlog.h"/* Э1: журнал дозаписи radexlog */
#include "ota_update.h"/* подтверждение образа после прошивки по сети */

#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_system.h>/* esp_reset_reason() */
#include <nvs_flash.h>
#include <nvs.h>

// Своя сеть — чтобы после каждой перепрошивки не проходить captive-портал заново. Режим ЛОКАЛЬНЫЙ включается ТОЛЬКО
// явно: `.\build.ps1 -LocalWifi` (переменная RADEX_GW_LOCAL_WIFI=1). Дефолт сборки — без сетевых данных.
//
// Условием включения является явный флаг, а не наличие файла `secrets_local.h` (проверка `__has_include`
// недостаточна, так как файл может присутствовать локально, но не предназначен для публикации). Настройка сети
// принадлежит владельцу платы и вносится порталом RadexGW-Setup либо через Web UI.
#if defined(RADEX_GW_LOCAL_WIFI) && __has_include("secrets_local.h")
#  include "secrets_local.h"
// Маркер в .rodata: делает локальный образ узнаваемым сам по себе, без списка
// секретов, — проверяющему не нужно знать, какая именно сеть вшита.
__attribute__((used))
static const char radex_gw_local_build_marker[] =
    "RADEX-GW-LOCAL-BUILD-DO-NOT-PUBLISH";
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "main";

// Точка в историю ставится по СРЕДНЕМУ РАДОНУ — он читается вторым и всегда.
// Привязка к реальному опросу, а не к таймеру: иначе на графике появятся
// «измерения», которых не было (повторённое старое значение выглядит как новое).
// Температура и влажность берутся последние известные; они меняются медленно, и их «возраст»
// в пределах десятков минут для графика несуществен.
#define H_RADON_AVG_PT 0x0040

static void on_measurement(uint16_t handle, float value)
{
    radex_data_put(handle, value);
    if (handle == H_RADON_AVG_PT) {
        radex_data_t d;
        radex_data_get(&d);
        if (d.valid) {
            /* прибор пересчитывает радон циклами 10/20/30/60 мин, а мы
               опрашиваем чаще. Повтор в историю не пишем — иначе одно измерение
               вошло бы в среднее несколько раз и перекосило бы его. */
            if (!poll_cycle_observe(time(NULL), d.radon_last)) return;
            log_ring_hist_push(d.radon_last, d.temperature, d.humidity);
            // На флеш — тем же событием. Точка с несинхронизированным
            // временем внутри модуля отбрасывается: неверная метка отравила бы
            // расчёты средних за периоды.
            int64_t dev = 0;   // часы прибора — только по USB; 0 — неизвестны
            if (!radex_usb_dev_clock_epoch(&dev)) dev = 0;
            /* Э1: журнал radexlog — до SPIFFS и независимо от него (стенд записи сюда не попадает) */
#if !CONFIG_RADEX_VARIANT_USB   /* Э2.2: USB-вариант LIVE не пишет — история из архива прибора */
            xlog_add_live(time(NULL), dev, d.radon_last, d.radon_avg, d.temperature, d.humidity);
#endif
            radon_stats_add(time(NULL), dev, d.radon_last, d.radon_avg,
                            d.temperature, d.humidity);
        }
    }
}

// Записывает сеть в NVS, только если она там ещё не задана: настройки,
// сделанные через портал или Web UI, важнее зашитых и не перетираются.
static void wifi_provision_if_empty(void)
{
#if defined(RADEX_GW_WIFI_SSID)
    // Маркер печатается ЖИВЫМ кодом намеренно: `__attribute__((used))` запрещает выбросить символ компилятору, но не
    // линковщику (`--gc-sections`). Без этой строки маркера в образе не окажется.
    ESP_LOGW(TAG, "%s", radex_gw_local_build_marker);
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    size_t len = 0;
    if (nvs_get_str(h, "ssid", NULL, &len) == ESP_OK && len > 1) {
        nvs_close(h);
        return;                       // сеть уже настроена — не трогаем
    }
    // Ошибки записи проверяем: молча «настроенная» плата, которая на деле
    // не сохранила сеть, уходит в captive-портал без объяснения причины.
    esp_err_t e1 = nvs_set_str(h, "ssid", RADEX_GW_WIFI_SSID);
    esp_err_t e2 = nvs_set_str(h, "pass", RADEX_GW_WIFI_PASS);
    esp_err_t e3 = (e1 == ESP_OK && e2 == ESP_OK) ? nvs_commit(h) : ESP_FAIL;
    nvs_close(h);
    if (e1 != ESP_OK || e2 != ESP_OK || e3 != ESP_OK) {
        ESP_LOGE(TAG, "не удалось записать сеть в NVS (ssid=%s pass=%s commit=%s)",
                 esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3));
        return;
    }
    ESP_LOGI(TAG, "сеть по умолчанию записана в NVS: %s", RADEX_GW_WIFI_SSID);
#endif
}

/* сервер и часовой пояс берутся из настроек, а не зашиты. Причины
   две. Прибор календарного времени не отдаёт вовсе (проверено по карте
   характеристик: t_izm_last — это счётчик секунд от включения), значит метки
   истории целиком держатся на плате. И вторая: без часового пояса плата живёт
   в UTC, а история и заключение читаются человеком по местному времени —
   расхождение в несколько часов выглядит как сбой прибора. */
static char s_ntp_host[64] = "pool.ntp.org";
static char s_tz[48]       = "MSK-3";

void net_time_load_config(void)
{
    nvs_handle_t h;
    if (nvs_open("radon", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(s_ntp_host);
    nvs_get_str(h, "ntp_host", s_ntp_host, &n);
    n = sizeof(s_tz);
    nvs_get_str(h, "tz", s_tz, &n);
    nvs_close(h);
}

const char *net_time_ntp_host(void) { return s_ntp_host; }
const char *net_time_tz(void)       { return s_tz; }

/* Обратный вызов SNTP выполняется в потоке tcpip lwIP (esp_netif_sntp → sntp_sync_time) и срабатывает при каждой
   синхронизации, по умолчанию раз в час. В текущей версии в нём только отметка «синхронизировано» и пробуждение
   задачи time_sync. Ранее здесь же переписывался файл истории, что приводило к блокировке tcpip, цикла событий, Wi-Fi
   и веб-сервера (на плате 05.12 — около 1065 с). Хост-тест test_src_gate следит, чтобы в обратный вызов не вернулись
   файлы, история, журнал и ожидания.
   
   Задача time_sync: приоритет 1 (как hist_maint: перенос не срочный и не должен отнимать время у опроса прибора и
   веб-сервера), без привязки к ядру, стек TS_TASK_STACK — как у hist_maint, которая делает такую же работу с SPIFFS и
   libc (picolibc). Перенос держит мьютекс истории. История занята — повтор через TS_RB_RETRY_BUSY_MS; нет места или
   запись не удалась — следующая попытка не раньше чем через TS_RB_HOLD_FAIL_S (hist_rebase.h). */
#define TS_TASK_STACK 6144

static TaskHandle_t s_ts_task;

static void time_sync_task(void *arg)
{
    (void)arg;
    TickType_t wait = portMAX_DELAY;
    int64_t fail_at = -1;
    for (;;) {
        uint32_t woke = ulTaskNotifyTake(pdTRUE, wait);
        wait = portMAX_DELAY;
        int64_t up = esp_timer_get_time() / 1000000;
        if (!ts_rb_may_try(up, fail_at)) {
            if (woke) ESP_LOGI(TAG, "время получено (перенос меток истории — после паузы за отказом записи)");
            continue;
        }
        // Образ на проверке после OTA (паника сторожа включена) — перенос после подтверждения
        if (ota_verify_pending()) {
            wait = pdMS_TO_TICKS(TS_RB_RETRY_OTA_MS);
            continue;
        }
        // журнал входа и выхода — вне измеряемого пути (строка лога идёт в UART и может ждать его)
        ESP_LOGI(TAG, "перенос меток истории: начало (%s)", woke ? "время получено" : "повтор");
        int64_t t0 = esp_timer_get_time();
        int n = radon_stats_rebase(time(NULL));
        int64_t dt = (esp_timer_get_time() - t0) / 1000;
        ESP_LOGI(TAG, "перенос меток истории: конец, результат %d, %lld мс", n, (long long)dt);
        if (n == HIST_RB_BUSY) wait = pdMS_TO_TICKS(TS_RB_RETRY_BUSY_MS);
        fail_at = n == HIST_RB_FAIL ? up : -1;
        if (n > 0) ESP_LOGI(TAG, "история переведена в реальное время: %d записей", n);
        else if (n == HIST_RB_BUSY) ESP_LOGW(TAG, "перенос меток истории отложен (история занята), повтор через %d с", TS_RB_RETRY_BUSY_MS / 1000);
        else if (n == HIST_RB_FAIL) ESP_LOGE(TAG, "перенос меток истории не удался (место или запись), следующая попытка не раньше чем через %d ч", TS_RB_HOLD_FAIL_S / 3600);
        else if (n == HIST_RB_NOFILE) ESP_LOGW(TAG, "перенос меток истории: файла истории нет или раздел не смонтирован — повтор при следующей синхронизации");
    }
}

// Перенос меток после ручной установки времени (POST /api/time) — той же задачей time_sync, что и после SNTP;
// обработчик веб-сервера только будит её и сразу отвечает. Задача создаётся в init_sntp, до веб-сервера.
void net_time_rebase_kick(void)
{
    if (s_ts_task) xTaskNotifyGive(s_ts_task);
    else ESP_LOGW(TAG, "задачи time_sync нет — относительные метки истории не будут переведены до перезагрузки");
}

static void on_time_synced(struct timeval *tv)
{
    (void)tv;
    net_time_mark_sntp();
    if (s_ts_task) xTaskNotifyGive(s_ts_task);
}

static void init_sntp(void)
{
    net_time_load_config();
    /* Пояс применяем ДО запуска SNTP: localtime() в других задачах может
       сработать раньше первой синхронизации, и без TZ он вернёт UTC. */
    setenv("TZ", s_tz, 1);
    tzset();
    if (!s_ts_task && xTaskCreate(time_sync_task, "time_sync", TS_TASK_STACK, NULL, 1, &s_ts_task) != pdPASS) {
        s_ts_task = NULL;
        ESP_LOGE(TAG, "задача time_sync не создана: относительные метки истории не будут переведены до перезагрузки");
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_ntp_host);
    cfg.sync_cb = on_time_synced;
    esp_netif_sntp_init(&cfg);
}

// причина последнего старта — чтобы отличить SW-рестарт
// (esp_restart/watchdog) от POWERON_RESET (питание снималось физически)
// и от рестарта после прошивки (esptool дёргает EN — тоже не POWERON).
static void log_reset_reason(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    ESP_LOGI(TAG, "причина старта: esp_reset_reason=%d (1=POWERON, 3=SW, "
                  "12=SW_CPU, 14=RTC_SW_CPU, 15=RTCWDT_RTC_RESET)", (int) r);
}

#ifdef RADEX172_STRESS_WRITER
/* Вторая пишущая задача. Штатный писатель (колбэк BLE) пишет редко (~1 раз/час), поэтому не конфликтует с читателем в
   рамках коротких прогонов. /api/compact исполняется той же задачей httpd, что и читатели, сервер сериализует их сам.
   Настоящую гонку создает только отдельная задача.
   
   Стенд пишет в отдельный файл (radon_stats.c переводит `filename` на stress.csv). Важно: уплотнение должно
   использовать `filename`, а не зашитый путь, иначе «безопасный» /api/compact может затронуть основную историю. Перед
   использованием стенда проверить, что все пути к файлам в модуле используют `filename`. */
static void radex172_stress_task(void *arg)
{
    (void)arg;
    unsigned i = 0;
    while (1) {
        radon_stats_add(time(NULL), 0, 100.0f + (i % 50), 110.0f, 25.0f, 50.0f);
        i++;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
#endif

/* Публикации выполняются в отдельной задаче. Подробности — у вызова ниже. */
static void publish_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ha_mqtt_publish();
        narodmon_publish();   // свой срок отправки Народмон считает сам
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Перехват лога в память — ДО остальных подсистем, иначе их собственные
    // сообщения о запуске в браузере не увидеть. Ровно этой слепоты стоила
    // диагностика 27.08: причину отказа приходилось искать по UART.
    log_ring_init();
    log_reset_reason();   /* после log_ring_init — видна в /api/log */
    radex_data_init();
    // История на флеш. Не смонтировалось — плата продолжает работать
    // без хранилища: показания важнее истории, ронять из-за неё сбор данных нельзя.
    if (!radon_stats_init()) {
        ESP_LOGW(TAG, "хранилище истории недоступно — показания не сохраняются");
    }
    /* Э1: журнал radexlog. Диагностика Э0 (xlog_probe_run, полное чтение 4+4 МиБ, ~7 с) из запуска убрана. */
    xlog_start();
    /* poll_cycle_init ОБЯЗАН идти ПОСЛЕ монтирования хранилища —
       он читает последнее записанное значение, чтобы после перезагрузки не
       принять повтор за новое измерение. Стоял раньше, файловой системы ещё
       не было, чтение всегда возвращало «нет данных», и защита от дублей не
       работала ни разу: в файле лежат пять записей одного значения 133.67
       подряд (02:01-02:34 29.08), каждая из которых входит в среднее. */
    ota_boot_check();   /* журнал отката, счёт паролей из RTC, признак «образ на проверке»; задача — ota_health_start */
    poll_cycle_init();
    wifi_provision_if_empty();
    wifi_manager_init();
    ota_health_start();   /* Задача подтверждения образа: выполняется после менеджера сети, читает его группу событий. */
    ota_github_start();   /* проверка релизов GitHub; установка только по кнопке */
    /* шаг Б: Improv Serial поднимается ПОСЛЕ менеджера сети — ему
       нужен готовый STA-интерфейс, — и работает в любом режиме: в портале он и
       нужен больше всего, а на настроенной плате позволяет сменить сеть по
       проводу, не пересаживаясь на её AP. */
    improv_serial_start();
    init_sntp();

    // В режиме первичной настройки порт 80 занят captive-порталом wifi_manager. Поднимать собственный сервер на этом
    // порту нельзя (ошибка listen 112).
    if (wifi_manager_mode() != NET_MODE_SETUP) {
        /* семафор тяжёлой полосы — ДО регистрации обработчиков.
           У http_io_gate есть и ленивое создание, но оно само гонка: два
           первых запроса вошли бы в него одновременно. */
        http_io_gate_init();
        web_server_init();
    } else {
        ESP_LOGW(TAG, "режим первичной настройки: показания по HTTP недоступны, "
                      "подключитесь к точке RadexGW-Setup и задайте сеть");
    }
    /* Подтверждение нового образа выполняется задачей ota_health (ota_update.c) по критериям живости: поток httpd
       активен, задача связи с прибором (link_task) работает, плата подключена к домашней сети, образ прожил
       OTA_HEALTH_MIN_UP_S. В режиме своей точки доступа и первичной настройки образ не подтверждается — при первом
       запуске после OTA происходит откат к прежнему образу. */

#ifdef RADEX172_STRESS_WRITER
    /* Ядро 0: у httpd закреплено ядро 1 (cfg.core_id), нужна ДРУГАЯ задача на
       другом ядре — иначе снова получим сериализацию вместо гонки. */
    xTaskCreatePinnedToCore(radex172_stress_task, "rs172", 4096, NULL, 4, NULL, 0);
    ESP_LOGW(TAG, "#SA-3: ВКЛЮЧЕН стресс-писатель, файл /data/stress.csv");
#endif

    ha_mqtt_start();
    // Народмон: читает свои настройки, но отправку НЕ включает — она выключена
    // после каждой перезагрузки намеренно (см. шапку narodmon.h).
    narodmon_start();

    /* задача публикаций создаётся ДО BLE. Причина: ble_radex_start()
       тогда управление не возвращала — её while(1) опрашивал прибор каждые 100 мс,
       и стоявший ниже хвостовой цикл app_main был недостижим: ha_mqtt_publish()/
       narodmon_publish() не вызывались ни разу. Теперь ble_radex_start() возвращает
       управление (radex_link.c: связь — в задачах ble_main, radex_usb, radex_link),
       порядок оставлен — публикациям своя задача всё равно нужна. Стек 6144 — getaddrinfo и
       сокет narodmon-отправки не помещаются в 4096 с запасом; приоритет 3 —
       ниже задачи переподключения BLE (5), выше main (1). */
    xTaskCreate(publish_task, "publish", 6144, NULL, 3, NULL);

    // в режиме первичной настройки BLE не поднимаем. WiFi и BLE делят
    // одно радио, а непрерывный поиск прибора в эфире отнимает время ровно тогда,
    // когда пользователь подключается к точке доступа и грузит страницу настройки.
    // Прибор в этот момент и не нужен: после сохранения сети плата перезагрузится.
    if (wifi_manager_mode() == NET_MODE_SETUP) {
        ESP_LOGW(TAG, "режим настройки: связь с прибором не запускаю, эфир отдан точке доступа");
    } else {
        ESP_LOGI(TAG, "запускаю связь с прибором");
        ble_radex_start(on_measurement);
        /* (R1): живость связи с прибором отмечает каждый круг link_task (radex_link.c), не этот разовый вызов */
    }

    /* Сюда исполнение доходит только в режиме первичной настройки: BLE тогда не
       запускали и ble_radex_start() не съела задачу. Публикации идут своей
       задачей и от этого цикла не зависят. */
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
