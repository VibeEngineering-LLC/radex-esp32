
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <math.h>   /* sqrt в критерии (1) методики */
#include "radon_method.h"/* порог правила §7.1.2 — 10 месяцев */
#include "label_utf8.h"/* имя замера с кириллицей, JSON-экранирование */
#include "radon_test_guard.h"/* защита от молчаливого перезапуска идущего теста */
#include "journal_calib.h"/* калибровка времени журнала + дедуп */
#include "hist_space.h"/* место в истории, прореживание заранее */
#include "hist_swap.h"/* r4: безопасная замена файла и восстановление */
#include "radex_archive.h"/* r4: сопоставление записей журнала/архива с историей (radex_arch_mark) */
#include "hist_rebase.h"/* перенос относительных меток — в задаче time_sync, без переписи впустую */
#include "fs_guard.h"/* завершение записи на SPIFFS: fsg_close_write */
#include "hist_wr.h"/* дозапись с восстановлением после отказа SPIFFS */
#include "ota_update.h"/* ota_verify_pending — долгая работа с флешем после подтверждения образа */
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>/* перенос меток на месте — open/lseek/write */
#include <unistd.h>
#include <esp_random.h>/* номер включения для меток p/r */
#include "net_time.h"/* источник времени платы -> tsrc */
#include <esp_spiffs.h>
#include "sdkconfig.h"
#if CONFIG_RADEX_VARIANT_USB
#include "xh.h"
#include "xh_it.h"
/* Э2.7: SPIFFS в USB-варианте не монтируется — вызовы заглушены, символов SPIFFS в образе нет */
static inline esp_err_t rs_spiffs_off(void) { return ESP_ERR_NOT_SUPPORTED; }   /* вызов, не выражение без эффекта */
#define esp_vfs_spiffs_register(c) ((void)(c), rs_spiffs_off())
#define esp_spiffs_info(l, t, u) ((void)(l), (void)(t), (void)(u), rs_spiffs_off())
#define esp_spiffs_gc(l, n) ((void)(l), (void)(n), rs_spiffs_off())
#define esp_spiffs_check(l) ((void)(l), rs_spiffs_off())
#endif
#include <esp_partition.h>/* проверка, что раздел истории стёрт целиком (форматирование только тогда) */
#include <esp_timer.h>/* относительные метки до синхронизации */
#include <stdlib.h>
#include <esp_heap_caps.h>/* буферы переноса меток */
#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>   /* ESP_ERR_NVS_NOT_FOUND */
#include <dirent.h>/* обход /data за файлами замеров */
#include "radon_stats.h"

void radon_stats_bump_generation(void);   /* тело ниже */
static const char *TAG = "radon_stats";
static bool mounted = false;
static int s_mount_err = 0;   /* esp_err_t отказа монтирования; 0 — смонтировано. Плата без истории показывает это в /api/stats */
static int s_agg_open_err = 0; /* errno последнего отказа чтения истории для /api/stats (0 — файл открылся или пуст) */
/* файл истории не открылся или не прочитался, и это не «файла нет» (ENOENT): хранилище неисправно, а не пусто */
static bool rs_agg_faulty(void) { return s_agg_open_err != 0 && s_agg_open_err != ENOENT; }
/* Единственный источник имени файла истории в модуле. Переключателя сборки
   здесь больше нет: отладочный переключатель в публикуемой прошивке не нужен. */
static const char *filename = "/data/radon.csv";

#if CONFIG_RADEX_VARIANT_USB
#define RS_HAVE() (xh_ready())
#else
#define RS_HAVE() (mounted)
#endif
/* Э2.6: читатель истории. BLE — файл; USB — поток копии: radon.csv — вся копия, test_<start>.csv — окно замера из NVS. */
FILE *radon_stats_hist_fopen(const char *path) {
    if (path == NULL) path = filename;
#if CONFIG_RADEX_VARIANT_USB
    if (strcmp(path, filename) == 0) return xh_open(INT64_MIN, INT64_MAX);
    long long s = 0;
    int64_t end = 0;
    if (sscanf(path, "/data/test_%lld.csv", &s) == 1 && s > 0 && xh_test_find((int64_t)s, &end))
        return xh_open((int64_t)s, end > 0 ? end : INT64_MAX);
    errno = ENOENT;
    return NULL;
#else
    return fopen(path, "r");
#endif
}
// Формат файла содержит шесть колонок: пять основных и шестую (вес — число исходных измерений в строке),
// которая присутствует в заголовке и каждой строке. Строки старого формата (пять колонок) читаются, их вес
// принимается равным единице.
// : добавлены поля dev_time (часы прибора) и tsrc (источник метки time) в hist_merge.h; строки без этих полей
// остаются шестиколоночными, заголовок версий до rc8 («…,n») принимается как есть.
#define RADON_CSV_HEADER RADON_CSV_HEADER_TXT

/* учёт строк с относительной меткой (отрицательной — секунды от включения, пока часы не известны). Любая
   такая строка в любом файле — повод для следующего прохода переноса (hist_rebase.h, radon_stats_rebase). */
static ts_neg_t s_neg = TS_NEG_INIT;

/* номер включения (esp_random в radon_stats_init) для меток p<B>+<U>; смещение — rs_boot_off (после s_wq_mux). */
static uint32_t s_boot_id;
static bool rs_boot_off(bool clock_ok, int64_t now, int64_t up, int64_t *off);

/* определены ниже (перенос меток) — нужны в radon_stats_init, в прореживании и в уплотнении. */
static int rs_rb_offs_load(hist_rb_off_t *t);
static int rs_rb_recover_boot(void);
static void rs_rb_mark_read_error(const char *what);
// Готовая строка в файл; строка с относительной меткой открывает учёт переноса.
static void rs_write_line(FILE *f, const char *b, long long ts)
{
    if (ts < 0) ts_neg_produced(&s_neg);
    fputs(b, f);
}

// колонки dev_time и tsrc — из самой строки (hist_row_fmt; без них — шесть колонок, как прежде).
static void radon_csv_write_row(FILE *f, const radon_row_t *r, unsigned w)
{
    radon_arch_row_t a = { (int64_t)r->ts, r->radon, r->radon_avg, r->temp, r->hum };
    hist_tail_t tl = { r->dev != 0, (int64_t)r->ts - r->dev, r->src };
    char b[HIST_RB_LINE];
    bool cut = false;
    if (!hist_row_fmt_fit(b, sizeof(b), &a, w, &tl, &cut)) {   // Если строка не помещается в буфер даже без хвоста, запись не выполняется.
        ESP_LOGE(TAG, "история: строка %lld длиннее %u Б — не записана", (long long)r->ts, (unsigned)sizeof(b));
        return;
    }
    if (cut) ESP_LOGW(TAG, "история: строка %lld записана без колонок dev_time/tsrc (длиннее %u Б)", (long long)r->ts,
                      (unsigned)sizeof(b));
    rs_write_line(f, b, (long long)r->ts);
}

// живая точка для записи — часы прибора, секунда работы для метки p/r, источник метки time.
static hist_wr_item_t rs_item(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum)
{
    hist_wr_item_t it = { .ts = (int64_t)ts, .radon = radon, .radon_avg = radon_avg, .temp = temp, .hum = hum, .aux = 0,
                          .kind = HIST_WR_HIST, .dev = dev, .up = ts < 0 ? -(int64_t)ts : 0, .src = 'u' };
    net_time_source_t s = net_time_source();
    if (ts < 0) it.src = 'p';
    else if (s == TIME_SRC_SNTP) it.src = 'n';
    else if (s == TIME_SRC_BROWSER) it.src = 'b';
    else if (s == TIME_SRC_MANUAL) it.src = 'm';
    return it;
}

static inline bool hum_valid(float h)
{
    return !isnan(h) && 0.0f <= h && h <= 100.0f;
}

static inline bool temp_valid(float t)
{
    return !isnan(t) && -60.0f <= t && t <= 90.0f;
}

/* r2: тела — в конце файла (слияние истории, дозапись с проверкой хвоста, восстановление после сбоя) */
static bool rs_append_rows(const char *path, const radon_arch_row_t *rows, uint32_t n, const hist_tail_t *tl);
static int rs_mrg_recover(void);
static bool rs_main_create_allowed(void);   /* нет ли рядом с отсутствующим radon.csv файлов семьи слияния */
static void rs_discard_neu(const char *neu, const char *wip);
static bool rs_swap_file(const char *dst, const char *tmp);   /* безопасная замена: hist_swap.c */
static bool rs_last_row(const char *path, int64_t *ts, float *v);   /* последняя строка истории */
#include "hist_agg.h"/* однопроходный агрегат истории для /api/stats */
#include "dev_session.h"   /* окно оценки: замер пользователя, иначе сеанс прибора, иначе вся история */
static int64_t s_dev_start;   /* начало сеанса прибора (эпоха платы), 0 — неизвестно; под мьютексом истории */
/* Дозапись живой точки с восстановлением после отказа SPIFFS (hist_wr.h). Реализована очередь и обслуживание раздела
   в отдельной задаче, однопроходный /api/stats (hist_agg.h). Тела функций — после rs_append_rows. */
static int rs_wr_write(void *c, hist_wr_item_t *it);
static bool rs_wr_try(hist_wr_item_t *it);
static void rs_wr_defer(const hist_wr_item_t *it, bool failed);
static void rs_wr_defer_new(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum);
static bool rs_wr_test_item(hist_wr_item_t *it);
static bool rs_wr_busy(void);
static bool rs_wr_in_maint(void);
static bool rs_wr_claim(void);       /* Перенос меток занимает раздел */
static void rs_wr_release(void);
static void rs_wr_lost_inc(void);
static time_t rs_live_ts(time_t ts);
static void rs_wr_start(void);
static int rs_hist_write_json(char *buf, size_t len, int end);
static int rs_stats_maint_json(char *buf, size_t len);
#include "test_cnt_cache.h"/* подсчёт по файлам замеров */
static tcc_t s_tcc;
static const hist_agg_t *rs_agg_get(time_t t_from, time_t t_to);
static void rs_assess_finish(radon_assess_t *out, double sum, uint32_t points, time_t first_ts, time_t last_ts,
                             time_t test_start, float c_rl, float u_d, bool restricted);
static hist_wr_stat_t s_wr;        /* очередь и счётчики записи живых точек (очередь и флаг maint — под s_wq_mux) */
static uint32_t s_wr_lock_lost;    /* живые точки, не дождавшиеся мьютекса истории (RS_LOCK_MS_WRITE); атомарно */
static int s_wr_errno;             /* errno последнего отказа записи */

// файл переписывается целиком, потому что заголовок канонический на две колонки длиннее
// старого и правка на месте сдвинула бы все данные; операция разовая — со второй
// загрузки strcmp совпадает и функция выходит сразу; полная перезапись файла в этом
// модуле не новость (тем же способом работает radon_stats_rebase_locked). Вызывается
// из radon_stats_init после монтирования, когда других задач ещё нет, поэтому мьютекс
// не берётся.
static void radon_stats_migrate_header(void)
{
    if (!mounted) return;

    FILE *f_in = fopen(filename, "r");
    if (!f_in) return;

    char line[128];
    if (!fgets(line, sizeof(line), f_in)) {
        fclose(f_in);
        return;
    }

    if (strcmp(line, RADON_CSV_HEADER) == 0 || strcmp(line, RADON_CSV_HEADER6_TXT) == 0) {   /* шесть колонок — как есть */
        fclose(f_in);
        return;
    }

    FILE *f_out = fopen("/data/radon_hdr.csv", "w");
    if (!f_out) {
        fclose(f_in);
        return;
    }

    fputs(RADON_CSV_HEADER, f_out);

    radon_row_t row;
    int count = 0;

    // если первая строка — данные, то записываем её
    if (radon_csv_parse(line, &row)) {
        radon_csv_write_row(f_out, &row, row.w);
        count++;
    }

    while (fgets(line, sizeof(line), f_in)) {
        if (radon_csv_parse(line, &row)) {
            radon_csv_write_row(f_out, &row, row.w);
            count++;
        }
        // неразобранные строки пропускаются
    }

    fclose(f_in);
    bool hdr_ok = fsg_close_write(f_out) == 0;   /* ошибка записи — файл остаётся прежним */
    if (!hdr_ok || !rs_swap_file(filename, "/data/radon_hdr.csv")) {
        remove("/data/radon_hdr.csv");
        radon_stats_bump_generation();
        ESP_LOGE(TAG, "#RADEX-175: перенос заголовка не удался — файл истории оставлен как есть");
        return;
    }

    radon_stats_bump_generation();

    ESP_LOGW(TAG, "#RADEX-175: файл истории приведён к шестиколоночному формату (%d строк)", count);
}

static const struct {
    int days;
    float uv;
    float kp;
} normal_ventilation[] = {
    {4, 1.25f, 1.74f}, {5, 1.20f, 1.72f}, {6, 1.20f, 1.70f}, {7, 1.20f, 1.69f},
    {8, 1.20f, 1.68f}, {10, 1.10f, 1.67f}, {12, 1.10f, 1.66f}, {14, 1.10f, 1.65f},
    {20, 1.10f, 1.61f}, {30, 1.05f, 1.56f}, {60, 1.00f, 1.48f}, {90, 0.85f, 1.44f},
    {120, 0.65f, 1.42f}, {150, 0.55f, 1.37f}, {180, 0.45f, 1.31f}, {210, 0.35f, 1.24f},
    {240, 0.25f, 1.20f}, {270, 0.17f, 1.14f}, {300, 0.10f, 1.09f}, {330, 0.05f, 1.05f},
    {360, 0.00f, 1.00f}
};

static const struct {
    int days;
    float uv;
} restricted_ventilation[] = {
    /* 2 суток = 1.05 по Приложению А источника. Сверено с таблицей построчно
       28.08: в первой генерации здесь стояло 0.95 — заниженная неопределённость
       на самом коротком тесте, то есть завышенная уверенность в заключении. */
    {2, 1.05f}, {3, 1.00f}, {4, 0.95f}, {5, 0.90f}, {6, 0.80f}, {7, 0.75f}, {8, 0.70f},
    {10, 0.65f}, {12, 0.60f}, {14, 0.55f}, {20, 0.50f}, {30, 0.45f}, {60, 0.40f},
    {90, 0.38f}, {120, 0.36f}, {150, 0.32f}, {180, 0.26f}, {210, 0.20f}, {240, 0.16f},
    {270, 0.14f}, {300, 0.09f}, {330, 0.05f}, {360, 0.00f}
};

/* Таблица методики для графика доверительного интервала.
   Пишем из тех же массивов, что участвуют в расчёте вердикта, — второй копии таблицы в системе не появляется. Kp у
   ограниченного режима методикой не задан, отдаём -1: страница обязана отличать «нет значения» от нуля.   */
int radon_stats_method_tables_json(char *buf, size_t len)
{
    int n = snprintf(buf, len, "{\"normal\":[");
    if (n < 0 || n >= (int)len) return -1;
    for (size_t i = 0; i < sizeof(normal_ventilation) / sizeof(normal_ventilation[0]); i++) {
        n += snprintf(buf + n, len - n, "%s[%d,%.2f,%.2f]", i ? "," : "",
                      normal_ventilation[i].days, normal_ventilation[i].uv,
                      normal_ventilation[i].kp);
        if (n < 0 || n >= (int)len) return -1;
    }
    n += snprintf(buf + n, len - n, "],\"restricted\":[");
    if (n < 0 || n >= (int)len) return -1;
    for (size_t i = 0; i < sizeof(restricted_ventilation) / sizeof(restricted_ventilation[0]); i++) {
        n += snprintf(buf + n, len - n, "%s[%d,%.2f,-1]", i ? "," : "",
                      restricted_ventilation[i].days, restricted_ventilation[i].uv);
        if (n < 0 || n >= (int)len) return -1;
    }
    /* порог правила §7.1.2 отдаётся странице — своей копии числа у неё нет */
    n += snprintf(buf + n, len - n, "],\"rule_days\":%d}", RADON_RULE_DAYS);
    if (n < 0 || n >= (int)len) return -1;
    return n;
}

/* Проверка на корректность времени. Границы (нижняя и верхняя) вынесены в journal_calib.h (radex_time_valid) — одна
   точка истины и для обычных точек истории, и для калибровки журнала (см. комментарий там). */
static bool is_valid_time(time_t ts) {
    return radex_time_valid(ts) != 0;
}

int radon_stats_mount_error(void)
{
    return s_mount_err;
}

// Раздел стёрт целиком (все байты 0xFF) — новая плата без истории. Любой иной раздел при отказе монтирования не трогается.
static bool rs_part_blank(const char *label)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, label);
    if (!p) return false;
    uint8_t buf[512];
    for (uint32_t off = 0; off < p->size; off += sizeof(buf)) {
        size_t n = p->size - off < sizeof(buf) ? (size_t)(p->size - off) : sizeof(buf);
        if (esp_partition_read(p, off, buf, n) != ESP_OK || !fsg_blank(buf, n)) return false;
    }
    return true;
}

// Инициализация файловой системы и создание заголовка файла
bool radon_stats_init(void) {
    /* мьютекс создаём ПЕРВЫМ делом — до монтирования и независимо
       от его исхода. Ленивое создание «при первом обращении» само было бы
       гонкой: две задачи вошли бы в него одновременно и получили два разных
       мьютекса. Вызов radon_stats_init() стоит в app_main ДО web_server_init()
       и ble_radex_start(), то есть до появления вторых читателей/писателей. */
    if (!radon_stats_mutex_create()) {
        ESP_LOGE(TAG, "#RADEX-172: не создан мьютекс истории — работа без защиты от гонки");
    }

    #if CONFIG_RADEX_VARIANT_USB
    {   /* номер включения — как в BLE-ветке ниже */
        hist_rb_off_t tb[HIST_RB_OFFS];
        int ntb = rs_rb_offs_load(tb);
        s_boot_id = esp_random();
        for (int k = 0; k < 16 && hist_rb_off_find(tb, ntb, s_boot_id); k++) s_boot_id = esp_random();
    }
    ESP_LOGI(TAG, "Э2: USB-вариант — SPIFFS не монтируется, история из журнала radexlog (копия в PSRAM)");
    return true;
#endif
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/data",
        .partition_label = "storage",
        .max_files = 5,
        .format_if_mount_failed = false   /* существующая история при отказе монтирования не стирается */
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK && rs_part_blank("storage")) {
        ESP_LOGW(TAG, "SPIFFS не смонтирован (%s), раздел стёрт целиком — форматирую (истории на нём нет)", esp_err_to_name(ret));
        conf.format_if_mount_failed = true;
        ret = esp_vfs_spiffs_register(&conf);
    }
    if (ret != ESP_OK) {
        s_mount_err = (int)ret;
        ESP_LOGE(TAG, "Не удалось смонтировать SPIFFS: %s. Раздел НЕ форматируется (история сохранена), плата работает без "
                 "истории; восстановление — оператором (стирание раздела storage), /api/stats показывает mount_failed",
                 esp_err_to_name(ret));
        return false;
    }

    mounted = true;

    {   /* Номер включения не совпадает ни с одной записью таблицы смещений NVS (строки двух включений не различить) */
        hist_rb_off_t tb[HIST_RB_OFFS];
        int ntb = rs_rb_offs_load(tb);
        s_boot_id = esp_random();
        for (int k = 0; k < 16 && hist_rb_off_find(tb, ntb, s_boot_id); k++) s_boot_id = esp_random();
    }
    rs_wr_start();   /* задача обслуживания раздела (сборка мусора, проверка) — до первой записи */
    /* Обрыв питания посреди правки на месте — до первого чтения истории. До возврата слияния ниже — тот удаляет и
       переименовывает файлы, а удаление может запустить сборку мусора SPIFFS раньше проверки раздела. Файла radon.csv нет
       (слияние оборвано между remove и rename) — исход NOFILE, файл вернёт слияние. */
    int rb_rec = rs_rb_recover_boot();
    /* r2: слияние истории, прерванное между remove и rename, оставляет ТОЛЬКО временный файл mrg_*.csv —
       он и есть полный результат. Возвращать его надо ДО проверки существования radon.csv ниже: иначе пустая
       история, созданная там заново, помешала бы вернуть на место настоящую (временный файл был бы удалён). */
    int recover_bad = rs_mrg_recover();

    // Проверяем существование файла
    FILE *f = fopen(filename, "r");
    if (!f) {
        int open_err = errno;   /* errno — сразу после fopen, до любого другого вызова */
        /* Пустой файл создаётся (O_TRUNC) только если файла нет (ENOENT), отметка проверена и рядом нет полных копий слияния
           (иначе при следующем старте пустой считался бы целым). */
        int act = hist_start_missing(open_err, rb_rec, recover_bad != 0 || !rs_main_create_allowed());
        if (act == HIST_START_CREATE) {
            // Создаем файл с заголовком
            f = fopen(filename, "w");
            if (f) {
                fputs(RADON_CSV_HEADER, f);
                if (fsg_close_write(f) != 0) ESP_LOGW(TAG, "Заголовок %s не подтверждён (errno %d)", filename, errno);
            } else {
                ESP_LOGW(TAG, "Не удалось создать файл %s", filename);
            }
        } else if (act == HIST_START_KEEP_ERR) {
            ESP_LOGE(TAG, "%s не открылся (errno %d, это не «файла нет») — файл не создаётся заново и не трогается, отметка "
                     "и состояние сохранены; работа идёт дальше, следующий старт откроет его снова", filename, open_err);
        } else if (act == HIST_START_KEEP_UNCHECKED) {
            ESP_LOGE(TAG, "%s не открылся (errno %d), а отметка правки не снята — файл не создаётся заново", filename, open_err);
        } else {
            ESP_LOGE(TAG, "%s не создан: рядом остались полные копии истории (mrg_main.*), восстановление не удалось", filename);
        }
    } else {
        fclose(f);
        /* файл достался от прежней прошивки — привести к
           каноническому заголовку. Разово: со второй загрузки функция выходит
           на первом же strcmp, работы не делает. */
        radon_stats_migrate_header();
    }

    return true;
}

// Добавление записи в файл.
// Сгенерировано скриптом scripts/radex172_rename_locked.py, не редактировать вручную.
static void radon_stats_add_locked(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum);
static int radon_stats_rebase_locked(time_t now);
static void radon_stats_assess_range_locked(time_t from, time_t to,
                              float c_rl, float u_d, bool restricted,
                              radon_assess_t *out);
/* тот же расчёт, но по ЗАДАННОМУ файлу. Заключение по архивным
   данным ушло на вкладку «Графики» и считается по выбранному замеру
   (/data/test_<epoch>.csv), а не по общей истории. Сигнатура
   radon_stats_assess_range_locked НЕ меняется намеренно: её прототип
   генерируется scripts/radex172_rename_locked.py, и ручная правка разошлась бы
   с генератором при следующем прогоне. */
static void radon_stats_assess_src_locked(const char *src, time_t from, time_t to,
                              float c_rl, float u_d, bool restricted,
                              radon_assess_t *out);
static int radon_stats_json_locked(char *buf, size_t len, float c_rl, float u_d, bool restricted);
static bool radon_stats_start_test_locked(void);
static bool radon_stats_reset_locked(void);
static time_t radon_stats_test_start_locked(void);
static time_t radon_stats_test_start_eff_locked(void);
static time_t radon_stats_test_end_locked(void);          /* */
static bool   radon_stats_finish_test_commit(time_t start, time_t end);
static bool   radon_stats_finish_test_locked(void);       /* */
static int radon_stats_tests_list_json_locked(char *buf, size_t len);
static int radon_stats_test_points_json_locked(time_t start, char *buf, size_t len);
static float radon_stats_last_radon_locked(void);
static int radon_stats_compact_locked(uint32_t raw_days, uint32_t hour_days);

// Образ на проверке после OTA: долгая перезапись истории (прореживание, уплотнение, импорт, слияние архива и журнала)
// не начинается, так как операция удерживает флеш и поток дольше, чем допускает сторож с паникой, а подтверждение
// образа ждёт свежей отметки потока httpd. Прореживание откладывается до следующей записи, остальные операции
// завершаются отказом (веб-сервер отвечает 503, web_ota_refuse). См. rs_wr_wait_ota и задержка переноса в main.c.
static bool rs_ota_refuse(const char *what)
{
    if (!ota_verify_pending()) return false;
    ESP_LOGW(TAG, "история: %s отложено — образ на проверке после OTA", what);
    return true;
}
static void radon_stats_add_locked(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum) {
    #if CONFIG_RADEX_VARIANT_USB
    return;   /* Э2.2: живая точка в историю не идёт — история из архива прибора */
#endif
    if (!mounted) {   /* (F2): хранилища нет — точка потеряна; прежде без следа, теперь в hist_write.lost */
        rs_wr_lost_inc();
        return;
    }
    /* пока часы не синхронизированы, запись НЕ отбрасывается, а
       получает относительную метку — отрицательные секунды от включения платы.
       Прежнее поведение теряло данные безвозвратно: плата без интернета мерила
       и выбрасывала всё до тех пор, пока кто-нибудь не установит время, а
       прибор календарного времени не отдаёт вовсе (проверено по карте
       характеристик MR107ion).
       Отрицательные значения выбраны намеренно: они не пересекаются с epoch и
       ни одна старая запись не может быть принята за относительную. Когда время
       появится, radon_stats_rebase() пересчитает их в реальные один раз. */
    ts = rs_live_ts(ts);
    if (ts == 0) return;   /* самая первая секунда — отличить не от чего */

    /* идёт обслуживание раздела или в очереди есть недописанные точки — эта тоже в очередь: порядок строк
       сохраняется, а задача опроса прибора не ждёт сборку мусора и проверку раздела (они идут в задаче hist_maint). */
    if (rs_wr_busy()) {
        rs_wr_defer_new(ts, dev, radon, radon_avg, temp, hum);
        return;
    }
    /* повтор той же записи цикла. После загрузки архива (или журнала) последняя строка истории — запись архива, а
       плата опрашивает прибор в свой срок и видит то же значение: без проверки рядом ложилась бы вторая строка того же
       цикла (устойчивая пара на 200–400 с). Законный цикл с тем же значением даёт метку не раньше чем через 600 с. */
    int64_t last_ts = 0;
    float last_v = 0.0f;
    if (ts > 0 && rs_last_row(filename, &last_ts, &last_v) && hist_live_dup(last_ts, last_v, (int64_t)ts, radon)) {
        ESP_LOGI(TAG, "живая точка %lld повторяет последнюю запись истории (%lld, то же значение) — не записана", (long long)ts,
                 (long long)last_ts);
        return;
    }

    // Проверяем размер файла. v1.14.0: прореживание запускается ЗАРАНЕЕ, пока места на временный файл ещё хватает
    // (hist_space.h), а если не хватает — пропускается: прежний порог 1,8 МБ вместе с временным файлом 0,9 МБ не влезал
    // в раздел 2 МБ, и обрезанный временный файл подменял собой историю.
    struct stat st;
    size_t fs_total = 0, fs_used = 0;
    int thin = 0;
    if (stat(filename, &st) == 0) {
        esp_spiffs_info("storage", &fs_total, &fs_used);
        thin = hist_thin_decision((size_t)st.st_size, fs_total, fs_used);
        if (thin < 0) {
            ESP_LOGW(TAG, "История %ld Б, свободно %u Б: прореживание нужно, но места на временный файл нет — пропущено",
                     (long)st.st_size, (unsigned)hist_avail(fs_total, fs_used));
        }
    }
    if (thin > 0 && rs_ota_refuse("прореживание")) thin = 0;   /* (3.4): точка пишется, прореживание — при следующей записи */
    if (thin > 0) {
        ESP_LOGI(TAG, "Файл переполнен, прореживаем...");
        /* (F2): файл не открылся — прореживание пропускается, а точка всё равно пишется (прежде return
           молча терял её мимо всех счётчиков). */
        FILE *f_in = fopen(filename, "r");
        if (!f_in) {
            ESP_LOGE(TAG, "Прореживание пропущено: история не открылась (errno %d)", errno);
            goto thin_done;
        }

        char temp_filename[] = "/data/radon_temp.csv";
        FILE *f_out = fopen(temp_filename, "w");
        if (!f_out) {
            ESP_LOGE(TAG, "Прореживание пропущено: временный файл не создан (errno %d)", errno);
            fclose(f_in);
            goto thin_done;
        }
        // Пишем заголовок
        char line[128];
        // канонический заголовок (строки могут быть восьмиколоночными); первая строка — данные: читать с начала
        fputs(RADON_CSV_HEADER, f_out);
        if (fgets(line, sizeof(line), f_in) && strncmp(line, "time,", 5) != 0) rewind(f_in);

    // прореживание выбрасывает каждую вторую строку, но не смеет выбрасывать
    // вместе с ней число измерений. Вес отброшенной строки переносится на следующую
    // сохранённую — та начинает представлять оба интервала, сумма весов (а значит и «сколько
    // измерений») сохраняется, и среднее остаётся взвешенным по реальному числу измерений,
    // а не по числу уцелевших строк. Без переноса каждое прореживание вдвое занижало бы и
    // storage.points, и вес старых данных в среднем — тихо и необратимо.
        int count = 0;
        uint32_t carry = 0;
        radon_row_t pending = {0};
        bool has_pending = false;

        while (fgets(line, sizeof(line), f_in)) {
            radon_row_t row;
            if (!radon_csv_parse(line, &row)) {
                continue;
            }

            if (count % 2 == 0) {
                radon_csv_write_row(f_out, &row, row.w + carry);
                carry = 0;
            } else {
                carry += row.w;
                pending = row;
                has_pending = true;
            }
            count++;
        }

        if (carry > 0 && has_pending) {
            radon_csv_write_row(f_out, &pending, carry);
        }

        bool rerr = ferror(f_in) != 0;   // Ошибка чтения: копия неполная, история не подменяется.
        bool werr = ferror(f_out) != 0;
        fclose(f_in);
        if (fsg_close_write(f_out) != 0) werr = true;
        if (rerr) rs_rb_mark_read_error("прореживание");
        werr = werr || rerr;
        if (werr) {   // обрезанный временный файл НЕ подменяет историю
            remove(temp_filename);
            ESP_LOGE(TAG, "Прореживание не удалось (ошибка записи) — история оставлена как есть");
        } else {
            // Заменяем оригинальный файл: исходник остаётся под именем .bak, пока новый не встал на место (hist_swap.c)
            rs_swap_file(filename, temp_filename);
            radon_stats_bump_generation();   /* файл пересобран */

            ESP_LOGI(TAG, "Прорежено, осталось %d строк", count / 2 + 1);
        }
    }

    thin_done:;
    /* Сырая запись — одно измерение, вес 1. Колонку пишем ВСЕГДА:
       «шестого поля нет, значит вес единица» — знание, которого нет в самом
       файле, а формат обязан быть самоописательным.
       r2: rs_append_rows проверяет хвост файла (оборванная строка после прежней ошибки записи отсекается, иначе
       эта запись склеилась бы с обрывком) и результат записи (ferror/fclose).
       здесь одна попытка; отказ — точка в очередь, задача обслуживания разбужена (hist_wr.h). */
    hist_wr_item_t it = rs_item(ts, dev, radon, radon_avg, temp, hum);
    bool hist_ok = rs_wr_try(&it);
    if (!hist_ok) {
        ESP_LOGW(TAG, "история: точка %lld не записана с первой попытки (errno %d) — в очереди до обслуживания раздела",
                 (long long)ts, s_wr_errno);
        rs_wr_defer(&it, true);
    }

    /* Дублирование записи в файл активного замера (если он существует). Используются только реальные метки, иначе имя
       файла (по tstart) и содержимое рассинхронизируются по эпохам. В завершённый тест дозаписи нет. Условия —
       rs_wr_test_item. */
    if (rs_wr_test_item(&it)) {
        if (!hist_ok) {
            rs_wr_defer(&it, false);   /* история не записана — копия ждёт вместе с ней, порядок сохраняется */
        } else if (!rs_wr_try(&it)) {
            ESP_LOGW(TAG, "замер: точка %lld не записана с первой попытки (errno %d) — в очереди", (long long)ts,
                     s_wr_errno);
            rs_wr_defer(&it, true);
        }
    }
}
/* Перевод относительных меток в реальные. Правка выполняется на месте (hist_rebase.h): строка с меткой p<B>+<U>
   получает time = off(B) + U той же длины (10 знаков) и букву r. off(B) — смещение включения B (реальное время минус
   секунда работы), фиксируется один раз за включение (rs_boot_off) и до первой правки пишется в NVS (radon/rb_offs,
   кольцо HIST_RB_OFFS). Обрыв прохода из-за потери питания компенсируется при следующем старте тем же смещением.
   Временный файл не используется: перенос не требует места сверх страниц правки SPIFFS и проходит при любом
   заполнении раздела (в отличие от предыдущей реализации, требующей «файл + 64 КБ» и не проходившей при истории >
   ≈0.9 МБ). Вызов из задачи time_sync (main.c), не из потока tcpip. Буфер FILE — HIST_RB_BUF сразу после fopen. */
#define RS_RB_NVS_KEY "rb_offs"

// Буфер чтения и порция правок: выделяются один раз (PSRAM, иначе внутренняя память) и не освобождаются — перенос идёт под
// мьютексом истории. Нет памяти под буфер — буфер libc по умолчанию (picolibc, 128 Б); нет памяти под порцию — «занято».
static char *s_rb_buf;
static hist_rb_patch_t *s_rb_batch;

static FILE *rs_rb_open_in(void *ctx)
{
    (void)ctx;
    if (!s_rb_buf) {
        s_rb_buf = heap_caps_malloc(HIST_RB_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rb_buf) s_rb_buf = malloc(HIST_RB_BUF);
    }
    FILE *f = fopen(filename, "r");
    if (f && hist_rb_buffer(f, s_rb_buf) != 0) {
        ESP_LOGW(TAG, "#RADEX-113: буфер %d Б для %s не задан — перенос пойдёт мелкими блоками", HIST_RB_BUF, filename);
    }
    return f;
}

// Таблица смещений для прохода: используется для сверки состояния диска перед каждой правкой.
typedef struct {
    const hist_rb_off_t *t;
    int n;
} rs_rb_ctx_t;

// Порция правок: каждая строка заменяется текстом той же длины на своём месте;
// файл открывается без O_APPEND и закрывается сразу.
// Перед записью читаются len байт по смещению правки и сверяются
// hist_rb_verify — не совпало (смещение разошлось с файлом) → правка не пишется, false.
// SPIFFS (spiffs_object_modify, IDF v6.1) удаляет старую страницу
// данных ДО записи индекса — обрыв в этом окне чинит rs_rb_recover_boot при следующем
// старте (отметка rb_dirty стоит с begin).
static bool rs_rb_patch(void *ctx, const hist_rb_patch_t *p, int n)
{
    const rs_rb_ctx_t *c = ctx;
    int fd = open(filename, O_RDWR);
    if (fd < 0) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char disk[HIST_RB_LINE];
        ok = lseek(fd, (off_t)p[i].off, SEEK_SET) == (off_t)p[i].off && p[i].len < sizeof(disk) &&
             read(fd, disk, p[i].len) == (ssize_t)p[i].len;
        if (ok && !hist_rb_verify(disk, p[i].len, &p[i], c->t, c->n)) {
            ESP_LOGE(TAG, "#RADEX-113: на смещении %u не та строка, что при чтении, — правка не пишется", (unsigned)p[i].off);
            ok = false;
        }
        ok = ok && lseek(fd, (off_t)p[i].off, SEEK_SET) == (off_t)p[i].off &&
             write(fd, p[i].text, p[i].len) == (ssize_t)p[i].len;
    }
    if (fsync(fd) != 0) ok = false;   /* сброс кэша SPIFFS до close: иначе отказ в close не возвращает дескриптор */
    if (close(fd) != 0) ok = false;
    return ok;
}

// Уступка ядра между порциями строк переноса — задача простоя не остаётся без времени дольше сторожевого таймера.
static void rs_rb_yield(void *ctx)
{
    (void)ctx;
    vTaskDelay(1);
}

#define RS_RB_NVS_DIRTY "rb_dirty"

static bool rs_rb_dirty_put(uint8_t v)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("radon", NVS_READWRITE, &h);
    if (e != ESP_OK) return false;
    e = nvs_set_u8(h, RS_RB_NVS_DIRTY, v);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

// Уровень отметки — 0 нет, 1 — стоит, 2 — стоит и файл истории был до начатой при старте
// проверки раздела (обрыв во время проверки: следующий старт отличит потерю от «файла не было»).
// -1 — NVS не прочитать (не «нет»: «нет» — только ESP_ERR_NVS_NOT_FOUND, нет ключа или раздела).
static int rs_rb_dirty_level(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    esp_err_t e = nvs_open("radon", NVS_READONLY, &h);
    if (e == ESP_OK) {
        e = nvs_get_u8(h, RS_RB_NVS_DIRTY, &v);
        nvs_close(h);
    }
    int rc = e == ESP_OK ? HIST_RB_NVS_OK : (e == ESP_ERR_NVS_NOT_FOUND ? HIST_RB_NVS_NONE : HIST_RB_NVS_ERR);
    int lv = hist_rb_level(rc, v);
    if (lv < 0) ESP_LOGW(TAG, "#RADEX-113: уровень отметки правки на месте не прочитан из NVS: %s", esp_err_to_name(e));
    return lv;
}

static bool rs_rb_put(void *ctx, uint8_t v)
{
    (void)ctx;
    return rs_rb_dirty_put(v);
}

// 1 — отметку поставил этот вызов (проход снимет её после себя), 0 — уже стояла (её поставила
// ошибка чтения или прерванный проход — снимает только проверка при старте), -1 — не записана (правок нет).
// Уровень не прочитан — записывается 2 (ничего не понижает), отметка не своя.
static int rs_rb_begin(void *ctx)
{
    (void)ctx;
    int b = hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL);
    if (b < 0)
        ESP_LOGE(TAG, "#RADEX-113: отметка правки на месте не записана в NVS — правки не пишутся (обрыв был бы не распознать)");
    return b;
}
static void rs_rb_end(void *ctx)
{
    (void)ctx;
    if (!rs_rb_dirty_put(0))
        ESP_LOGW(TAG, "#RADEX-113: отметка правки на месте не снята — следующий старт прочитает историю целиком");
}

static const hist_rb_io_t RS_RB_IO = { rs_rb_open_in, rs_rb_patch, rs_rb_yield, rs_rb_begin, rs_rb_end };

static int rs_rec_dirty(void *ctx)
{
    (void)ctx;
    return rs_rb_dirty_level();
}

// До проверки раздела файл истории был — отметка 2 (переживает обрыв во время проверки).
static void rs_rec_seen(void *ctx)
{
    (void)ctx;
    if (!rs_rb_dirty_put(2))
        ESP_LOGW(TAG, "#RADEX-113: уровень отметки «файл был» не записан — обрыв во время проверки покажет «файла нет»");
}
// файл истории целиком порциями по 4 КБ; ошибка read — индекс SPIFFS ссылается на удалённую страницу.
static int rs_rec_verify(void *ctx)
{
    (void)ctx;
    int fd = open(filename, O_RDONLY);
    if (fd < 0) return errno == ENOENT ? -1 : -2;   // «Файла нет» — только ENOENT
    char *b = malloc(HIST_RB_BUF);
    if (!b) { close(fd); return -2; }               // При отсутствии памяти возвращается статус «не проверить», а не «ошибка чтения».
    ssize_t r;
    unsigned k = 0;
    while ((r = read(fd, b, HIST_RB_BUF)) > 0) {
        if (++k % 16 == 0) vTaskDelay(1);
    }
    free(b);
    close(fd);
    return r == 0 ? 1 : 0;
}

static bool rs_rec_fsck(void *ctx)
{
    (void)ctx;
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = esp_spiffs_check("storage");
    ESP_LOGW(TAG, "история: проверка раздела SPIFFS после обрыва правки за %lld мс: %s",
             (long long)((esp_timer_get_time() - t0) / 1000), esp_err_to_name(e));
    return e == ESP_OK;
}

static void rs_rec_clear(void *ctx)
{
    (void)ctx;
    if (!rs_rb_dirty_put(0))
        ESP_LOGW(TAG, "#RADEX-113: отметка правки на месте не снята");
}

static const hist_rb_rec_io_t RS_REC_IO = { rs_rec_dirty, rs_rec_verify, rs_rec_fsck, rs_rec_clear, rs_rec_seen };

// Действует от radon_stats_init до первого чтения истории и проверки образа после OTA; без отметки чтение не выполняется.
// При статусе HIST_RB_REC_UNCHECKED пустой файл не создаётся. Вызов выполняется до возврата слияния (которое удаляет
// и переименовывает файлы), чтобы сборка мусора не опередила проверку раздела.
static int rs_rb_recover_boot(void)
{
    int64_t t0 = esp_timer_get_time();
    int r = hist_rb_recover(&RS_REC_IO, NULL);
    if (r == HIST_RB_REC_CLEAN) return r;
    long long ms = (long long)((esp_timer_get_time() - t0) / 1000);
    if (r == HIST_RB_REC_NOMARK) {   // Если уровень не прочитан, не выполняются ни проверка, ни снятие.
        ESP_LOGE(TAG, "история: уровень отметки правки на месте не прочитан из NVS — проверка раздела не идёт, отметка не "
                 "трогается (следующий старт прочитает снова) — %lld мс", ms);
        return r;
    }
    if (r == HIST_RB_REC_UNCHECKED)
        ESP_LOGE(TAG, "история: отметка правки на месте стоит, а файл не прочитать (не «нет файла» или нет памяти) — "
                 "отметка оставлена до следующего старта, пустой файл не создаётся — %lld мс", ms);
    else if (r == HIST_RB_REC_READ_OK)
        ESP_LOGW(TAG, "история: отметка правки на месте осталась (обрыв питания?), раздел проверен, файл читается — %lld мс", ms);
    else if (r == HIST_RB_REC_NOFILE)
        ESP_LOGW(TAG, "история: отметка правки на месте осталась, раздел проверен, файла истории нет и не было — %lld мс", ms);
    else if (r == HIST_RB_REC_FIXED)
        ESP_LOGW(TAG, "история: после обрыва правки файл не читался, проверка раздела исправила — %lld мс", ms);
    else if (r == HIST_RB_REC_BAD)
        ESP_LOGE(TAG, "история: после обрыва правки файл не читается и после проверки раздела — %lld мс", ms);
    else
        ESP_LOGE(TAG, "история: после обрыва правки проверка раздела удалила файл истории (в этом или прошлом старте) — %lld мс",
                 ms);
    return r;
}
// При ошибке чтения истории во время работы ставится отметка; при следующем старте файл будет прочитан, а при ошибке
// — проверен раздел.
static void rs_rb_mark_read_error(const char *what)
{
    ESP_LOGE(TAG, "история: ошибка чтения (%s) — файл оставлен как есть, при следующем старте будет проверен", what);
    if (hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL) < 0)   // Уровень 2 не понижается.
        ESP_LOGE(TAG, "#RADEX-113: отметка не записана в NVS");
}
// Таблица смещений включений из NVS: число записей (нет ключа, ошибка или чужой размер — 0).
static int rs_rb_offs_load(hist_rb_off_t *t)
{
    nvs_handle_t h;
    size_t sz = HIST_RB_OFFS * sizeof(hist_rb_off_t);
    if (nvs_open("radon", NVS_READONLY, &h) != ESP_OK) return 0;
    esp_err_t e = nvs_get_blob(h, RS_RB_NVS_KEY, t, &sz);
    nvs_close(h);
    if (e != ESP_OK || sz % sizeof(hist_rb_off_t) != 0) return 0;
    return (int)(sz / sizeof(hist_rb_off_t));
}

static bool rs_rb_offs_save(const hist_rb_off_t *t, int n)
{
    nvs_handle_t h;
    if (nvs_open("radon", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_blob(h, RS_RB_NVS_KEY, t, (size_t)n * sizeof(hist_rb_off_t));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

// Если раздел не смонтирован, возвращается HIST_RB_NOFILE (повтор через time_sync при следующей синхронизации), а не
// «занято» с повтором каждые 5 мин.
// Смещение включения записывается в таблицу и NVS до первой правки. Если запись в NVS не удалась, используется
// перенос по таблице в памяти (недоведённый после перезапуска, строки остаются сиротами).
static int radon_stats_rebase_locked(time_t now) {
    if (!mounted) return HIST_RB_NOFILE;
    if (!is_valid_time(now)) return HIST_RB_BUSY;
    if (!ts_neg_need(&s_neg)) return 0;
    int64_t t0 = esp_timer_get_time();
    int64_t off = 0;
    if (!rs_boot_off(true, (int64_t)now, t0 / 1000000, &off)) return HIST_RB_BUSY;
    hist_rb_off_t tab[HIST_RB_OFFS];
    int nt = rs_rb_offs_load(tab);
    int ost = hist_rb_off_state(tab, nt, s_boot_id, off);
    if (ost < 0) {
        ESP_LOGE(TAG, "#RADEX-113: включение %08x уже в таблице с другим смещением — перенос не идёт", (unsigned)s_boot_id);
        return HIST_RB_FAIL;
    }
    if (ost > 0) {
        nt = hist_rb_off_put(tab, nt, HIST_RB_OFFS, s_boot_id, off);
        if (!rs_rb_offs_save(tab, nt)) {
            ESP_LOGE(TAG, "#RADEX-113: смещение включения %08x не записано в NVS — перенос по таблице в памяти",
                     (unsigned)s_boot_id);
        }
    }
    if (!s_rb_batch) {
        s_rb_batch = heap_caps_malloc(HIST_RB_BATCH * sizeof(hist_rb_patch_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rb_batch) s_rb_batch = malloc(HIST_RB_BATCH * sizeof(hist_rb_patch_t));
        if (!s_rb_batch) return HIST_RB_BUSY;
    }
    hist_rb_stat_t st;
    rs_rb_ctx_t cx = { tab, nt };
    long n = hist_rb_run(&RS_RB_IO, &cx, &s_neg, tab, nt, s_rb_batch, &st);
    if (st.sent > 0) radon_stats_bump_generation();   // строки отданы в запись — файл мог измениться, и при отказе в первой порции
    ESP_LOGI(TAG, "#RADEX-113: перенос меток на месте: итог %ld; исправлено %ld, уже верных %ld, без смещения включения %ld, "
             "rc6/rc7 без метки %ld; строк %ld; включений в таблице %d; %lld мс", n, st.patched, st.ok, st.orphan, st.legacy,
             st.lines, nt, (long long)((esp_timer_get_time() - t0) / 1000));
    return (int)n;
}

// Поиск ближайшего меньшего узла в таблице
static void find_uv_kp(int days, bool restricted, float *uv, float *kp) {
    /* Правило выбора значения между узлами таблицы — ШАГОВАЯ функция, не
       интерполяция. Дословно из примечания к Табл. 1 источника: «если
       продолжительность измерения находится между табличными значениями,
       тогда используются более высокие значения UV(t) и Кр(t), например,
       Кр(t = 4,8 суток) = 1,74». Обе величины убывают с ростом t, поэтому
       «более высокое значение» — это значение ближайшего МЕНЬШЕГО узла.

       Идём с КОНЦА таблицы и берём первый узел, не превышающий days. Проход
       с начала (как было в первой генерации) возвращал самый первый узел для
       любой длительности: измерение длиной 100 суток получало неопределённость
       двухсуточного теста, и заключение «соответствует нормативу» становилось
       недостижимым. */
    if (restricted) {
        if (days < restricted_ventilation[0].days) {   /* короче 2 суток */
            *uv = -1.0f; *kp = -1.0f; return;
        }
        for (int i = (int)(sizeof(restricted_ventilation)/sizeof(restricted_ventilation[0])) - 1;
             i >= 0; i--) {
            if (days >= restricted_ventilation[i].days) {
                *uv = restricted_ventilation[i].uv;
                *kp = -1.0f;    /* Kp в ограниченном режиме не определён (§4.2.2) */
                return;
            }
        }
    } else {
        if (days < normal_ventilation[0].days) {       /* короче 4 суток */
            *uv = -1.0f; *kp = -1.0f; return;
        }
        for (int i = (int)(sizeof(normal_ventilation)/sizeof(normal_ventilation[0])) - 1;
             i >= 0; i--) {
            if (days >= normal_ventilation[i].days) {
                *uv = normal_ventilation[i].uv;
                *kp = normal_ventilation[i].kp;
                return;
            }
        }
    }
    *uv = -1.0f; *kp = -1.0f;   /* сюда попасть нельзя: границы проверены выше */
}

// Оценка соответствия по методике Цапалова
// * оценка считается либо от отметки старта замера (прежнее
// поведение), либо по ВЫБРАННОМУ интервалу истории. Границы нулевые означают «без ограничения». */
static void radon_stats_assess_range_locked(time_t from, time_t to,
                              float c_rl, float u_d, bool restricted,
                              radon_assess_t *out) {
    radon_stats_assess_src_locked(filename, from, to, c_rl, u_d, restricted, out);
}

/* тело расчёта. Источник — параметр: общая история (filename) для
   текущего замера, файл конкретного замера для архивной оценки. */
static void radon_stats_assess_src_locked(const char *src, time_t from, time_t to,
                              float c_rl, float u_d, bool restricted,
                              radon_assess_t *out) {
    /* Структура обнуляется ПЕРВЫМ делом, а входные условия проставляются сразу:
       раньше при раннем выходе («измерений мало») поля оставались с мусором из
       стека, и наружу уходили days=1070474368, c_rl=0. */
    memset(out, 0, sizeof(*out));
    out->verdict    = RADON_VERDICT_TOO_SHORT;
    out->c_rl       = c_rl;
    out->restricted = restricted;
    out->kp         = -1.0f;

    if (!RS_HAVE()) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }

    #if CONFIG_RADEX_VARIANT_USB
    xhs_t it;
    if (!xh_it_open(src, from != 0 ? (int64_t)from : INT64_MIN, to != 0 ? (int64_t)to : INT64_MAX, &it)) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }
#else
    // Читаем весь файл один раз для всех периодов
    FILE *f = radon_stats_hist_fopen(src);
    if (!f) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }
#endif

#if !CONFIG_RADEX_VARIANT_USB
    char line[128];
#endif
    time_t now = time(NULL);
    time_t first_ts = 0;
    time_t last_ts = 0;
    double sum = 0.0;   /* double: float терял разряды суммы на ~10^5 строк */
    uint32_t points = 0;

#if !CONFIG_RADEX_VARIANT_USB
    // Пропускаем заголовок
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }
#endif

    /* если человек отметил начало теста, оценка считается ОТ НЕГО.
       Методика оценивает тест — измерение с известным началом. Данные, снятые
       до старта (другая комната, другой режим проветривания, прошлое
       обследование), к текущему тесту не относятся и исказили бы заключение.
       Метки нет — прежнее поведение: считаем по всей истории. */
    time_t test_start = from;

#if CONFIG_RADEX_VARIANT_USB
    radon_row_t row;
    while (xh_it_next(&it, &row)) if (radon_row_valid(row.radon, row.w))   /* одно правило годной строки для range, stats и assess */
#else
    radon_row_t row;
    while (fgets(line, sizeof(line), f)) if (radon_csv_parse(line, &row))
#endif
        {
            time_t ts = row.ts;
            if (test_start != 0 && ts < test_start) continue;   /* до начала интервала */
            if (to != 0 && ts > to) continue;                   /* после конца интервала */
            if (is_valid_time(ts)) {
                if (points == 0 || ts < first_ts) first_ts = ts;
                if (points == 0 || ts > last_ts) last_ts = ts;
                sum += (double)row.radon * (double)row.w;
                points += row.w;
            }
        }
#if !CONFIG_RADEX_VARIANT_USB
    fclose(f);
#endif
    rs_assess_finish(out, sum, points, first_ts, last_ts, test_start, c_rl, u_d, restricted);
}

/* заключение по уже собранным сумме, числу измерений и границам — общее для оценки по файлу
   (radon_stats_assess_src_locked) и для /api/stats, где суммы приходят из однопроходного агрегата (hist_agg.h). Тело —
   прежний хвост radon_stats_assess_src_locked без изменений. */
static void rs_assess_finish(radon_assess_t *out, double sum, uint32_t points, time_t first_ts, time_t last_ts,
                             time_t test_start, float c_rl, float u_d, bool restricted)
{
    memset(out, 0, sizeof(*out));
    out->verdict    = RADON_VERDICT_TOO_SHORT;
    out->c_rl       = c_rl;
    out->restricted = restricted;
    out->kp         = -1.0f;

    if (points == 0) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }

    // Вычисляем среднее за весь период
    float c = (float)(sum / (double)points);

    // Определяем длительность измерений в сутках
    #if CONFIG_RADEX_VARIANT_USB
    /* USB: одно определение для /api/stats, /api/assess и страницы: от первой до последней фактической точки окна
       (test_start — только граница отбора строк, длительность по ней не считается) */
    (void)test_start;
    int days = (int)((last_ts - first_ts) / (24 * 3600));
#else
    /* BLE: как в базе 7bfbea2 — от отметки старта, если она есть, иначе от первой точки */
    int days = (int)((last_ts - (test_start != 0 ? test_start : first_ts)) / (24 * 3600));
#endif
    if (days < 1) days = 1;

    /* Среднее и длительность отдаём ВСЕГДА, даже когда до оценки не дотянули:
       интерфейсу надо показать «замер идёт N суток, среднее X», иначе на
       вкладке пусто и непонятно, работает ли прибор вообще. */
    out->c    = c;
    out->days = (uint32_t) days;

    // Минимальная длительность теста: 2 суток в ограниченном режиме, 4 в обычном
    if (days < 2) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }

    // Исправляем u_d, если слишком маленькое
    if (u_d < 0.2f) {
        ESP_LOGW(TAG, "Инструментальная неопределённость u_d=%f слишком мала, поднята до 0.2", u_d);
        u_d = 0.2f;
    }
    /* клампнутое значение раньше терялось — жило только в этой
       локальной переменной параметра. Сохраняем в структуру СРАЗУ после
       клампа, до любых последующих ранних return (uv<0 и т.п.) — тогда поле
       верно даже для verdict=too_short по причине КОРОТКОЙ таблицы uv/kp, а
       не потому что u_d ещё не применялся. */
    out->u_d_eff = u_d;

    // Находим UV и KP по таблице
    float uv = 0.0f;
    float kp = 0.0f;
    find_uv_kp(days, restricted, &uv, &kp);

    if (uv < 0) {
        out->verdict = RADON_VERDICT_TOO_SHORT;
        return;
    }

    // Критерий (1)
    float crit1 = c * (1.0f + sqrt(uv * uv + u_d * u_d));
    bool comply = crit1 < c_rl;

    // Критерий (2)
    float crit2 = 0.0f;
    bool exceed = false;
    if (kp > 0) {
        crit2 = (c / kp) * (1.0f - u_d);
        exceed = crit2 > c_rl;
    }

    // Принимаем решение
    /* решение — radon_method_decide(), покрыто хост-тестом */
    switch (radon_method_decide(comply, exceed, days)) {
        case RADON_DECIDE_COMPLIES: out->verdict = RADON_VERDICT_COMPLIES; break;
        case RADON_DECIDE_EXCEEDS:  out->verdict = RADON_VERDICT_EXCEEDS;  break;
        default:                    out->verdict = RADON_VERDICT_UNCERTAIN; break;
    }
    out->crit2_met = exceed;   /* точный результат критерия (2) — странице */

    // Заполняем структуру
    out->c = c;
    out->uv = uv;
    out->kp = kp;
    out->crit1 = crit1;
    out->crit2 = crit2;
    out->days = days;
    out->c_rl = c_rl;
    out->restricted = restricted;
}

#include "assess_start.h"
static astart_t s_ast;
static bool s_ast_loaded;
static int32_t s_ast_sess = -1;
static int64_t s_ast_sess_start;

static void rs_ast_load(void) {
    if (s_ast_loaded) return;
    astart_t t;
    size_t n = sizeof t;
    nvs_handle_t h;
    esp_err_t err = nvs_open("radon", NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, "astart", &t, &n);
        nvs_close(h);
    }
    if (err == ESP_OK && n == sizeof t)
        s_ast = t;
    /* загружено, если NVS ответил ОК или «нет записи» */
    s_ast_loaded = (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND);
}

static bool rs_ast_save(const astart_t *v) {
    nvs_handle_t h;
    if (nvs_open("radon", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(h, "astart", v, sizeof *v);
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        s_ast = *v;
        s_ast_loaded = true;
    }
    return err == ESP_OK;
}

__attribute__((unused)) static int64_t rs_ast_from(void) {
    rs_ast_load();
    return astart_from(&s_ast, s_dev_start);
}

__attribute__((unused)) static int rs_ast_patch(char *buf, size_t len, int n, float c_rl, float u_d, bool restricted) {
    if (n < 0 || (size_t)n >= len) return n;
    char *p = strstr(buf, "\"assess\":{");
    if (!p) return n;
    char *q = strstr(p, "},\"storage\"");
    if (!q) return n;
    /* q — закрывающая скобка блока assess */

    char ins[224];
    char *a;
    int64_t from = rs_ast_from();

    if (from <= 0) {
        /* нет выбора — полная замена assess */
        a = p;
        snprintf(ins, sizeof ins,
                 "\"assess\":{\"verdict\":\"unset\",\"choice\":\"none\","
                 "\"c_rl\":%.1f,\"u_d\":%.2f,\"u_d_eff\":%.2f,\"restricted\":%s",
                 c_rl, u_d, u_d, restricted ? "true" : "false");
    } else {
        /* есть выбор — дописываем choice в существующий assess */
        a = q;
        snprintf(ins, sizeof ins,
                 ",\"choice\":\"%s\",\"choice_from\":%lld",
                 s_ast.mode == ASTART_OWN ? "own" : "session",
                 (long long)from);
    }

    size_t il = strlen(ins);
    size_t tail = strlen(q) + 1; /* включая нуль-терминатор */
    size_t new_total = (size_t)(a - buf) + il + tail - 1;
    if (new_total >= len) return -1;
    memmove(a + il, q, tail);
    memcpy(a, ins, il);
    return (int)new_total;
}


// Формирование JSON-ответа
static int radon_stats_json_locked(char *buf, size_t len, float c_rl, float u_d, bool restricted) {
    if (!RS_HAVE()) {
        /* u_d_eff здесь равен НЕклампнутому u_d — до этой точки
           никакая оценка не считалась, поэтому "фактически применённого"
           значения ещё нет; отдаём то же число, чтобы фронтенд не увидел
           ложного расхождения (badge гейтится именно на разницу). */
        return snprintf(buf, len,
            "{\"periods\":{\"d1\":{},\"d7\":{},\"d30\":{},\"d365\":{},\"all\":{}},"
            "\"assess\":{\"verdict\":\"too_short\",\"c\":0.0,\"uv\":0.0,\"kp\":0.0,"
            "\"crit1\":0.0,\"crit2\":0.0,\"days\":0,\"c_rl\":%.1f,\"u_d\":%.2f,\"u_d_eff\":%.2f,\"restricted\":%s},"
            "\"storage\":{\"ok\":false,\"bytes\":0,\"points\":0,\"error\":\"mount_failed\",\"esp_err\":%d}}",
            c_rl, u_d, u_d, restricted ? "true" : "false", s_mount_err);
    }

    /* один проход истории вместо шести. На v1.14.1 каждый запрос /api/stats читал radon.csv шесть раз
       (четыре периода, «всё время», оценка) — на эталонной плате (10 904 строки) 10,6 с под мьютексом истории, дольше,
       чем ждут другие читатели (5 с). Числа те же: test/host/test_hist_agg.c сверяет агрегат с прежними циклами бит в бит. */
    time_t tstart_raw = radon_stats_test_start_locked();
    time_t tend = radon_stats_test_end_locked();
    /* USB: оценка — только с начала, выбранного пользователем (assess_start.h); без выбора окно прежнее, оценка не считается. BLE: выбора даты нет (решение оператора rc15), оценка как в базе 7bfbea2 */
#if CONFIG_RADEX_VARIANT_USB
    time_t cfrom = (time_t)rs_ast_from();
#else
    time_t cfrom = 0;   /* BLE: даты начала не спрашиваем, оценка как в базе 7bfbea2 (окно и отметка замера) */
#endif
    const hist_agg_t *ag = rs_agg_get(cfrom ? cfrom : (time_t)dev_session_window_from(tstart_raw, s_dev_start), cfrom || s_dev_start ? 0 : tend);
    if (!ag) {
        return snprintf(buf, len,
            "{\"periods\":{\"d1\":{},\"d7\":{},\"d30\":{},\"d365\":{},\"all\":{}},"
            "\"assess\":{\"verdict\":\"too_short\",\"c\":0.0,\"uv\":0.0,\"kp\":0.0,"
            "\"crit1\":0.0,\"crit2\":0.0,\"days\":0,\"c_rl\":%.1f,\"u_d\":%.2f,\"u_d_eff\":%.2f,\"restricted\":%s},"
            "\"storage\":{\"ok\":%s,\"bytes\":0,\"points\":0,\"error\":\"%s\",\"errno\":%d}}",
            c_rl, u_d, u_d, restricted ? "true" : "false", rs_agg_faulty() ? "false" : "true",
            rs_agg_faulty() ? "read_failed" : "", s_agg_open_err);
    }
    radon_period_t p1, p7, p30, p365, pall;
    hist_agg_period(ag, HA_D1, &p1);
    hist_agg_period(ag, HA_D7, &p7);
    hist_agg_period(ag, HA_D30, &p30);
    hist_agg_period(ag, HA_D365, &p365);
    hist_agg_all(ag, &pall);
    uint32_t points = pall.points;

    // Статистика хранилища
    struct stat st;
    int bytes = 0;
    #if CONFIG_RADEX_VARIANT_USB
    (void)st;
    bytes = (int)(xh_rows() * 32u);   /* Э2.6: размер — записи журнала в копии; файла нет, stat не нужен */
#else
    if (stat(filename, &st) == 0) {
        bytes = st.st_size;
    }
#endif

    /* оценка — по окну замера из того же прохода (прежде radon_stats_assess: отдельное чтение файла) */
    radon_assess_t assess = {0};
    const hist_agg_win_t *tw = &ag->w[HA_TEST];
#if CONFIG_RADEX_VARIANT_USB
    if (cfrom)   /* USB: без выбора даты оценка не считается */
#endif
        rs_assess_finish(&assess, tw->sum, tw->points, (time_t)tw->min_ts, (time_t)tw->max_ts,
#if CONFIG_RADEX_VARIANT_USB
                         0,
#else
                         tstart_raw,   /* BLE: сутки от отметки старта, как в базе 7bfbea2 */
#endif
                         c_rl, u_d, restricted);

    /* наружу — ЭФФЕКТИВНОЕ начало (явная отметка либо первая годная запись истории — из того же прохода,
       прежде radon_stats_test_start_eff: ещё одно чтение), рядом — было ли оно отмечено человеком.
       отметка конца — страница отличает идущий тест от завершённого. */
    time_t mstart = tstart_raw > 0 ? tstart_raw : !s_dev_start ? (time_t)ag->first_ts
                    : (time_t)(tw->points && !cfrom ? tw->min_ts : s_dev_start);   /* сеанс прибора: первая его точка */
    bool   texplicit = tstart_raw > 0;
    time_t wstart = cfrom ? (time_t)(tw->points ? tw->min_ts : cfrom) : !s_dev_start ? mstart : (tw->points ? tw->min_ts : s_dev_start);  /* начало окна оценки */
    // Формируем JSON
    return snprintf(buf, len,
        "{\"periods\":{\"d1\":{\"mean\":%.1f,\"points\":%u,\"coverage\":%.2f,\"span\":%u,\"valid\":%s},"
        "\"d7\":{\"mean\":%.1f,\"points\":%u,\"coverage\":%.2f,\"span\":%u,\"valid\":%s},"
        "\"d30\":{\"mean\":%.1f,\"points\":%u,\"coverage\":%.2f,\"span\":%u,\"valid\":%s},"
        "\"d365\":{\"mean\":%.1f,\"points\":%u,\"coverage\":%.2f,\"span\":%u,\"valid\":%s},"
        "\"all\":{\"mean\":%.1f,\"points\":%u,\"coverage\":%.2f,\"span\":%u,\"valid\":%s}},"
        "\"assess\":{\"verdict\":\"%s\",\"c\":%.1f,\"uv\":%.2f,\"kp\":%.2f,"
        /* u_d — то, что ввёл пользователь (эхо запроса, как и
           раньше); u_d_eff — то, что реально вошло в crit1/crit2 после
           поднятия до минимума методики (0.2). Расходятся только когда
           введённое значение было МЕНЬШЕ минимума — иначе равны, и страница
           молчит (см. methodTick()). */
        "\"crit1\":%.1f,\"crit2\":%.1f,\"days\":%u,\"c_rl\":%.1f,\"u_d\":%.2f,\"u_d_eff\":%.2f,\"restricted\":%s,\"crit2_met\":%s},"
        "\"storage\":{\"ok\":true,\"bytes\":%d,\"points\":%u},"
        "\"test\":{\"start\":%lld,\"started\":%s,\"explicit\":%s,\"end\":%lld,\"finished\":%s,"
        "\"source\":\"%s\",\"dev_start\":%lld,\"mstart\":%lld}}",
        p1.mean, (unsigned)p1.points, p1.coverage, (unsigned)p1.span_sec, p1.valid ? "true" : "false",
        p7.mean, (unsigned)p7.points, p7.coverage, (unsigned)p7.span_sec, p7.valid ? "true" : "false",
        p30.mean, (unsigned)p30.points, p30.coverage, (unsigned)p30.span_sec, p30.valid ? "true" : "false",
        p365.mean, (unsigned)p365.points, p365.coverage, (unsigned)p365.span_sec, p365.valid ? "true" : "false",
        pall.mean, (unsigned)pall.points, pall.coverage, (unsigned)pall.span_sec, pall.valid ? "true" : "false",
        assess.verdict == RADON_VERDICT_TOO_SHORT ? "too_short" :
        assess.verdict == RADON_VERDICT_COMPLIES ? "complies" :
        assess.verdict == RADON_VERDICT_EXCEEDS ? "exceeds" : "uncertain",
        assess.c, assess.uv, assess.kp, assess.crit1, assess.crit2,
        (unsigned)assess.days, assess.c_rl, u_d,
        assess.u_d_eff > 0 ? assess.u_d_eff : u_d,   /* оценка не дошла до клампа — эхо введённого, расхождения нет */
        assess.restricted ? "true" : "false", assess.crit2_met ? "true" : "false", (int)bytes, (unsigned)points,
        (long long) wstart,
        mstart != 0 ? "true" : "false",
        texplicit ? "true" : "false",
        (long long) tend,
        tend != 0 ? "true" : "false",
        s_dev_start ? "device" : texplicit ? "user" : "history", (long long) s_dev_start, (long long) mstart);
}
// Путь к файлу истории — нужен веб-серверу, чтобы отдать его на скачивание
// целиком, не пересобирая содержимое.
const char *radon_stats_file(void) { return filename; }

const char *radon_stats_csv_header(void) { return RADON_CSV_HEADER; }   /* экспорт подменяет им заголовок */
static bool radon_stats_start_test_locked(void) {
    /* вторая линия защиты (первая — web_server.c, до вызова этой
       функции). Явный тест уже идёт — tstart молча не перезаписываем. */
    if (radon_test_start_blocked(radon_stats_test_start_locked(), radon_stats_test_end_locked())) {
        ESP_LOGW(TAG, "старт отклонён: явный тест уже идёт");
        return false;
    }

    time_t now = time(NULL);
    if (!is_valid_time(now)) {
        ESP_LOGE(TAG, "Cannot start test: system time is not synchronized");
        return false;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("radon", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for test start");
        return false;
    }

    err = nvs_set_i64(handle, "tstart", now);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save test start time to NVS");
        nvs_close(handle);
        return false;
    }

    /* новый тест начинается НЕзавершённым. Отметку конца прошлого
       снимаем здесь же, одной транзакцией с началом: останься она в NVS, новый
       тест сразу выглядел бы завершённым, а окно заключения [tstart, tend]
       оказалось бы вывернутым (конец раньше начала). */
    err = nvs_erase_key(handle, "tend");
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "не снята отметка конца прошлого теста: %s", esp_err_to_name(err));
        nvs_close(handle);
        return false;
    }

    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit test start time to NVS");
        nvs_close(handle);
        return false;
    }

    nvs_close(handle);
    ESP_LOGI(TAG, "начало теста отмечено: %lld", (long long) now);

    /* создаём файл ЭТОГО замера. Общий /data/radon.csv продолжает
       копить всё как раньше — новый файл не заменяет его, а дублирует срез.
       Неудачу создания НЕ считаем провалом старта: NVS-отметка уже сохранена,
       заключение по методике по-прежнему читает общий файл с фильтром
       from=tstart и работает без файла замера — тот нужен только для защиты
       от «Сброса» и списка на «Графиках». */
    #if CONFIG_RADEX_VARIANT_USB
    (void)xh_test_upsert((int64_t)now, 0);   /* Э2.8: замер — запись NVS rtests, файла нет */
    return true;
#endif
    char tf[48];
    radon_stats_test_file(now, tf, sizeof(tf));
    if (tf[0]) {
        FILE *tfp = fopen(tf, "w");
        if (tfp) {
            fputs(RADON_CSV_HEADER, tfp);
            if (fsg_close_write(tfp) != 0) ESP_LOGW(TAG, "заголовок файла замера %s не подтверждён (errno %d)", tf, errno);
        } else {
            ESP_LOGW(TAG, "не удалось создать файл замера %s (продолжаем без него)", tf);
        }
    }
    return true;
}

static bool radon_stats_reset_locked(void) {
    /* Раньше "Сброс" удалял общий файл /data/radon.csv целиком, стирая текущий замер и всю историю для "Показаний" и
       "Графиков". Поведение было архитектурно грубым: перезапустить замер без потери всей истории было нельзя. Теперь
       удаляется только файл текущего замера; общий файл истории не трогается. */
    if (!RS_HAVE()) {
        ESP_LOGE(TAG, "Cannot reset: filesystem not mounted");
        return false;
    }

    time_t start = radon_stats_test_start();
    if (start > 0) {
        char tf[48];
        radon_stats_test_file(start, tf, sizeof(tf));
        radon_stats_bump_generation();   /* файл замера исчезает */
        #if CONFIG_RADEX_VARIANT_USB
        if (!xh_test_del((int64_t)start)) {
#else
        if (tf[0] && remove(tf) != 0) {
#endif
            /* Файла может не быть, если start_test() не смог его создать
               (см. её собственный ESP_LOGW) - это не повод отказывать в
               сбросе, метку NVS всё равно нужно снять. */
            ESP_LOGW(TAG, "файл замера %s не удалён (возможно, отсутствовал)", tf);
        }
        /* Имя замера удаляется вместе с его файлом. Иначе в реестре /data/labels.csv остаётся строка, которой не
           соответствует ни один замер, и она достанется следующему замеру с тем же epoch старта. Мьютекс модуля рекурсивный,
           повторный захват из этой же задачи допустим (radon_stats_mutex_create: xSemaphoreCreateRecursiveMutex). */
        radon_stats_test_label_set(start, "");
    }

    // Стираем метку теста из NVS
    nvs_handle_t handle;
    esp_err_t err = nvs_open("radon", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for test reset");
        return false;
    }

    err = nvs_erase_key(handle, "tstart");
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Failed to erase test start key from NVS");
        nvs_close(handle);
        return false;
    }

    /* замера больше нет — значит нет и его завершения. Оставленная
       отметка конца пережила бы сброс и досталась бы следующему замеру. */
    err = nvs_erase_key(handle, "tend");
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "не снята отметка конца теста при сбросе: %s", esp_err_to_name(err));
        nvs_close(handle);
        return false;
    }

    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit test reset in NVS");
        nvs_close(handle);
        return false;
    }

    nvs_close(handle);
    ESP_LOGI(TAG, "Файл замера удалён, отметка теста снята (общая история не тронута)");
    return true;
}

static time_t radon_stats_test_start_locked(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open("radon", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        /* На чистой плате раздела "radon" ещё нет — это НОРМАЛЬНОЕ
           состояние «замер не начат», а не сбой. Прежде оно печаталось уровнем
           E и по шесть строк в минуту (функция зовётся трижды на запрос), и
           первое включение выглядело аварийным. Настоящую ошибку открытия —
           повреждённый раздел, нехватку места — по-прежнему показываем. */
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "не удалось открыть NVS для чтения начала замера: %s",
                     esp_err_to_name(err));
        }
        return 0;
    }

    int64_t start_time;
    err = nvs_get_i64(handle, "tstart", &start_time);
    nvs_close(handle);

    if (err != ESP_OK) {
        return 0;
    }

    if (!is_valid_time((time_t)start_time)) {
        return 0;
    }

    return (time_t)start_time;
}

/* отметка КОНЦА теста. Читается тем же способом, что и начало, и
   так же молчит на чистой плате (раздела "radon" ещё нет — это «тест не
   завершён», а не сбой). 0 означает «идёт», поэтому невалидную по времени
   метку тоже отдаём нулём: тест, завершённый до синхронизации часов, лучше
   показать идущим, чем закрыть окном на 1970 год. */
static time_t radon_stats_test_end_locked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("radon", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "не удалось открыть NVS для чтения конца замера: %s",
                     esp_err_to_name(err));
        }
        return 0;
    }
    int64_t end_time;
    err = nvs_get_i64(handle, "tend", &end_time);
    nvs_close(handle);

    if (err != ESP_OK) return 0;
    if (!is_valid_time((time_t)end_time)) return 0;
    return (time_t)end_time;
}

/* фиксация в NVS. Начало пишется ТОЖЕ — у замера по умолчанию его
   в NVS нет, а окно завершённого теста обязано быть неподвижным: без записи
   tstart левая граница поехала бы вместе с первой записью истории, когда та
   попадёт под прореживание. */
static bool radon_stats_finish_test_commit(time_t start, time_t end)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("radon", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "нет доступа к NVS для завершения теста: %s", esp_err_to_name(err));
        return false;
    }
    bool ok = nvs_set_i64(handle, "tstart", start) == ESP_OK &&
              nvs_set_i64(handle, "tend", end) == ESP_OK &&
              nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    if (!ok) {
        ESP_LOGE(TAG, "отметка завершения теста не сохранена");
        return false;
    }
    radon_stats_bump_generation();
    ESP_LOGI(TAG, "тест завершён: %lld…%lld", (long long)start, (long long)end);
    return true;
}

/* завершение теста. Данные НЕ трогаются вовсе — ни общая история,
   ни файл замера: единственное действие над флешем здесь это снимок, и тот
   лишь досоздаёт файл замеру, шедшему по умолчанию. */
static bool radon_stats_finish_test_locked(void)
{
    if (!RS_HAVE()) {
        ESP_LOGE(TAG, "нельзя завершить тест: хранилище не смонтировано");
        return false;
    }
    time_t now = time(NULL);
    if (!is_valid_time(now)) {
        ESP_LOGE(TAG, "нельзя завершить тест: часы платы не синхронизированы");
        return false;
    }
    if (radon_stats_test_end_locked() > 0) {
        ESP_LOGW(TAG, "тест уже завершён");
        return false;
    }
    time_t start = radon_stats_test_start_eff_locked();
    if (start <= 0) {
        ESP_LOGW(TAG, "нечего завершать: измерений ещё нет");
        return false;
    }

    /* Состояние переиспользуется целиком: у замера, шедшего по умолчанию, файла нет, и без снимка завершённый тест
       остался бы состоянием без результата. Своего второго механизма записи не заводим. Мьютекс модуля рекурсивный —
       повторный захват из этой же задачи допустим. */
    uint32_t snap_points = 0;
    if (radon_stats_test_snapshot(&snap_points) <= 0) {
        ESP_LOGW(TAG, "снимок замера не сделан — завершаем по имеющемуся файлу");
    }
    #if CONFIG_RADEX_VARIANT_USB
    (void)xh_test_close((int64_t)start, (int64_t)now);   /* Э2.8: конец замера в NVS rtests */
#endif
    return radon_stats_finish_test_commit(start, now);
}

/* Обоснование — в radon_stats.h. Механика: явная отметка сильнее, иначе первая валидная по времени запись истории
   (относительные метки до синхронизации часов) будет пропущена — датировать замер нечем. */
static time_t radon_stats_test_start_eff_locked(void)
{
    time_t s = radon_stats_test_start();
    if (s > 0) return s;
    if (!RS_HAVE()) return 0;
    FILE *f = radon_stats_hist_fopen(filename);
    if (!f) return 0;
    char line[128]; radon_row_t row; time_t first = 0;
    if (fgets(line, sizeof(line), f)) {          /* заголовок */
        while (fgets(line, sizeof(line), f)) {
            if (radon_csv_parse(line, &row) && is_valid_time(row.ts) && row.ts >= (time_t)s_dev_start) {
                first = row.ts; break;
            }
        }
    }
    fclose(f);
    return first;
}

/* путь вычисляется детерминированно из start — отдельного поля в
   NVS не заводим, оно избыточно, раз tstart уже хранится и start=0 однозначно
   означает «замер не начат». */
void radon_stats_test_file(time_t start, char *out, size_t out_sz)
{
    if (start <= 0 || out_sz < 12) { out[0] = 0; return; }
    snprintf(out, out_sz, "/data/test_%lld.csv", (long long)start);
}

/* Список сохранённых замеров с флеш — обход /data за файлами вида test_<epoch>.csv (имя строит
   radon_stats_test_file(), здесь разбираем его в обратную сторону). points/span_sec считаются по содержимому файла,
   не по NVS: список остаётся верным, даже если метка активного замера уже снята «Сбросом» (тот удаляет файл вместе с
   меткой, но архивные файлы прошлых замеров NVS не касаются вовсе). */
static int radon_stats_tests_list_json_locked(char *buf, size_t len) {
    if (!buf || len == 0) return -1;
    if (!RS_HAVE()) {
        int n = snprintf(buf, len, "[]");
        return (n < 0 || (size_t)n >= len) ? -1 : n;
    }

    #if CONFIG_RADEX_VARIANT_USB
    {   /* Э2.8: список — NVS rtests; «идёт» — по тому же правилу, что ниже */
        time_t act = radon_stats_test_end_locked() > 0 ? 0 : radon_stats_test_start_eff_locked();
        return xh_tests_list_json(buf, len, (int64_t)act);
    }
#endif
    DIR *d = opendir("/data");
    if (!d) return -1;   /* каталог не открылся — отказ (обработчик отвечает 500), а не пустой список */

    /* сравниваем с ЭФФЕКТИВНЫМ началом, а не с явной отметкой NVS.
       «Сохранить замер» создаёт файл для замера, идущего по умолчанию (отметки
       у него нет), и с прежним сравнением такой файл помечался «не активен» —
       идущий замер выглядел в списке архивным. */
    /* у завершённого теста активного замера нет ни одного — иначе
       закрытый тест оставался бы в перечне «идущим» и его нельзя было бы
       удалить (удаление активного запрещено, web_server.c). */
    time_t active = radon_stats_test_end_locked() > 0
                        ? 0 : radon_stats_test_start_eff_locked();
    int written = snprintf(buf, len, "[");
    if (written < 0 || (size_t)written >= len) { closedir(d); return -1; }
    size_t pos = (size_t)written;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        long long start_epoch;
        int consumed = 0;
        /* "%n" проверяет, что после числа сразу идёт ровно ".csv" и больше
           ничего — иначе "test_123abc.csv" тоже совпало бы с "%lld". */
        if (sscanf(e->d_name, "test_%lld.csv%n", &start_epoch, &consumed) != 1) continue;
        if (consumed != (int)strlen(e->d_name)) continue;
        if (start_epoch <= 0) continue;

        /* Буфер по размеру d_name + "/data/": GCC (-Werror=format-truncation)
           считает возможным d_name длиной до 255 (тип поля, не факт SPIFFS) и
           роняет сборку на 64-байтном буфере, даже если реальные имена
           короче в разы. */
        char path[8 + sizeof(e->d_name)];
        snprintf(path, sizeof(path), "/data/%s", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) {
            if (errno == ENOENT) continue;   /* убран между листингом и открытием */
            closedir(d);
            return -1;   /* не открылся по иной причине: список неполон — отказ, а не молчаливый пропуск */
        }
        char line[128];
        if (!fgets(line, sizeof(line), f)) { fclose(f); continue; }   /* пустой файл, даже заголовка нет */

        bool is_active = (active > 0 && (time_t)start_epoch == active);
        time_t mfrom = radon_stats_test_start_locked();
        const hist_agg_t *ag = is_active
            ? rs_agg_get(mfrom > 0 ? mfrom : (time_t)s_dev_start, 0) : NULL;
        hist_cnt_t fc = {0};
        if (ag == NULL) {
            tcc_key_t k = { .start = start_epoch, .gen = radon_stats_generation() };
            {
                struct stat st;
                if (stat(path, &st) == 0) {
                    k.size = (long long)st.st_size;
                    k.mtime = st.st_mtime;
                } else {
                    k.size = -1;
                    k.mtime = 0;
                }
            }
            if (!tcc_get(&s_tcc, &k, &fc)) {
                /* points — число измерений, а не строк. Файл замера уплотнению пока не подвергается, но правило разбора в модуле одно
                   на всех: иначе первое же уплотнение замера отдаст в список «5 точек» вместо семидесяти одной. */
                radon_row_t row;
                while (fgets(line, sizeof(line), f)) {
                    if (radon_csv_parse(line, &row)) hist_cnt_row(&fc, (int64_t)row.ts, row.w);
                }
                if (!ferror(f)) {
                    tcc_put(&s_tcc, &k, &fc);
                }
            }
        }
        fclose(f);

        /* issue #3: у идущего замера числа — из окна замера того же агрегата истории, что заключение (/api/stats):
           файл неявного замера — снимок «Сохранить замер», дальше в него не дописывают (rs_wr_test_item). */
        uint32_t points = 0, span = 0;
        hist_agg_test_counts(ag, is_active, &fc, &points, &span);

        /* имя замера из реестра. Пустая строка — имени не давали:
           поле есть ВСЕГДА, чтобы странице не приходилось различать «поля нет»
           и «имя пустое». */
        char label[RADEX_LABEL_MAX_BYTES + 1] = {0};
        radon_stats_test_label_get((time_t)start_epoch, label, sizeof(label));
        char label_js[RADEX_LABEL_MAX_BYTES * 6 + 1];   /* экранирование — вторая линия */
        if (radex_json_escape(label, label_js, sizeof(label_js)) < 0) label_js[0] = '\0';

        written = snprintf(buf + pos, len - pos,
            "%s{\"start\":%lld,\"points\":%u,\"span_sec\":%u,\"active\":%s,\"label\":\"%s\"}",
            count > 0 ? "," : "", start_epoch, (unsigned)points, (unsigned)span,
            is_active ? "true" : "false", label_js);
        if (written < 0 || (size_t)written >= len - pos) { closedir(d); return -1; }
        pos += (size_t)written;
        count++;
    }
    closedir(d);

    written = snprintf(buf + pos, len - pos, "]");
    if (written < 0 || (size_t)written >= len - pos) return -1;
    pos += (size_t)written;
    return (int)pos;
}
/* Внутренний предел числа точек в ответе за один замер. У функции нет
   параметра max (сигнатура фиксирована в radon_stats.h) — окну графика
   больше и не нужно: /api/history/range по умолчанию отдаёт до 1000. */
#define RADON_TEST_POINTS_MAX 1000

/* точки ОДНОГО файла замера — тот же формат JSON, что отдаёт
   /api/history/range (main/web_server.c, handle_history_range), чтобы
   страница переиспользовала уже написанный парсер точек. Источник — файл
   замера (radon_stats_test_file), не общий /data/radon.csv. */
static int radon_stats_test_points_json_locked(time_t start, char *buf, size_t len) {
    if (!buf || len == 0) return -1;
    char tf[48];
    radon_stats_test_file(start, tf, sizeof(tf));
    if (!tf[0]) return -1;
    FILE *f = radon_stats_hist_fopen(tf);
    if (!f) return -1;   /* файла с таким start не существует */

    char line[128];
    if (!fgets(line, sizeof(line), f)) {   /* файл есть, но даже заголовка нет */
        fclose(f);
        int n = snprintf(buf, len, "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}");
        return (n < 0 || (size_t)n >= len) ? -1 : n;
    }

    /* две РАЗНЫЕ величины, которые до правки были одной.
       rows — сколько строк в файле (по ним считается прореживание графика),
       total — сколько ИЗМЕРЕНИЙ они представляют (сумма весов). Смешивать их
       нельзя: страница показывает число измерений, а рисует строки. */
    long rows = 0, total = 0;
    radon_row_t row;
    while (fgets(line, sizeof(line), f)) {
        if (radon_csv_parse(line, &row)) { rows++; total += (long)row.w; }
    }
    fclose(f);
    if (rows == 0) {
        int n = snprintf(buf, len, "{\"n\":0,\"total\":0,\"rows\":0,\"step\":1,\"points\":[]}");
        return (n < 0 || (size_t)n >= len) ? -1 : n;
    }

    int step = 1;
    if (rows > RADON_TEST_POINTS_MAX) {
        step = (int)(rows / RADON_TEST_POINTS_MAX);
        if (step < 1) step = 1;
    }

    f = radon_stats_hist_fopen(tf);
    if (!f) return -1;
    fgets(line, sizeof(line), f);   /* заголовок пропускаем повторно */

    int written = snprintf(buf, len, "{\"total\":%ld,\"step\":%d,\"points\":[", total, step);
    if (written < 0 || (size_t)written >= len) { fclose(f); return -1; }
    size_t pos = (size_t)written;
    long count = 0;
    int sent = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!radon_csv_parse(line, &row)) continue;
        long long ts = (long long)row.ts;

        bool keep = (count == 0) || (count == rows - 1) ||
                    (rows <= RADON_TEST_POINTS_MAX) || (count % step == 0);
        if (!keep) { count++; continue; }

        float r_f = row.radon, c_f = row.temp, h_f = row.hum;
        if (!isfinite(row.radon)) r_f = -1.0f;
        if (!isfinite(row.temp))  c_f = -100.0f;
        if (!isfinite(row.hum) || row.hum == 255.0f) h_f = -1.0f;
        char rs[16], cs[16], hs[16];
        if (r_f < 0 || !isfinite(r_f)) snprintf(rs, sizeof(rs), "null"); else snprintf(rs, sizeof(rs), "%.2f", r_f);
        if (c_f < -90 || !isfinite(c_f)) snprintf(cs, sizeof(cs), "null"); else snprintf(cs, sizeof(cs), "%.1f", c_f);
        if (h_f < 0 || h_f > 100 || !isfinite(h_f)) snprintf(hs, sizeof(hs), "null"); else snprintf(hs, sizeof(hs), "%.0f", h_f);

        /* w отдаётся всегда: страница считает по этим точкам среднее, и без
           веса суточная средняя из 25 измерений весила бы столько же, сколько
           одиночная точка. */
        written = snprintf(buf + pos, len - pos,
                            "%s{\"t\":%lld,\"r\":%s,\"c\":%s,\"h\":%s,\"w\":%u}",
                            sent > 0 ? "," : "", ts, rs, cs, hs, (unsigned)row.w);
        if (written < 0 || (size_t)written >= len - pos) { fclose(f); return -1; }
        pos += (size_t)written;
        sent++;
        count++;
    }
    fclose(f);

    written = snprintf(buf + pos, len - pos, "],\"n\":%d}", sent);
    if (written < 0 || (size_t)written >= len - pos) return -1;
    pos += (size_t)written;
    return (int)pos;
}

/* Последнее записанное значение радона — нужно после перезагрузки, чтобы
   не записать повтор как новое измерение. Состояние отсева живёт в ОЗУ и
   перезагрузку не переживает; на живых данных 29.08 это дало шесть дублей
   одного значения за час перепрошивок. Читаем хвост файла, а не весь файл:
   он до 2 МБ. */
static float radon_stats_last_radon_locked(void)
{
    #if CONFIG_RADEX_VARIANT_USB
    { xh_row_t lr; return xh_last(&lr) ? lr.oa : NAN; }   /* Э2.6: последняя строка копии */
#endif
    if (!mounted) return NAN;
    FILE *f = fopen(filename, "r");
    if (!f) return NAN;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NAN; }
    long size = ftell(f);
    long back = size < 256 ? size : 256;         /* хвоста хватит на пару строк */
    if (fseek(f, size - back, SEEK_SET) != 0) { fclose(f); return NAN; }
    char buf[300] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return NAN;
    buf[n] = 0;
    char *last = NULL, *p2 = strtok(buf, "\n");
    while (p2) { last = p2; p2 = strtok(NULL, "\n"); }
    if (!last) return NAN;
    radon_row_t row;
    if (!radon_csv_parse(last, &row)) return NAN;
    return row.radon;
}



// строка с отрицательной меткой внутри открытой группы её не рвёт — диапазон файла [*from, to) с
// такими строками перечитывается и копируется сразу после записи группы (hist_copy_neg). Возврат — строк скопировано;
// ошибка — *err (уплотнение не подменяет историю).
static bool rs_line_neg(const char *line)
{
    radon_row_t row;
    return radon_csv_parse(line, &row) && row.ts < 0;
}

static long rs_cpt_neg(FILE *fin, FILE *fout, long *from, long to, bool *err)
{
    if (*from < 0) return 0;
    long n = hist_copy_neg(fin, *from, to, fout, rs_line_neg);
    *from = -1;
    if (n < 0) {
        *err = true;
        return 0;
    }
    return n;
}
// Вспомогательная функция для записи накопленной группы
static void write_group(FILE *fout, long long grp_key, long long grp_from, long long grp_to,
                        double sum_r, double sum_ravg, unsigned sum_n,
                        double sum_t, double sum_h, unsigned cnt_t, unsigned cnt_h,
                        double sum_sk, unsigned cnt_sk) {
    // Среднее время — середина интервала
    long long ts = grp_from + (grp_to - grp_from) / 2;
    // Взвешенное среднее по n
    float radon = (sum_n > 0) ? (float)(sum_r / sum_n) : 0.0f;
    float radon_avg = (sum_n > 0) ? (float)(sum_ravg / sum_n) : 0.0f;
    float temp = (cnt_t > 0) ? (float)(sum_t / cnt_t) : NAN;
    /* «влажности в группе не было» — это NAN, как и у температуры,
       а НЕ 255. Прежняя заглушка 255.0f попадала в файл настоящим числом
       (`...,nan,255,5` в истории) и была неотличима от
       показания датчика: страница её маскировала частным условием hum==255,
       а выгрузка в Excel и любой внешний потребитель принимали 255 % за
       измеренную влажность. Отсутствие данных обязано выглядеть отсутствием
       dанных в одном и том же виде во всех полях. */
    float hum = (cnt_h > 0) ? (float)(sum_h / cnt_h) : NAN;
    // Если radon == 0, то строку пропускаем
    if (isnan(radon) || radon == 0.0f) return;
    /* : часы прибора группы — середина интервала плюс средний сдвиг «прибор минус метка» строк, где он известен;
       tsrc — «c» (строка уплотнения).   */
    radon_row_t r = { .ts = (time_t)ts, .radon = radon, .radon_avg = radon_avg, .temp = temp, .hum = hum, .w = sum_n,
                      .dev = cnt_sk ? ts + llround(sum_sk / cnt_sk) : 0, .src = "c" };
    radon_csv_write_row(fout, &r, sum_n);
}

static int radon_stats_compact_locked(uint32_t raw_days, uint32_t hour_days) {
    // По умолчанию: 30 суток — как есть, 365 — среднечасовые
    /* Ноль здесь означает «не хранить сырых суток вовсе», а не «взять умолчание»:
       подмена нуля делала невозможной свёртку всей истории — и проверку функции
       на коротком ряду тоже. Умолчания (30 и 365) задаёт вызывающий обработчик. */
    if (hour_days < raw_days) hour_days = raw_days;

    /* Нагрузочный стенд пишет в отдельный файл: чтение и уплотнение настоящей истории из стенда недопустимы. */
    const char *fname_in = filename;
    const char *fname_out = "/data/radon_c.csv";

    FILE *fin = fopen(fname_in, "r");
    if (!fin) {
        ESP_LOGE(TAG, "Не удалось открыть входной файл %s", fname_in);
        return -1;
    }

    FILE *fout = fopen(fname_out, "w");
    if (!fout) {
        ESP_LOGE(TAG, "Не удалось открыть выходной файл %s", fname_out);
        fclose(fin);
        return -1;
    }

    // Читаем заголовок
    char line[128];
    if (fgets(line, sizeof(line), fin) == NULL) {
        fclose(fin);
        (void)fsg_close_write(fout);
        remove(fname_out);
        return -1;
    }
    fputs(RADON_CSV_HEADER, fout);   // канонический заголовок; первая строка — данные: читать с начала
    if (strncmp(line, "time,", 5) != 0) rewind(fin);

    time_t now = time(NULL);
    long long grp_key = -1;      /* ключ текущей группы: ts/3600 либо ts/86400 */
    long long grp_from = 0, grp_to = 0;   /* границы времени группы, для середины метки */
    double sum_r = 0, sum_ravg = 0;       /* взвешенные суммы */
    unsigned sum_n = 0;                   /* суммарное число исходных измерений */
    double sum_t = 0, sum_h = 0;          /* температура и влажность — простым средним */
    unsigned cnt_t = 0, cnt_h = 0;        /* сколько строк группы их реально измерили */
    double sum_sk = 0;                    /* : сумма сдвигов «часы прибора минус метка»   */
    unsigned cnt_sk = 0;                  /* сколько строк группы знают часы прибора */
    int mode = 0;                         /* 0 — как есть, 1 — час, 2 — сутки */

    long long total_in = 0;
    long long total_out = 0;
    long def_from = -1, def_to = -1;   /* строки ts<0 внутри открытой группы — диапазон файла, пишутся после неё */
    bool cerr = false;                 /* ошибка перечитывания диапазона — как ошибка чтения */

    for (;;) {
        long at = ftell(fin);
        if (!fgets(line, sizeof(line), fin)) break;
        total_in++;
        /* Вес обязан быть проинициализирован до разбора: в строке старого формата шестого поля нет, sscanf переменную не
           трогает, и в неё попадал мусор — на живых данных это дало вес 3 169 380 492 и суммы вместо средних. Теперь это
           гарантирует сам radon_csv_parse, а не повторённая здесь проверка. */
        radon_row_t row;
        if (!radon_csv_parse(line, &row)) continue;   /* заголовок и мусор */
        long long ts = (long long)row.ts;
        float radon = row.radon, radon_avg = row.radon_avg;
        float temp = row.temp, hum = row.hum;
        unsigned n = row.w;
        if (ts < 0) {   /* относительная метка — время неизвестно до переноса, не сворачивается */
            if (grp_key != -1) {   /* rc10 (P3-1): группу не рвёт — строка пишется сразу после группы (rs_cpt_neg) */
                if (!hist_neg_defer(&def_from, &def_to, at, ftell(fin))) cerr = true;   /* (П-4): hist_merge.h, тест test_hist_row */
                continue;
            }
            fputs(line, fout);
            total_out++;
            continue;
        }
        int age_days = (now - ts) / 86400;
        int new_mode = 0;
        if (age_days < raw_days) {
            new_mode = 0;  // Как есть
        } else if (age_days < hour_days) {
            new_mode = 1;  // Среднечасовые
        } else {
            new_mode = 2;  // Среднесуточные
        }

        long long key;
        if (new_mode == 0) {
            // Просто записываем как есть; накопленная группа — раньше этой строки
            if (grp_key != -1) {
                write_group(fout, grp_key, grp_from, grp_to, sum_r, sum_ravg, sum_n,
                           sum_t, sum_h, cnt_t, cnt_h, sum_sk, cnt_sk);
                total_out++;
                total_out += rs_cpt_neg(fin, fout, &def_from, def_to, &cerr);
                grp_key = -1;
            }
            fprintf(fout, "%s", line);
            total_out++;
            continue;
        } else if (new_mode == 1) {
            key = ts / 3600;
        } else {
            key = ts / 86400;
        }

        // Если сменился ключ или режим — записываем накопленную группу
        if (grp_key != -1 && (grp_key != key || mode != new_mode)) {
            write_group(fout, grp_key, grp_from, grp_to, sum_r, sum_ravg, sum_n,
                       sum_t, sum_h, cnt_t, cnt_h, sum_sk, cnt_sk);
            total_out++;
            total_out += rs_cpt_neg(fin, fout, &def_from, def_to, &cerr);
        }
        // Начинаем новую группу или продолжаем текущую
        if (grp_key == -1 || grp_key != key || mode != new_mode) {
            grp_key = key;
            grp_from = (new_mode == 1) ? (key * 3600) : (key * 86400);
            grp_to = (new_mode == 1) ? ((key + 1) * 3600) : ((key + 1) * 86400);
            sum_r = radon * n;
            sum_ravg = radon_avg * n;
            sum_n = n;
            /* в среднее идёт только то, что лежит в физических
               границах датчика. Раньше условием было «не NAN», и любое
               значение-маркер отказа (0xFF = 255 % влажности) усреднялось
               наравне с измерениями и закреплялось в уплотнённой строке
               навсегда — исходных строк после свёртки уже нет. */
            cnt_t = temp_valid(temp) ? 1 : 0;
            cnt_h = hum_valid(hum)  ? 1 : 0;
            sum_t = cnt_t ? temp : 0.0;
            sum_h = cnt_h ? hum  : 0.0;
            cnt_sk = row.dev != 0 ? 1 : 0;
            sum_sk = cnt_sk ? (double)(row.dev - (int64_t)row.ts) : 0.0;
        } else {
            // Продолжаем накапливать
            sum_r += radon * n;
            sum_ravg += radon_avg * n;
            sum_n += n;
            if (temp_valid(temp)) {
                sum_t += temp;
                cnt_t++;
            }
            if (hum_valid(hum)) {
                sum_h += hum;
                cnt_h++;
            }
            if (row.dev != 0) {
                sum_sk += (double)(row.dev - (int64_t)row.ts);
                cnt_sk++;
            }
        }

        mode = new_mode;
    }

    // Записываем последнюю группу
    if (grp_key != -1) {
        write_group(fout, grp_key, grp_from, grp_to, sum_r, sum_ravg, sum_n,
                   sum_t, sum_h, cnt_t, cnt_h, sum_sk, cnt_sk);
        total_out++;
        total_out += rs_cpt_neg(fin, fout, &def_from, def_to, &cerr);
    }

    bool rerr = ferror(fin) != 0;   /* ошибка чтения — копия неполная, история не подменяется */
    rerr = rerr || cerr;            /* и ошибка перечитывания строк ts<0 */
    fclose(fin);
    if (rerr) {
        (void)fsg_close_write(fout);
        remove(fname_out);
        rs_rb_mark_read_error("уплотнение");
        return -1;
    }
    if (fsg_close_write(fout) != 0) {   /* ошибка записи (нет места) — файл истории остаётся как есть */
        remove(fname_out);
        ESP_LOGE(TAG, "Уплотнение: ошибка записи временного файла — история не тронута");
        return -1;
    }

    // Заменяем оригинальный файл: исходник остаётся под именем .bak, пока новый не встал на место (hist_swap.c)
    if (!rs_swap_file(fname_in, fname_out)) {
        ESP_LOGE(TAG, "Ошибка замены файла");
        radon_stats_bump_generation();   /* файл мог быть переименован */
        return -1;
    }
    radon_stats_bump_generation();       /* файл пересобран */

    ESP_LOGI(TAG, "Уплотнение завершено: было %lld строк, стало %lld", total_in, total_out);
    return (int)total_out;
}

/* заключение по выбранному интервалу истории. Отдельный ответ, а не
   расширение /api/stats: там оценка идёт от отметки старта замера, и смешивать
   два смысла в одном поле — верный способ показать заключение не про тот период,
   который выбрал человек. */
static int assess_json_fmt(char *buf, size_t len, const radon_assess_t *a,
                           float u_d, bool restricted, time_t from, time_t to)
{
    const char *verdict_str;
    switch (a->verdict) {
        case RADON_VERDICT_TOO_SHORT: verdict_str = "too_short"; break;
        case RADON_VERDICT_COMPLIES: verdict_str = "complies"; break;
        case RADON_VERDICT_EXCEEDS: verdict_str = "exceeds"; break;
        case RADON_VERDICT_UNCERTAIN: verdict_str = "uncertain"; break;
        default: verdict_str = "unknown";
    }
    float u_d_eff = (a->u_d_eff > 0) ? a->u_d_eff : u_d;
    return snprintf(buf, len,
        "{\"verdict\":\"%s\",\"c\":%.1f,\"uv\":%.2f,\"kp\":%.2f,\"crit1\":%.1f,\"crit2\":%.1f,\"days\":%u,\"c_rl\":%.1f,\"u_d\":%.2f,\"u_d_eff\":%.2f,\"restricted\":%s,\"crit2_met\":%s,\"from\":%lld,\"to\":%lld}",
        verdict_str, a->c, a->uv, a->kp, a->crit1, a->crit2, (unsigned)a->days,
        a->c_rl, u_d, u_d_eff, restricted ? "true" : "false", a->crit2_met ? "true" : "false",
        (long long)from, (long long)to);
}

int radon_stats_assess_json(char *buf, size_t len, time_t from, time_t to,
                            float c_rl, float u_d, bool restricted) {
    radon_assess_t a;
    radon_stats_assess_range(from, to, c_rl, u_d, restricted, &a);
    /* печать вынесена в assess_json_fmt — тот же формат теперь нужен
       и заключению по файлу отдельного замера. Пара полей u_d
       (введено) / u_d_eff (реально применено, после клампа до 0.2) живёт там. */
    return assess_json_fmt(buf, len, &a, u_d, restricted, from, to);
}

/* Рекурсивный мьютекс модуля + обёртки над публичными функциями */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t s_mtx = NULL;
static uint32_t s_lock_timeouts = 0;

bool radon_stats_mutex_create(void)
{
    if (s_mtx) {
        return true;
    }
    s_mtx = xSemaphoreCreateRecursiveMutex();
    return s_mtx != NULL;
}

bool radon_stats_lock(uint32_t timeout_ms)
{
    /* Отладочных переключателей, отключающих мьютекс, в прошивке нет: случайное включение при сборке
       релиза сняло бы защиту без предупреждения. */
    if (!s_mtx) {
        return false;
    }
    if (xSemaphoreTakeRecursive(s_mtx, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        return true;
    }
    s_lock_timeouts++;
    ESP_LOGE(TAG, "radon_stats_lock timeout %u ms", timeout_ms);
    return false;
}

void radon_stats_unlock(void)
{
    if (s_mtx) {
        xSemaphoreGiveRecursive(s_mtx);
    }
}

uint32_t radon_stats_lock_timeouts(void)
{
    return s_lock_timeouts;
}

/* поколение файла. Увеличивается ТОЛЬКО там, где файл
   пересобирается целиком (см. пояснение в radon_stats.h). Обычная дозапись
   поколение не меняет — она читателю не мешает. */
static uint32_t s_generation;

uint32_t radon_stats_generation(void)
{
    return s_generation;
}

void radon_stats_bump_generation(void)
{
    s_generation++;
}

#define RS_LOCK_MS_WRITE 10000
#define RS_LOCK_MS_READ   5000

// расхождение часов прибора и платы больше RS_SKEW_WARN_S — одна строка при входе в это состояние и одна
// при выходе (не на каждой точке). Часы платы неверны или часы прибора неизвестны — не судим.
#define RS_SKEW_WARN_S 300
static bool s_skew_bad;
static void rs_skew_note(time_t ts, int64_t dev)
{
    if (dev == 0 || !is_valid_time(ts)) return;
    int64_t d = dev - (int64_t)ts;
    bool bad = d > RS_SKEW_WARN_S || d < -RS_SKEW_WARN_S;
    if (bad == s_skew_bad) return;
    s_skew_bad = bad;
    if (bad) ESP_LOGW(TAG, "часы прибора расходятся с часами платы на %lld с (порог %d с)", (long long)d, RS_SKEW_WARN_S);
    else ESP_LOGI(TAG, "часы прибора снова совпадают с часами платы (расхождение %lld с)", (long long)d);
}

void radon_stats_add(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum)
{
    rs_skew_note(ts, dev);
    if (radon_stats_hold_push(ts, dev, radon, radon_avg, temp, hum)) return;   /* идёт загрузка архива: точка в очереди */
    if (rs_wr_in_maint()) {   /* идёт обслуживание раздела или перенос меток — точка в очередь сразу */
        time_t t = rs_live_ts(ts);
        if (t != 0) rs_wr_defer_new(t, dev, radon, radon_avg, temp, hum);
        return;
    }
    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        /* не молчит — счётчик в /api/stats (hist_write.lock_lost); атомарно, мьютекса нет.
           точка не теряется, а идёт в очередь hist_wr — её запишет задача обслуживания, когда мьютекс
           освободится; потеря возможна только при полной очереди (учёт lost). */
        uint32_t n = __atomic_add_fetch(&s_wr_lock_lost, 1, __ATOMIC_RELAXED);
        ESP_LOGW(TAG, "история: точка %lld отложена в очередь — история занята дольше %d мс (так уже: %u)", (long long)ts,
                 RS_LOCK_MS_WRITE, (unsigned)n);
        time_t t = rs_live_ts(ts);
        if (t != 0) rs_wr_defer_new(t, dev, radon, radon_avg, temp, hum);
        return;
    }
    radon_stats_add_locked(ts, dev, radon, radon_avg, temp, hum);
    radon_stats_unlock();
}

// на время переноса раздел занят, как при обслуживании (rs_wr_claim): живые точки идут в очередь
// hist_wr, а не ждут мьютекс 10 с и не теряются, читатели сразу получают ответ «идёт обслуживание»; очередь пишется в файл
// под тем же мьютексом сразу после переноса (rs_wr_release). Идёт обслуживание — HIST_RB_BUSY, задача time_sync повторит.
int radon_stats_rebase(time_t now)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) return HIST_RB_BUSY;
    if (!rs_wr_claim()) {
        radon_stats_unlock();
        return HIST_RB_BUSY;
    }
    int result = radon_stats_rebase_locked(now);
    rs_wr_release();
    radon_stats_unlock();
    return result;
}

void radon_stats_assess_range(time_t from, time_t to, float c_rl, float u_d, bool restricted, radon_assess_t *out)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        if (out) {
            memset(out, 0, sizeof(*out));
        }
        return;
    }
    radon_stats_assess_range_locked(from, to, c_rl, u_d, restricted, out);
    radon_stats_unlock();
}

int radon_stats_json(char *buf, size_t len, float c_rl, float u_d, bool restricted)
{
    /* идёт обслуживание раздела (сборка мусора, проверка — секунды, файловая система занята) — ответ
       сразу, без мьютекса истории и без чтения файлов: страница показывает признак, а не 500 после 5 с ожидания. */
    if (rs_wr_in_maint()) return rs_stats_maint_json(buf, len);
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return -1;
    }
    /* Обслуживание могло начаться, пока ждали мьютекс. Флаг ставится под мьютексом истории, и сборка мусора идёт только
       после этого — проверка под мьютексом закрывает окно «флаг прочитан, файл ждёт проверку». */
    if (rs_wr_in_maint()) {
        radon_stats_unlock();
        return rs_stats_maint_json(buf, len);
    }
    int result = radon_stats_json_locked(buf, len, c_rl, u_d, restricted);
#if CONFIG_RADEX_VARIANT_USB
    result = rs_ast_patch(buf, len, result, c_rl, u_d, restricted);   /* выбор начала оценки */
#endif
    if (result > 0) result = rs_hist_write_json(buf, len, result);   /* счётчики записи истории (issue #4) */
    radon_stats_unlock();
    return result;
}
bool radon_stats_start_test(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return false;
    }
    bool result = radon_stats_start_test_locked();
    radon_stats_unlock();
    return result;
}

bool radon_stats_reset(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return false;
    }
    bool result = radon_stats_reset_locked();
    radon_stats_unlock();
    return result;
}

time_t radon_stats_test_start(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return 0;
    }
    time_t result = radon_stats_test_start_locked();
    radon_stats_unlock();
    return result;
}

void radon_stats_set_dev_session(int64_t start)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ))
        return; // занято — повторится на следующем опросе прибора
    s_dev_start = start;
    radon_stats_unlock();
}
void radon_stats_dev_session_seen(int32_t session, int64_t start) {
    if (!radon_stats_lock(RS_LOCK_MS_READ)) return;
    s_ast_sess = session;
    s_ast_sess_start = start;
    rs_ast_load();
    if (s_ast_loaded) {
        astart_t t = s_ast;
        if (astart_observe(&t, session, start))
            rs_ast_save(&t);
    }
    radon_stats_unlock();
}

bool radon_stats_assess_start_set(const char *arg) {
    if (!radon_stats_lock(RS_LOCK_MS_READ)) return false;
    astart_t t = { .start = 0, .dev = s_ast_sess_start,
                   .sess = s_ast_sess, .mode = ASTART_NONE };
    if (strcmp(arg, "s") == 0) {
        if (s_dev_start > 0) {
            t.mode = ASTART_SESSION;
            t.start = s_dev_start;
        }
    } else {
        char *end;
        long long v = strtoll(arg, &end, 10);
        if (end != arg && *end == 0 &&
            is_valid_time((time_t)v) && v <= (long long)time(NULL)) {
            t.mode = ASTART_OWN;
            t.start = v;
        }
    }
    bool ok = t.mode != ASTART_NONE && rs_ast_save(&t);
    radon_stats_unlock();
    return ok;
}
time_t radon_stats_test_start_eff(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return 0;
    }
    time_t result = radon_stats_test_start_eff_locked();
    radon_stats_unlock();
    return result;
}

time_t radon_stats_test_end(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return 0;
    }
    time_t result = radon_stats_test_end_locked();
    radon_stats_unlock();
    return result;
}

bool radon_stats_finish_test(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        return false;
    }
    bool result = radon_stats_finish_test_locked();
    radon_stats_unlock();
    return result;
}

int radon_stats_tests_list_json(char *buf, size_t len)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return -1;
    }
    int result = radon_stats_tests_list_json_locked(buf, len);
    radon_stats_unlock();
    return result;
}

int radon_stats_test_points_json(time_t start, char *buf, size_t len)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return -1;
    }
    int result = radon_stats_test_points_json_locked(start, buf, len);
    radon_stats_unlock();
    return result;
}

float radon_stats_last_radon(void)
{
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return NAN;
    }
    float result = radon_stats_last_radon_locked();
    radon_stats_unlock();
    return result;
}

int radon_stats_compact(uint32_t raw_days, uint32_t hour_days)
{
    if (rs_ota_refuse("уплотнение")) return -1;   /* (3.4) */
    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        return -1;
    }
    int result = radon_stats_compact_locked(raw_days, hour_days);
    radon_stats_unlock();
    return result;
}

/* единый разбор строки истории и приём истории извне. */
static FILE *s_import_f;
static int s_import_rows;
static const char *import_tmp = "/data/radon_imp.csv";

bool radon_csv_parse(const char *line, radon_row_t *out)
{
    if (line == NULL || out == NULL) return false;

    // Предварительно заполнить значениями по умолчанию
    out->ts = 0;
    out->radon = NAN;
    out->radon_avg = NAN;
    out->temp = NAN;
    out->hum = NAN;
    out->w = 1;
    out->dev = 0;
    out->src[0] = 0;

    long long ts = 0;
    float radon = NAN, radon_avg = NAN, temp = NAN, hum = NAN;
    unsigned w = 1;

    int fields = sscanf(line, "%lld,%f,%f,%f,%f,%u", &ts, &radon, &radon_avg, &temp, &hum, &w);
    if (fields < 2) return false;

    // Если вес равен нулю или не прочитан, считаем его равным 1
    if (fields < 6 || w == 0) w = 1;

    out->ts = ts;
    out->radon = radon;
    out->radon_avg = radon_avg;
    out->temp = temp;
    out->hum = hum;
    out->w = w;
    if (fields == 6) hist_row_tail(line, &out->dev, out->src, sizeof(out->src));   /* колонки 7 и 8, если есть */

    return true;
}


/* Разбор строки выгрузки прибора: «"2025-08-05 00:55:05","547",». Реализован как отдельная функция, а не как ветка
   внутри radon_csv_parse, чтобы избежать путаницы с форматом radon_csv_parse (где первое поле — epoch). Прибор
   записывает местное время, а mktime интерпретирует поля как местные, что обеспечивает совпадение метки времени с
   отображением на экране прибора. */
static bool radex_csv_parse(const char *line, radon_row_t *out) {
    if (line == NULL || out == NULL) {
        return false;
    }

    memset(out, 0, sizeof(radon_row_t));
    out->ts = 0;
    out->radon = NAN;
    out->radon_avg = NAN;
    out->temp = NAN;
    out->hum = NAN;
    out->w = 1;

    int year, mon, day, hour, min, sec;
    float radon;
    int matched;

    // Попытка разбора с кавычками
    matched = sscanf(line, "\"%d-%d-%d %d:%d:%d\",\"%f\"", &year, &mon, &day, &hour, &min, &sec, &radon);
    if (matched != 7) {
        // Попытка разбора без кавычек
        matched = sscanf(line, "%d-%d-%d %d:%d:%d,%f", &year, &mon, &day, &hour, &min, &sec, &radon);
        if (matched != 7) {
            return false;
        }
    }

    // Проверка диапазонов
    if (year < 2000 || year > 2100 ||
        mon < 1 || mon > 12 ||
        day < 1 || day > 31 ||
        hour < 0 || hour > 23 ||
        min < 0 || min > 59 ||
        sec < 0 || sec > 59 ||
        radon < 0) {
        return false;
    }

    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = year - 1900;
    tmv.tm_mon = mon - 1;
    tmv.tm_mday = day;
    tmv.tm_hour = hour;
    tmv.tm_min = min;
    tmv.tm_sec = sec;
    tmv.tm_isdst = -1;

    time_t t = mktime(&tmv);
    if (t <= 0) {
        return false;
    }

    out->ts = t;
    out->radon = radon;
    out->radon_avg = radon;
    out->dev = (int64_t)out->ts;   /* метка выгрузки прибора — это и есть его часы */
    strcpy(out->src, "i");

    return true;
}


static uint32_t s_imp_rej_w;   /* USB: строк с весом больше 1, отклонённых в последнем импорте */
uint32_t radon_stats_import_rejected(void) { return s_imp_rej_w; }
uint32_t radon_stats_import_staged(void)   /* строк данных, принятых разбором в текущем импорте */
{
#if CONFIG_RADEX_VARIANT_USB
    return xh_imp_staged();
#else
    return (uint32_t)s_import_rows;
#endif
}
bool radon_stats_import_partial(uint32_t *want)
{
#if CONFIG_RADEX_VARIANT_USB
    return xh_imp_partial(want);
#else
    if (want) *want = 0;
    return false;
#endif
}

bool radon_stats_import_begin(void)
{
    s_imp_rej_w = 0;   /* счётчик отклонённых — для обоих вариантов */
    #if CONFIG_RADEX_VARIANT_USB
    if (rs_ota_refuse("импорт")) return false;
    s_imp_rej_w = 0;
    return xh_imp_begin();   /* Э2.9: буфер в PSRAM */
#endif
    if (!mounted) return false;
    if (s_import_f != NULL) return false;
    if (rs_ota_refuse("импорт")) return false;   /* (3.4) */

    s_import_f = fopen(import_tmp, "w");
    if (s_import_f == NULL) return false;

    // Записываем заголовок вручную, чтобы формат был задан прошивкой
    fputs(RADON_CSV_HEADER, s_import_f);
    s_import_rows = 0;
    return true;
}

bool radon_stats_import_line(const char *line)
{
#if CONFIG_RADEX_VARIANT_USB
    if (!xh_imp_active()) return false;   /* Э2.9 */
#else
    if (s_import_f == NULL) return false;
#endif
    if (line == NULL || line[0] == '\0' || line[0] == '#') return true;

    radon_row_t row;
    /* сначала НАШ формат, затем формат прибора. Порядок важен:
       у нашего первое поле — epoch (число), у прибора — дата в кавычках, и
       перепутать их разборщики не могут. Строка, не разобранная ни тем, ни
       другим (заголовок файла, пустая, мусор), пропускается молча — как и
       раньше: импорт не обязан спотыкаться о шапку выгрузки. */
    if (!radon_csv_parse(line, &row) && !radex_csv_parse(line, &row)) return true;

    /* Метка либо реальная (эпоха после 2023), либо относительная отрицательная (часы ещё не синхронизированы). Диапазон
       между ними — мусор: принять его значило бы датировать измерения 1970 годом и перекосить и охват периода, и
       длительность замера. */
    if (!(row.ts >= 1700000000 || row.ts < 0)) return true;

    #if CONFIG_RADEX_VARIANT_USB
    /* USB-копия хранит строку как одно измерение (запись журнала без веса), метка — int32: уплотнённую строку принять
       молча значило бы исказить среднее и число измерений, метку после 2038 года — потерять при записи. */
    if (row.ts > 0x7FFFFFFFLL) return true;
    if (row.w > 1) { s_imp_rej_w++; return true; }
#endif
    // Пропускаем строки с NaN или отрицательным значением радона
    if (isinf(row.radon)) { s_imp_rej_w++; return true; }   /* бесконечность не принимаем и считаем */
    if (!isfinite(row.radon) || row.radon < 0) return true;

    /* значения вне физических границ на входе не сохраняем как
       числа. Импортируют в том числе выгрузки, сделанные ДО этой правки, а в
       них влажность «нет данных» записана как 255 — принять её измерением
       значило бы завезти артефакт обратно вместе с восстановленной историей. */
    if (!temp_valid(row.temp)) row.temp = NAN;
    if (!hum_valid(row.hum))   row.hum  = NAN;

    /* Записываем в файл в каноническом виде. Вход может быть пятиколоночным
       (выгрузка со старой платы) — на выходе он всегда шестиколоночный. */
    hist_tag_import(row.src, (int64_t)row.ts);   /* номера включений чужого файла не наши — метки p/r обезличить */
    #if CONFIG_RADEX_VARIANT_USB
    if (!xh_imp_add((int64_t)row.ts, row.radon, row.radon_avg, row.temp, row.hum)) return false;
#else
    radon_csv_write_row(s_import_f, &row, (unsigned)row.w);
    if (ferror(s_import_f)) return false;
#endif
    s_import_rows++;
    return true;
}

void radon_stats_import_abort(void)
{
    #if CONFIG_RADEX_VARIANT_USB
    xh_imp_abort();
    return;
#endif
    if (s_import_f != NULL) {
        (void)fsg_close_write(s_import_f);
        s_import_f = NULL;
    }
    remove(import_tmp);
    s_import_rows = 0;
}

int radon_stats_import_commit(void)
{
    #if CONFIG_RADEX_VARIANT_USB
    { int k = xh_imp_commit(NULL, NULL); return k < 0 ? -1 : k; }   /* Э2.9: строк добавлено */
#endif
    if (s_import_f == NULL) return -1;

    bool imp_ok = fsg_close_write(s_import_f) == 0;   /* запись временного файла подтверждена до замены истории */
    s_import_f = NULL;
    if (!imp_ok) {
        ESP_LOGE(TAG, "импорт: запись временного файла не подтверждена (errno %d) — история не тронута", errno);
        remove(import_tmp);
        return -1;
    }

    if (s_import_rows == 0) {
        remove(import_tmp);
        return -1;
    }

    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        remove(import_tmp);
        return -1;
    }

    // Замена файла: исходник остаётся под именем .bak, пока новый не встал на место (hist_swap.c)
    int ret = rs_swap_file(filename, import_tmp) ? 0 : -1;
    if (ret != 0) {
        radon_stats_bump_generation();
        radon_stats_unlock();
        ESP_LOGE(TAG, "#RADEX-174: ошибка при замене файла истории");
        return -1;
    }

    radon_stats_bump_generation();
    radon_stats_unlock();
    ESP_LOGW(TAG, "#RADEX-174: история заменена импортом, строк: %d", s_import_rows);
    return s_import_rows;
}

/* лимит имени — в БАЙТАХ UTF-8 (label_utf8.h); ширина %48[...] в sscanf ниже
   обязана совпадать с RADEX_LABEL_MAX_BYTES. */
#define RADON_LABEL_MAX RADEX_LABEL_MAX_BYTES
static const char *labels_file = "/data/labels.csv";

int radon_stats_assess_test_json(char *buf, size_t len, time_t start,
                                 float c_rl, float u_d, bool restricted,
                                 time_t from, time_t to)
{
    char tf[48];
    radon_stats_test_file(start, tf, sizeof(tf));
    if (tf[0] == 0) return -1;

    radon_assess_t a;
    memset(&a, 0, sizeof(a));

    /* нижняя граница — позднейшая из двух. Замер начался в start, и
       просить оценку с более ранней даты бессмысленно: таких записей в его файле
       нет, а days считался бы от чужой отметки и вышел бы завышенным. */
    time_t lo = (from > start) ? from : start;

    if (!radon_stats_lock(RS_LOCK_MS_READ)) {
        a.verdict = RADON_VERDICT_TOO_SHORT;
    } else {
        radon_stats_assess_src_locked(tf, lo, to, c_rl, u_d, restricted, &a);
        radon_stats_unlock();
    }

    return assess_json_fmt(buf, len, &a, u_d, restricted, lo, to);
}

/* латиница-only санитайзер заменён на radex_label_sanitize() (label_utf8.c):
   кириллица и пробел разрешены, запятая — разделитель CSV — в имя не попадает. */
static void radon_label_sanitize(const char *in, char *out, size_t out_sz)
{
    (void)radex_label_sanitize(in, out, out_sz);
}

int radon_stats_test_label_get(time_t start, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';

    #if CONFIG_RADEX_VARIANT_USB
    if (out != NULL && out_sz > 0) out[0] = 0;
    if (start <= 0 || out == NULL) return 0;
    return xh_test_label_get((int64_t)start, out, out_sz);
#endif
    if (!mounted || start <= 0) return 0;

    FILE *f = fopen(labels_file, "r");
    if (!f) return 0;

    char line[80];
    int result = 0;
    long long s;
    char name[RADON_LABEL_MAX + 1];

    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lld,%48[^\n,]", &s, name) == 2 && (time_t)s == start) {   /* 48 = RADEX_LABEL_MAX_BYTES */
            snprintf(out, out_sz, "%s", name);
            result = strlen(out);
            break;
        }
    }

    fclose(f);
    return result;
}

bool radon_stats_test_label_set(time_t start, const char *label)
{
    #if CONFIG_RADEX_VARIANT_USB
    return start > 0 && label != NULL && xh_test_label_set((int64_t)start, label);
#endif
    if (!mounted || start <= 0) return false;

    char clean[RADON_LABEL_MAX + 1];
    radon_label_sanitize(label, clean, sizeof(clean));

    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) return false;

    FILE *f_tmp = fopen("/data/labels_tmp.csv", "w");
    if (!f_tmp) {
        radon_stats_unlock();
        return false;
    }

    bool success = true;
    FILE *f_orig = fopen(labels_file, "r");
    if (f_orig) {
        char line[80];
        long long s;
        while (fgets(line, sizeof(line), f_orig)) {
            if (line[0] == '\n' || line[0] == '\r' || line[0] == 0) continue;
            if (sscanf(line, "%lld,", &s) == 1 && (time_t)s == start) {
                continue;   /* старую строку этого замера выбрасываем */
            }
            fputs(line, f_tmp);
            size_t l = strlen(line);
            if (l && line[l - 1] != '\n') fputc('\n', f_tmp);
        }
        fclose(f_orig);
    }

    if (clean[0] != '\0') {
        fprintf(f_tmp, "%lld,%s\n", (long long)start, clean);
    }

    if (fsg_close_write(f_tmp) != 0) {   /* неподтверждённый временный файл не подменяет реестр имён */
        ESP_LOGE(TAG, "реестр имён замеров не сохранён (запись, errno %d)", errno);
        remove("/data/labels_tmp.csv");
        radon_stats_unlock();
        return false;
    }

    /* remove() перед rename() обязателен: на SPIFFS переименование поверх
       существующего файла не проходит. Так сделано во всех пяти местах модуля,
       где файл заменяется временным (radon_stats.c:112, 329, 405, 1357, 1705). */
    remove(labels_file);
    int rename_result = rename("/data/labels_tmp.csv", labels_file);
    if (rename_result == 0) {
        ESP_LOGI(TAG, "замер %lld: имя «%s»", (long long)start, clean[0] ? clean : "(снято)");
    } else {
        ESP_LOGE(TAG, "реестр имён замеров не сохранён (rename)");
        remove("/data/labels_tmp.csv");
        success = false;
    }

    radon_stats_unlock();
    return success;
}

/* Замер идёт по умолчанию от первой записи истории, файла нет — файл создаёт только «Новый замер». Снимок
   переписывает в файл замера записи общей истории от его начала, чтобы «Сохранить» работало и для неявного замера.
   */
time_t radon_stats_test_snapshot(uint32_t *points_out) {
    if (points_out != NULL) {
        *points_out = 0;
    }

    #if CONFIG_RADEX_VARIANT_USB
    {   /* Э2.8: «сохранить замер» — запись NVS {начало, идёт} */
        time_t st0 = radon_stats_test_start_eff();
        if (st0 <= 0) return 0;
        if (xh_test_upsert((int64_t)st0, 0) != 0) return 0;
        if (points_out != NULL) *points_out = xh_count((int64_t)st0, INT64_MAX);
        return st0;
    }
#endif
    if (!mounted) {
        return 0;
    }

    time_t start = radon_stats_test_start_eff();
    if (start <= 0) {
        return 0;
    }

    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        return 0;
    }

    char tf[48];
    radon_stats_test_file(start, tf, sizeof(tf));
    if (tf[0] == '\0') {
        radon_stats_unlock();
        return 0;
    }

    FILE *f_hist = fopen(filename, "r");
    if (f_hist == NULL) {
        radon_stats_unlock();
        return 0;
    }

    FILE *f_snap = fopen(tf, "w");
    if (f_snap == NULL) {
        fclose(f_hist);
        radon_stats_unlock();
        return 0;
    }

    fputs(RADON_CSV_HEADER, f_snap);

    char line[128];
    radon_row_t row;
    uint32_t n = 0;

    // Пропустить первую строку (заголовок)
    if (fgets(line, sizeof(line), f_hist) != NULL) {
        while (fgets(line, sizeof(line), f_hist) != NULL) {
            if (radon_csv_parse(line, &row) && is_valid_time(row.ts) && row.ts >= start) {
                fputs(line, f_snap);
                if (line[strlen(line) - 1] != '\n') {
                    fputc('\n', f_snap);
                }
                n++;
            }
        }
    }

    fclose(f_hist);
    if (fsg_close_write(f_snap) != 0) {   /* снимок не подтверждён — файла замера нет, а не обрезанный */
        ESP_LOGE(TAG, "снимок замера %lld не сохранён (запись, errno %d)", (long long)start, errno);
        remove(tf);
        radon_stats_bump_generation();
        radon_stats_unlock();
        return 0;
    }

    radon_stats_bump_generation();

    ESP_LOGI(TAG, "замер %lld сохранён: %u записей", (long long)start, (unsigned)n);

    if (points_out != NULL) {
        *points_out = n;
    }

    radon_stats_unlock();
    return start;
}

/* Импорт выгрузки прибора НЕ трогает общую историю (в отличие от radon_stats_import_commit): принятые строки ложатся
   отдельным файлом замера /data/test_<первая метка>.csv и живут на «Графиках» — в списке «Сохранённые замеры», с
   именем и кнопкой «Оценить». Текущие измерения на первой вкладке остаются неприкосновенны. */
time_t radon_stats_import_commit_as_test(int *rows_out) {
    if (rows_out != NULL) {
        *rows_out = 0;
    }

    #if CONFIG_RADEX_VARIANT_USB
    {   /* Э2.9: импорт в копию + замер {первая, последняя метка} в NVS */
        int64_t first = 0, last = 0;
        int k = xh_imp_commit(&first, &last);
        if (k < 0 || first <= 0) return 0;
        if (xh_test_upsert(first, last) != 0) return 0;
        radon_stats_bump_generation();
        if (rows_out != NULL) *rows_out = k;
        return (time_t)first;
    }
#endif
    if (s_import_f == NULL) {
        return 0;
    }

    bool imp_ok = fsg_close_write(s_import_f) == 0;   /* запись временного файла подтверждена до создания замера */
    s_import_f = NULL;
    if (!imp_ok) {
        ESP_LOGE(TAG, "импорт в замер: запись временного файла не подтверждена (errno %d)", errno);
        remove(import_tmp);
        return 0;
    }

    if (s_import_rows == 0) {
        remove(import_tmp);
        return 0;
    }

    // Найти минимальную метку времени
    time_t first = 0;
    FILE *f = fopen(import_tmp, "r");
    if (f == NULL) {
        remove(import_tmp);
        return 0;
    }

    char line[128];
    if (fgets(line, sizeof(line), f)) { // Пропустить заголовок
        while (fgets(line, sizeof(line), f)) {
            radon_row_t row;
            if (radon_csv_parse(line, &row) && is_valid_time(row.ts)) {
                if (first <= 0 || row.ts < first) {
                    first = row.ts;
                }
            }
        }
    }
    fclose(f);

    if (first <= 0) {
        remove(import_tmp);
        return 0;
    }

    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        remove(import_tmp);
        return 0;
    }

    char tf[48];
    radon_stats_test_file(first, tf, sizeof(tf));
    if (tf[0] == '\0') {
        radon_stats_unlock();
        remove(import_tmp);
        return 0;
    }

    if (!rs_swap_file(tf, import_tmp)) {
        ESP_LOGE(TAG, "Ошибка переименования файла импорта");
        remove(import_tmp);
        radon_stats_unlock();
        return 0;
    }

    radon_stats_bump_generation();
    ESP_LOGW(TAG, "#RADEX-224: импорт принят отдельным замером %s, строк: %d", tf, s_import_rows);
    if (rows_out != NULL) {
        *rows_out = s_import_rows;
    }
    radon_stats_unlock();
    return first;
}

/* Удаляет файл замера и его имя. Идущий замер не трогает: для него есть «Сброс», и удалить его этим путём значило бы
   обойти подтверждение. */
bool radon_stats_test_delete(time_t start)
{
    if (!RS_HAVE() || start <= 0) {
        return false;
    }

    /* сравнение с ЭФФЕКТИВНЫМ началом, а не с явной отметкой NVS.
       Замер идёт по умолчанию, от первой записи истории, и явной отметки у него
       нет — с radon_stats_test_start() проверка пропускала удаление ИДУЩЕГО
       замера (поймано на плате: HTTP 200 и пустой список вместо отказа).
       Критерий обязан совпадать с тем, по которому список рисует «идёт сейчас»
       (radon_stats_tests_list_json_locked), иначе интерфейс говорит одно, а
       плата делает другое. */
    /* тот же критерий, что и в списке — завершённый тест идущим не
       считается и удаляется как любой архивный. */
    time_t active = radon_stats_test_end() > 0 ? 0 : radon_stats_test_start_eff();
    if (active > 0 && active == start) {
        ESP_LOGW(TAG, "попытка удалить идущий замер отклонена");
        return false;
    }

    char tf[48];
    radon_stats_test_file(start, tf, sizeof(tf));
    if (tf[0] == '\0') {
        return false;
    }

    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        return false;
    }

    #if CONFIG_RADEX_VARIANT_USB
    int result = xh_test_del((int64_t)start) ? 0 : -1;
#else
    int result = remove(tf);
#endif

    radon_stats_unlock();
    radon_stats_test_label_set(start, "");
    radon_stats_bump_generation();

    ESP_LOGW(TAG, "замер %lld удалён (файл %s)", (long long)start, tf);

    /* Файла могло не быть — это не отказ: имя всё равно снято, а замер и так исчез из списка. Проверять errno здесь
       нельзя: между remove() и этой строкой вызывались снятие замка и работа с реестром, любая из них могла его
       переписать (и <errno.h> в модуле не подключён). */
    (void)result;
    return true;
}

// ── v1.14.0 (r2): полная загрузка архива прибора в историю (radex_archive_job.c) ───────────────────────────
// ИНВАРИАНТ: файл истории (radon.csv, файл идущего замера) неубывает по времени. Записи архива бывают старше хвоста, поэтому
// их вставляют слиянием по времени (hist_merge.c), а дописывают в конец, только когда это безопасно (radex_arch_plan_write).
// Задание держит живые точки (radon_stats_hold), пока правит файл: они копятся в очереди и дописываются после.
#include "freertos/task.h"
#include "hist_merge.h"
#include <esp_heap_caps.h>
#include <unistd.h>

#define RS_MRG_MAIN "/data/mrg_main.csv"   // временный файл слияния для radon.csv; для test_<start>.csv — mrg_<start>.csv

// ── Очередь живых точек на время задания ─────────────────────────────────────────────────────────────────────
#define RS_HOLD_MAX 8
typedef struct { time_t ts; int64_t dev; float radon, radon_avg, temp, hum; } rs_hold_pt_t;
static portMUX_TYPE s_hold_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_hold_on;
static rs_hold_pt_t s_hold_q[RS_HOLD_MAX];
static uint32_t s_hold_n;
static uint32_t s_hold_drop;
static uint32_t s_hold_lost;   // точки очереди, которые не удалось записать (история занята дольше таймаута)
uint32_t radon_stats_hold_lost(void) { return s_hold_lost; }

bool radon_stats_hold_push(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum)
{
    bool taken = false;
    portENTER_CRITICAL(&s_hold_mux);
    if (s_hold_on) {
        taken = true;
        if (s_hold_n < RS_HOLD_MAX) {
            rs_hold_pt_t p = { ts, dev, radon, radon_avg, temp, hum };
            s_hold_q[s_hold_n++] = p;
        } else {
            s_hold_drop++;
        }
    }
    portEXIT_CRITICAL(&s_hold_mux);
    return taken;
}

void radon_stats_hold(bool on)
{
    if (on) {
        portENTER_CRITICAL(&s_hold_mux);
        s_hold_on = true;
        portEXIT_CRITICAL(&s_hold_mux);
        return;
    }
    while (true) {
        rs_hold_pt_t q[RS_HOLD_MAX];
        uint32_t n;
        portENTER_CRITICAL(&s_hold_mux);
        n = s_hold_n;
        memcpy(q, s_hold_q, n * sizeof(q[0]));
        s_hold_n = 0;
        if (n == 0) s_hold_on = false;
        portEXIT_CRITICAL(&s_hold_mux);
        if (n == 0) break;
        for (uint32_t i = 0; i < n; i++) {
            if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {   /* потеря живой точки не молчит */
                s_hold_lost++;
                ESP_LOGW(TAG, "живая точка %lld из очереди загрузки не записана: история занята (потеряно точек: %u)",
                         (long long)q[i].ts, (unsigned)s_hold_lost);
                continue;
            }
            radon_stats_add_locked(q[i].ts, q[i].dev, q[i].radon, q[i].radon_avg, q[i].temp, q[i].hum);
            radon_stats_unlock();
        }
    }
    if (s_hold_drop != 0) {
        ESP_LOGW(TAG, "за время загрузки архива отброшено живых точек: %u (очередь на %d)", (unsigned)s_hold_drop, RS_HOLD_MAX);
        s_hold_drop = 0;
    }
}

// ── Хвост файла: оборванная строка после ошибки записи ────────────────────────────────────────────────────────
// Ошибка записи посреди строки оставляет в конце файла обрывок без '\n'; следующая запись склеилась бы с ним в одну
// испорченную строку. Перед каждой дозаписью хвост проверяется, обрывок отсекается до последней целой строки.
static bool rs_fix_tail(const char *path)
{
    char buf[128];
    size_t want = 0;
    long size = 0;
    int r = hist_tail_read(path, buf, sizeof(buf), &want, &size);   // -opt1 (C3)
    if (r == 0) return true;    // файла нет или он пуст — чинить нечего
    if (r < 0) return false;
    size_t keep = hist_tail_cut(buf, want);
    if (keep == want) return true;
    if (keep == (size_t)-1) return false;
    ESP_LOGW(TAG, "%s: оборванная последняя строка (%u Б) отсечена", path, (unsigned)(want - keep));
    return truncate(path, (off_t)size - (off_t)(want - keep)) == 0;
}

// ── Замена файла и восстановление (hist_swap.c) ───────────────────────────────────────────────────────────────
// Настоящая файловая система в виде операций hist_ops_t; логика — в hist_swap.c (хост-тест с обрывом питания на каждом шаге).
static bool rs_o_exists(void *c, const char *p)
{
    (void)c;
    struct stat st;
    return stat(p, &st) == 0;
}

static bool rs_o_rename(void *c, const char *from, const char *to)
{
    (void)c;
    return rename(from, to) == 0;
}

static bool rs_o_remove(void *c, const char *p)
{
    (void)c;
    remove(p);
    return !rs_o_exists(NULL, p);
}

// Число строк данных; -1 — заголовка нет (файл негоден) или ошибка чтения.
static long rs_o_rows(void *c, const char *p)
{
    (void)c;
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf), f);
    long rows = -1;
    if (n >= 5 && memcmp(buf, "time,", 5) == 0) {
        long nl = 0;
        while (n > 0) {
            for (size_t i = 0; i < n; i++) {
                if (buf[i] == '\n') nl++;
            }
            n = fread(buf, 1, sizeof(buf), f);
        }
        rows = ferror(f) ? -1 : (nl > 0 ? nl - 1 : 0);
    }
    fclose(f);
    return rows;
}

static const hist_ops_t RS_OPS = { rs_o_exists, rs_o_rename, rs_o_remove, rs_o_rows };

// Имена файлов семьи: dst — radon.csv или test_<старт>.csv; рядом mrg_<main|старт>.{wip,new,bak,csv}.
typedef struct {
    char        dst[48];
    char        wip[48];
    char        neu[48];
    char        bak[48];
    char        old[48];
    hist_names_t n;
} rs_fam_t;

static void rs_family(const char *path, rs_fam_t *f)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char id[24];
    if (strncmp(base, "test_", 5) == 0) {
        size_t l = strcspn(base + 5, ".");
        if (l >= sizeof(id)) l = sizeof(id) - 1;
        memcpy(id, base + 5, l);
        id[l] = 0;
    } else {
        snprintf(id, sizeof(id), "main");
    }
    snprintf(f->dst, sizeof(f->dst), "%s", path);
    snprintf(f->wip, sizeof(f->wip), "/data/mrg_%s.wip", id);
    snprintf(f->neu, sizeof(f->neu), "/data/mrg_%s.new", id);
    snprintf(f->bak, sizeof(f->bak), "/data/mrg_%s.bak", id);
    snprintf(f->old, sizeof(f->old), "/data/mrg_%s.csv", id);
    f->n.dst = f->dst;
    f->n.wip = f->wip;
    f->n.neu = f->neu;
    f->n.bak = f->bak;
    f->n.old = f->old;
}

// Замена файла dst файлом tmp: исходник остаётся под именем bak, пока новый не встал на место; при отказе — возврат исходника.
// Если dst цел, а замена не удалась, tmp удаляется (не оставлять мусор).
static bool rs_swap_file(const char *dst, const char *tmp)
{
    rs_fam_t fam;
    rs_family(dst, &fam);
    bool ok = hist_swap(&RS_OPS, NULL, dst, tmp, fam.bak);
    if (!ok && rs_o_exists(NULL, dst)) remove(tmp);
    if (!ok) ESP_LOGE(TAG, "замена файла %s не удалась (dst %s)", dst, rs_o_exists(NULL, dst) ? "цел" : "ОТСУТСТВУЕТ, полные копии сохранены");
    return ok;
}

// Восстановление всех семей: перечислить mrg_* в /data и для каждой семьи вызвать hist_recover (при старте и перед слиянием
// и дозаписью, если dst нет). Возврат — число семей, которые восстановить не удалось.
static int rs_mrg_recover(void)
{
    DIR *d = opendir("/data");
    if (!d) return 0;
    char ids[6][24];
    int ni = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (strncmp(nm, "mrg_", 4) != 0) continue;
        const char *dot = strrchr(nm, '.');
        if (!dot || dot - nm <= 4 || (size_t)(dot - nm - 4) >= sizeof(ids[0])) continue;
        size_t l = (size_t)(dot - nm) - 4;
        char id[24];
        memcpy(id, nm + 4, l);
        id[l] = 0;
        bool have = false;
        for (int i = 0; i < ni; i++) {
            if (strcmp(ids[i], id) == 0) have = true;
        }
        if (!have && ni < 6) {
            memcpy(ids[ni], id, l + 1);
            ni++;
        }
    }
    closedir(d);
    int bad = 0;
    for (int i = 0; i < ni; i++) {
        char dst[48];
        if (strcmp(ids[i], "main") == 0) snprintf(dst, sizeof(dst), "%s", filename);
        else snprintf(dst, sizeof(dst), "/data/test_%s.csv", ids[i]);
        rs_fam_t fam;
        rs_family(dst, &fam);
        int rc = hist_recover(&RS_OPS, NULL, &fam.n);
        if (rc < 0) {
            bad++;
            ESP_LOGE(TAG, "восстановление %s не удалось: файлы семьи сохранены", dst);
        } else {
            ESP_LOGW(TAG, "восстановление семьи %s выполнено", dst);
        }
        radon_stats_bump_generation();
    }
    // временные файлы прореживания, уплотнения, переноса меток и заголовка: с безопасной заменой (.bak) они никогда не бывают
    // единственной копией — остаток после обрыва питания лишний
    remove("/data/radon_temp.csv");
    remove("/data/radon_c.csv");
    remove("/data/radon_rebase.csv");
    remove("/data/radon_hdr.csv");
    return bad;
}

// Последняя целая строка данных файла: метка и radon (отсев повтора живой точки — hist_live_dup). Читаются последние 256 байт.
static bool rs_last_row(const char *path, int64_t *ts, float *v)
{
    char buf[256];
    size_t want = 0;
    long size = 0;
    if (hist_tail_read(path, buf, sizeof(buf), &want, &size) != 1) return false;   // -opt1 (C3)
    return hist_tail_last(buf, want, (size_t)size == want, ts, v);
}

// Дописать n строк в конец файла. Если dst нет, а рядом лежит непринятый файл слияния (полная история), дописывать НЕЛЬЗЯ:
// «a» создал бы новый пустой файл, и восстановление приняло бы его за историю. Сначала пробуем восстановить, потом отказ.
// Новый файл (нет ни dst, ни чужих файлов) создаётся с заголовком. false — ошибка (файл при этом кончается на '\n').
static bool rs_append_rows(const char *path, const radon_arch_row_t *rows, uint32_t n, const hist_tail_t *tl)
{
    if (n == 0) return true;
    rs_fam_t fam;
    rs_family(path, &fam);
    if (!hist_append_allowed(&RS_OPS, NULL, &fam.n)) {
        rs_mrg_recover();
        if (!hist_append_allowed(&RS_OPS, NULL, &fam.n)) {
            ESP_LOGE(TAG, "%s: дозапись запрещена — рядом непринятый файл слияния с полной историей", path);
            return false;
        }
    }
    struct stat st;
    bool fresh = stat(path, &st) != 0;
    if (!fresh && !rs_fix_tail(path)) return false;
    FILE *f = fopen(path, "a");
    if (!f) return false;
    if (fresh) fputs(RADON_CSV_HEADER, f);
    for (uint32_t k = 0; k < n; k++) {
        char b[HIST_RB_LINE];
        bool cut = false;
        if (!hist_row_fmt_fit(b, sizeof(b), &rows[k], 1u, tl, &cut)) {   // не помещается и без хвоста — не пишется
            ESP_LOGE(TAG, "история: строка %lld длиннее %u Б — не записана", (long long)rows[k].ts, (unsigned)sizeof(b));
            continue;
        }
        if (cut) ESP_LOGW(TAG, "история: строка %lld записана без колонок dev_time/tsrc (длиннее %u Б)",
                          (long long)rows[k].ts, (unsigned)sizeof(b));
        rs_write_line(f, b, (long long)rows[k].ts);
    }
    if (fsg_close_write(f) != 0) {   /* ferror, fflush, fsync и один fclose: дескриптор возвращается при любом исходе */
        int werr = errno;
        rs_fix_tail(path);
        errno = werr;
        return false;
    }
    return true;
}

// Дозапись живой точки с восстановлением после отказа SPIFFS.
// Политика (очередь, порядок мер, счётчики) — hist_wr.h, хост-тест test/host/test_hist_wr.c. Здесь — ввод-вывод поверх
// SPIFFS и задача обслуживания. Сборка мусора явная: SPIFFS запускает полную сборку только внутри дозаписи
// (spiffs_gc_check), и только пока свободных блоков не больше трёх; esp_spiffs_gc с запросом в десятки КБ продолжает чистить
// блоки (до CONFIG_SPIFFS_GC_MAX_RUNS за вызов), пока свободных СТРАНИЦ не хватит на запрос. Проверка раздела
// (esp_spiffs_check) чинит разметку и пересчитывает счётчики SPIFFS; идёт секунды и всё это время держит внутренний замок
// SPIFFS — любое обращение к файлам ждёт. Обе меры — в своей задаче низкого приоритета и БЕЗ мьютекса истории;
// пока они идут (s_wr.maint), живые точки копятся в очереди, а /api/stats отвечает сразу признаком обслуживания.
#define RS_WR_GC_BYTES 65536u
#define RS_WR_MAINT_DELAY_MS 2000   /* пауза перед обслуживанием: дать текущим обращениям к файлам закончиться */
#define RS_WR_TASK_STACK 6144

static portMUX_TYPE s_wq_mux = portMUX_INITIALIZER_UNLOCKED;   /* очередь и флаг maint: только копирование, без ввода-вывода */
// смещение включения (реальное время минус секунда работы) — фиксируется один раз за включение, при первом
// обращении с верными часами; одно значение у переноса меток (radon_stats_rebase_locked) и у перевода метки в очереди
// (rs_wr_write), поэтому строка, переведённая в очереди, совпадает с тем, что дал бы перенос. false — часов ещё не было.
static int64_t s_boot_off;
static bool s_boot_off_ok;
static bool rs_boot_off(bool clock_ok, int64_t now, int64_t up, int64_t *off)
{
    portENTER_CRITICAL(&s_wq_mux);
    if (!s_boot_off_ok && clock_ok) {
        s_boot_off = now - up;
        s_boot_off_ok = true;
    }
    bool ok = s_boot_off_ok;
    *off = s_boot_off;
    portEXIT_CRITICAL(&s_wq_mux);
    return ok;
}
static TaskHandle_t s_wr_task;

static void rs_wr_lock(void *c)    { (void)c; if (s_mtx) xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY); }
static void rs_wr_unlock(void *c)  { (void)c; radon_stats_unlock(); }
static void rs_wr_qlock(void *c)   { (void)c; portENTER_CRITICAL(&s_wq_mux); }
static void rs_wr_qunlock(void *c) { (void)c; portEXIT_CRITICAL(&s_wq_mux); }

// Одна попытка дозаписи точки (история или файл идущего замера). Идемпотентна: строка, уже лежащая в хвосте файла с той же
// меткой И тем же значением (повтор после отказа fclose), второй раз не пишется; та же метка с другим значением пишется (F5).
// подготовка (перевод относительной метки один раз — R9; решение о копии для файла замера — R10) — hist_wr_prepare,
// хост-тест; отброшенная копия — HIST_WR_DROP (учёт — drop_test, не записанные, R8). Часы и uptime читаются подряд.
static int rs_wr_write(void *c, hist_wr_item_t *it)
{
    (void)c;
    char tf[48];
    const char *path = filename;
    time_t now = time(NULL);
    int64_t up = esp_timer_get_time() / 1000000;
    time_t t_start = 0, t_end = 0;
    if (it->kind == HIST_WR_TEST) {
        t_start = radon_stats_test_start_locked();
        t_end = radon_stats_test_end_locked();
    }
    // перевод метки в очереди — тем же смещением включения, что у переноса (rs_boot_off): time = off + U
    int64_t off = 0;
    bool clk = rs_boot_off(is_valid_time(now), (int64_t)now, up, &off);
    if (hist_wr_prepare(it, clk, off + up, up, (int64_t)t_start, (int64_t)t_end) == HIST_WR_DROP) {
        return HIST_WR_DROP;
    }
    if (it->kind == HIST_WR_TEST) {
        radon_stats_test_file((time_t)it->aux, tf, sizeof(tf));
        if (!tf[0]) return HIST_WR_DROP;   // имени файла замера нет — писать некуда (учтено в drop_test)
        path = tf;
    }
    radon_arch_row_t row = { it->ts, it->radon, it->radon_avg, it->temp, it->hum };
    // колонки dev_time и tsrc; метка p/r — с номером включения и секундой работы
    char tag[HIST_TAG_MAX] = "";
    if (it->src == 'p' || it->src == 'r') hist_tag_rel_fmt(tag, sizeof(tag), it->src, s_boot_id, it->up);
    else if (it->src) tag[0] = it->src;
    hist_tail_t tl = { it->dev != 0, it->ts - it->dev, tag };
    int64_t lt = 0;
    float lv = 0.0f;
    if (rs_last_row(path, &lt, &lv) && lt == row.ts && fabsf(lv - row.radon) < 0.006f) return HIST_WR_OK;
    errno = 0;
    if (rs_append_rows(path, &row, 1, &tl)) return HIST_WR_OK;
    s_wr_errno = errno;
    return HIST_WR_FAIL;
}

// Прямая попытка из задачи опроса: отброшенная копия учитывается здесь же. true — точка в файле или отброшена с
// учётом; false — отказ, точку ставят в очередь.
static bool rs_wr_try(hist_wr_item_t *it)
{
    int r = rs_wr_write(NULL, it);
    if (r == HIST_WR_DROP) {
        portENTER_CRITICAL(&s_wq_mux);
        s_wr.drop_test++;
        portEXIT_CRITICAL(&s_wq_mux);
    }
    return r != HIST_WR_FAIL;
}

// Сборка мусора и проверка SPIFFS не отдают ядро (операция с флешем — без ожидания, уступка только внутри
// стирания) и могут длиться дольше сторожевого таймера (10 с). Пока образ на проверке после OTA, паника сторожа включена,
// и такая работа откатила бы исправный образ: задача обслуживания ждёт подтверждения (не дольше OTA_HEALTH_DEADLINE_S —
// дальше образ подтверждён или плата перезагружена). Точки тем временем копятся в очереди (HIST_WR_QMAX, переполнение —
// в lost). Задачу опроса, если задачи обслуживания нет, не держим.
static void rs_wr_wait_ota(void)
{
    if (!ota_verify_pending() || xTaskGetCurrentTaskHandle() != s_wr_task) return;
    ESP_LOGW(TAG, "история: обслуживание раздела отложено до подтверждения образа после OTA");
    while (ota_verify_pending()) vTaskDelay(pdMS_TO_TICKS(1000));
}

static bool rs_wr_gc(void *c)
{
    (void)c;
    rs_wr_wait_ota();
    size_t t = 0, u = 0;
    if (esp_spiffs_info("storage", &t, &u) != ESP_OK) return false;
    size_t want = hist_avail(t, u) / 2;   // запрос больше «свободно + удалено» SPIFFS отклоняет сразу, ничего не собрав
    if (want > RS_WR_GC_BYTES) want = RS_WR_GC_BYTES;
    esp_err_t e = esp_spiffs_gc("storage", want);
    ESP_LOGW(TAG, "история: сборка мусора SPIFFS (%u Б; занято %u из %u Б): %s", (unsigned)want, (unsigned)u, (unsigned)t,
             esp_err_to_name(e));
    return e == ESP_OK;
}

static bool rs_wr_check(void *c)
{
    (void)c;
    rs_wr_wait_ota();
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = esp_spiffs_check("storage");
    ESP_LOGW(TAG, "история: проверка раздела SPIFFS за %lld мс: %s", (long long)((esp_timer_get_time() - t0) / 1000),
             esp_err_to_name(e));
    return e == ESP_OK;
}

static const hist_wr_ops_t RS_WR_OPS = { rs_wr_lock, rs_wr_unlock, rs_wr_qlock, rs_wr_qunlock, rs_wr_gc, rs_wr_check,
                                         rs_wr_write };

static bool rs_wr_busy(void)
{
    return hist_wr_must_defer(&RS_WR_OPS, NULL, &s_wr);
}

static bool rs_wr_in_maint(void)
{
    return hist_wr_in_maint(&RS_WR_OPS, NULL, &s_wr);
}

// Перенос меток занимает раздел, как обслуживание (hist_wr_claim, hist_wr_release); вызывать под мьютексом
// истории. Остались точки после переноса — задаче обслуживания (без неё — разбор здесь же: мьютекс рекурсивный).
static bool rs_wr_claim(void)
{
    return hist_wr_claim(&RS_WR_OPS, NULL, &s_wr);
}

static void rs_wr_release(void)
{
    if (!hist_wr_release(&RS_WR_OPS, NULL, &s_wr)) return;
    if (s_wr_task) xTaskNotifyGive(s_wr_task);
    else hist_wr_service(&RS_WR_OPS, NULL, &s_wr);
}

static void rs_wr_lost_inc(void)
{
    portENTER_CRITICAL(&s_wq_mux);
    s_wr.lost++;
    portEXIT_CRITICAL(&s_wq_mux);
}

// пока часы не синхронизированы, метка — отрицательные секунды от включения платы (radon_stats_rebase
// пересчитает их, когда время появится). 0 — самая первая секунда: отличить не от чего.
static time_t rs_live_ts(time_t ts)
{
    if (is_valid_time(ts)) return ts;
    int64_t up = (int64_t)(esp_timer_get_time() / 1000000);
    return (time_t)(-up);
}

// Копия точки для файла идущего замера. Нет замера, он завершён или метка раньше его старта
// (в том числе относительная до синхронизации часов) — false. Только NVS, файлов не трогает.
static bool rs_wr_test_item(hist_wr_item_t *it)
{
    time_t ta = radon_stats_test_end_locked() > 0 ? 0 : radon_stats_test_start_locked();
    if (ta <= 0 || it->ts < (int64_t)ta) return false;
    it->kind = HIST_WR_TEST;
    it->aux = (int64_t)ta;
    return true;
}

// Точка — в очередь, и очередь не остаётся без хозяина: решение «будить» — под замком очереди в hist_wr_put;
// задачи обслуживания нет — очередь разбирается здесь же (мьютекс истории при этом у вызывающего).
static void rs_wr_defer(const hist_wr_item_t *it, bool failed)
{
    if (hist_wr_put(&RS_WR_OPS, NULL, &s_wr, it, failed, s_wr_task != NULL)) xTaskNotifyGive(s_wr_task);
}

// Новая точка во время обслуживания или за непустой очередью: строка истории и копия для файла замера — в очередь.
static void rs_wr_defer_new(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum)
{
    hist_wr_item_t it = rs_item(ts, dev, radon, radon_avg, temp, hum);
    rs_wr_defer(&it, false);
    if (rs_wr_test_item(&it)) rs_wr_defer(&it, false);
}

static void rs_wr_task(void *arg)
{
    (void)arg;
    uint32_t attempt = 0;   /* подряд неудавшихся обслуживаний: пауза повтора растёт (hist_wr_retry_ms) */
    for (;;) {
        /* очередь не пуста — просыпаемся и без новой точки: временная ошибка не списывает точки, их пишет повтор */
        TickType_t wait = hist_wr_qempty(&RS_WR_OPS, NULL, &s_wr) ? portMAX_DELAY : pdMS_TO_TICKS(hist_wr_retry_ms(attempt));
        ulTaskNotifyTake(pdTRUE, wait);
        vTaskDelay(pdMS_TO_TICKS(RS_WR_MAINT_DELAY_MS));
        uint32_t lost0 = s_wr.lost + s_wr.lost_test, runs0 = s_wr.maint_runs;
        int64_t t0 = esp_timer_get_time();
        hist_wr_service(&RS_WR_OPS, NULL, &s_wr);
        attempt = hist_wr_qempty(&RS_WR_OPS, NULL, &s_wr) ? 0 : attempt + 1;
        if (s_wr.maint_runs == runs0) continue;   // хватило простого сброса очереди — без сборки мусора и проверки
        ESP_LOGW(TAG, "история: обслуживание раздела №%u за %lld мс; из очереди записано всего: после сборки мусора %u, "
                 "после проверки %u, в конце %u; потеряно сейчас %u (errno %d)", (unsigned)s_wr.maint_runs,
                 (long long)((esp_timer_get_time() - t0) / 1000), (unsigned)s_wr.rec_gc, (unsigned)s_wr.rec_check,
                 (unsigned)s_wr.rec_late, (unsigned)(s_wr.lost + s_wr.lost_test - lost0), s_wr_errno);
    }
}

static void rs_wr_start(void)
{
    if (s_wr_task) return;
    if (xTaskCreate(rs_wr_task, "hist_maint", RS_WR_TASK_STACK, NULL, 1, &s_wr_task) != pdPASS) {
        s_wr_task = NULL;
        ESP_LOGE(TAG, "история: задача обслуживания раздела не создана — сборка мусора и проверка пойдут в задаче опроса");
    }
}

// Поле «hist_write» для /api/stats: пишется на место закрывающей скобки объекта (buf[end - 1] == '}'). Возврат — новая
// длина строки; если не поместилось, строка остаётся прежней.
static int rs_hist_write_json(char *buf, size_t len, int end)
{
    if (end < 1 || (size_t)end >= len || buf[end - 1] != '}') return end;
    size_t room = len - (size_t)(end - 1);
    int n = snprintf(buf + end - 1, room,
                     ",\"hist_write\":{\"fail\":%u,\"deferred\":%u,\"rec_gc\":%u,\"rec_check\":%u,\"rec_late\":%u,"
                     "\"rec_flush\":%u,\"drop_test\":%u,\"lost\":%u,\"lost_test\":%u,\"lock_lost\":%u,\"hold_lost\":%u,"
                     "\"gc_runs\":%u,\"check_runs\":%u,"
                     "\"maint_runs\":%u,\"retry_runs\":%u,\"queued\":%u,\"maint\":%s,\"last_errno\":%d}}",
                     (unsigned)s_wr.fail, (unsigned)s_wr.deferred, (unsigned)s_wr.rec_gc, (unsigned)s_wr.rec_check,
                     (unsigned)s_wr.rec_late, (unsigned)s_wr.rec_flush, (unsigned)s_wr.drop_test,
                     (unsigned)s_wr.lost, (unsigned)s_wr.lost_test,
                     (unsigned)__atomic_load_n(&s_wr_lock_lost, __ATOMIC_RELAXED), (unsigned)radon_stats_hold_lost(),
                     (unsigned)s_wr.gc_runs, (unsigned)s_wr.check_runs, (unsigned)s_wr.maint_runs, (unsigned)s_wr.retry_runs, (unsigned)s_wr.qn,
                     s_wr.maint ? "true" : "false", s_wr_errno);
    if (n < 0 || (size_t)n >= room) {
        buf[end - 1] = '}';
        buf[end] = '\0';
        return end;
    }
    return end - 1 + n;
}

// /api/stats: без мьютекса истории и без чтения файлов.
static int rs_stats_maint_json(char *buf, size_t len)
{
    int n = snprintf(buf, len, "{\"maintenance\":true}");
    if (n < 0 || (size_t)n >= len) return -1;
    return rs_hist_write_json(buf, len, n);
}

// Однопроходный агрегат истории для /api/stats (hist_agg.h).
// Пересчёт — при смене поколения или размера radon.csv, отметки замера, либо если агрегату HIST_AGG_MAX_AGE_S секунд;
// иначе ответ без чтения файла. Под мьютексом истории.
static hist_agg_t s_agg;
static hist_agg_key_t s_agg_key;
static bool s_agg_ok;

static const hist_agg_t *rs_agg_get(time_t t_from, time_t t_to)
{
    struct stat st;
    #if CONFIG_RADEX_VARIANT_USB
    (void)st;
    int64_t rs_sz = (int64_t)xh_rows();   /* Э2.6: ключ кэша — поколение и число строк копии */
#else
    int64_t rs_sz = stat(filename, &st) == 0 ? (int64_t)st.st_size : -1;
#endif
    hist_agg_key_t k = { radon_stats_generation(), rs_sz, (int64_t)t_from,
                         (int64_t)t_to, (int64_t)time(NULL) };
    if (s_agg_ok && hist_agg_fresh(&s_agg_key, &k)) return &s_agg;
    s_agg_open_err = 0;
#if CONFIG_RADEX_VARIANT_USB
    xhs_t it;
    if (!xh_it_open(filename, INT64_MIN, INT64_MAX, &it)) {
        s_agg_open_err = errno;   /* ENOENT — файла нет; иное — отказ, не «пусто» */
        return NULL;
    }
#else
    FILE *f = radon_stats_hist_fopen(filename);
    if (!f) {
        s_agg_open_err = errno;   /* ENOENT — файла нет; иное — отказ, не «пусто» */
        return NULL;
    }
    char line[128];
    if (!fgets(line, sizeof(line), f)) {   // заголовок
        s_agg_open_err = ferror(f) ? EIO : 0;
        fclose(f);
        return NULL;
    }
#endif
    int64_t t0 = esp_timer_get_time();
    hist_agg_init(&s_agg, k.at, k.t_from, k.t_to);
    uint32_t n = 0;
#if CONFIG_RADEX_VARIANT_USB
    radon_row_t row;
    while (xh_it_next(&it, &row)) if (radon_row_valid(row.radon, row.w))
#else
    radon_row_t row;
    while (fgets(line, sizeof(line), f)) if (radon_csv_parse(line, &row))
#endif
        {
            hist_agg_row(&s_agg, (int64_t)row.ts, row.radon, row.w);
            n++;
        }
#if !CONFIG_RADEX_VARIANT_USB
    fclose(f);
#endif
    s_agg_key = k;
    s_agg_ok = true;
    ESP_LOGI(TAG, "/api/stats: история пересчитана за один проход: %u строк, %lld мс", (unsigned)n,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return &s_agg;
}
bool radon_stats_hist_space(radon_hist_space_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    #if CONFIG_RADEX_VARIANT_USB
    {   /* Э2.6: строки копии, записи журнала, ёмкость кольца */
        out->file_bytes = (size_t)xh_rows() * 32u;
        out->fs_total = (size_t)XLOG_CAP * 32u;
        out->fs_used = out->file_bytes;
        time_t act = 0;
        if (radon_stats_lock(RS_LOCK_MS_READ)) {
            act = radon_stats_test_end_locked() > 0 ? 0 : radon_stats_test_start();
            radon_stats_unlock();
        }
        if (act > 0) {
            out->test_start = act;
            out->test_bytes = (size_t)xh_count((int64_t)act, INT64_MAX) * 32u;
        }
        return xh_ready();
    }
#endif
    if (!mounted) return false;
    struct stat st;
    if (stat(filename, &st) == 0) out->file_bytes = (size_t)st.st_size;
    size_t t = 0, u = 0;
    if (esp_spiffs_info("storage", &t, &u) == ESP_OK) {
        out->fs_total = t;
        out->fs_used = u;
    }
    if (radon_stats_lock(RS_LOCK_MS_READ)) {
        time_t ts_active = radon_stats_test_end_locked() > 0 ? 0 : radon_stats_test_start();
        radon_stats_unlock();
        if (ts_active > 0) {
            char tf[48];
            radon_stats_test_file(ts_active, tf, sizeof(tf));
            if (tf[0] && stat(tf, &st) == 0) {
                out->test_start = ts_active;
                out->test_bytes = (size_t)st.st_size;
            }
        }
    }
    return true;
}

// Прочитать файл истории (path == NULL — radon.csv) блоками по 256 строк с отпусканием блокировки между ними:
// собрать метки и значения radon строк в [lo, hi] (out, не отсортированы) и проверить порядок (sc). Возврат — число собранных
// строк; -1 — ошибка чтения или отмена; -2 — файл пересобран другим кодом, пока читали (результат недостоверен, повторить).
int radon_stats_hist_scan(const char *path, int64_t lo, int64_t hi, hist_pt_t *out, uint32_t max, bool *truncated,
                          radon_hist_scan_t *sc, bool (*cancel)(void *), void *ctx)
{
    if (truncated) *truncated = false;
    if (sc) memset(sc, 0, sizeof(*sc));
    hist_an_t an;
    hist_an_init(&an);
    if (!mounted) return -1;
    const char *p = path ? path : filename;
    if (!radon_stats_lock(RS_LOCK_MS_READ)) return -1;
    uint32_t gen0 = s_generation;
    struct stat st;
    size_t bytes = stat(p, &st) == 0 ? (size_t)st.st_size : 0;
    FILE *f = fopen(p, "r");
    int open_err = errno;
    if (!f) {
        radon_stats_unlock();
        if (sc) {
            sc->an = an;
            sc->gen = gen0;
        }
        return open_err == ENOENT ? 0 : -1;   /* «пусто» — только подтверждённое ENOENT; отказ открытия — ошибка чтения */
    }
    char line[128];
    uint32_t n = 0;
    bool first = true, cont = false, locked = true;
    int chunk = 0;
    while (true) {
        if (!locked) {
            if (!radon_stats_lock(RS_LOCK_MS_READ)) {
                fclose(f);
                return -1;
            }
            locked = true;
        }
        if (!fgets(line, sizeof(line), f)) break;
        size_t l = strlen(line);
        bool full = l > 0 && line[l - 1] == '\n';
        if (cont) {
            cont = !full;   // продолжение слишком длинной строки — в анализе не участвует
            continue;
        }
        cont = !full;
        if (first) {
            first = false;
            continue;
        }
        if (full) l--;
        if (l > 0) {
            int64_t ts = 0;
            bool ok = hist_line_ts(line, l, &ts) && ts > 0;
            hist_an_feed(&an, ok, ts);
        }
        radon_row_t row;
        if (out && radon_csv_parse(line, &row) && row.ts >= lo && row.ts <= hi) {
            if (n < max) {
                out[n].ts = (int64_t)row.ts;
                out[n].v = row.radon;
                n++;
            } else if (truncated) {
                *truncated = true;
            }
        }
        if (++chunk >= 256) {
            chunk = 0;
            radon_stats_unlock();
            locked = false;
            if (cancel && cancel(ctx)) {
                fclose(f);
                return -1;
            }
            vTaskDelay(1);
        }
    }
    bool rerr = ferror(f) != 0;
    fclose(f);
    uint32_t gen1 = s_generation;
    if (locked) radon_stats_unlock();
    if (gen1 != gen0) return -2;
    if (rerr) return -1;
    if (sc) {
        sc->an = an;
        sc->bytes = bytes;
        sc->gen = gen0;
    }
    return (int)n;
}

// Дописать строки в конец файла (path == NULL — radon.csv). Вызывающий гарантирует, что порядок не нарушится
// (radex_arch_plan_write == APPEND). *expect — размер файла, каким его видел вызывающий (scan, потом — после каждой пачки):
// дозапись поколение файла не меняет, поэтому чужая дозапись между чтением и записью ловится по размеру. Возврат — n;
// -1 — ошибка записи (место кончилось; обрывок строки отсечён); -2 — файл менялся с момента чтения (поколение или размер),
// ничего не записано.
int radon_stats_hist_append(const char *path, const radon_arch_row_t *rows, uint32_t n, uint32_t gen, size_t *expect,
                            const hist_tail_t *tl)
{
    if (!rows || n == 0) return 0;
    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) return -1;
    int ret = -1;
    if (mounted) {
        const char *p = path ? path : filename;
        struct stat st;
        size_t sz = stat(p, &st) == 0 ? (size_t)st.st_size : 0;
        if (s_generation != gen || (expect && *expect != sz)) {
            ret = -2;
        } else if (rs_append_rows(p, rows, n, tl)) {
            ret = (int)n;
            if (expect) *expect = stat(p, &st) == 0 ? (size_t)st.st_size : 0;
        }
    }
    radon_stats_unlock();
    return ret;
}

typedef struct {
    FILE    *f;
    rs_fam_t fam;
    uint32_t gen;
    off_t    src_size;
    bool     changed;
    bool   (*cancel)(void *);
    void    *cctx;
} rs_mrg_t;

static bool mrg_write(void *c, const char *d, size_t n)
{
    rs_mrg_t *m = c;
    return m->f != NULL && fwrite(d, 1, n, m->f) == n;
}

// Слияние записано в .wip; здесь оно проверяется по размеру и «принимается» переименованием в .new — с этого момента файл
// считается полным (восстановление при старте доверяет только .new, .wip удаляет всегда).
static bool mrg_finish(void *c, uint64_t bytes)
{
    rs_mrg_t *m = c;
    bool ok = m->f != NULL;
    if (m->f) {
        if (fsg_close_write(m->f) != 0) ok = false;
        m->f = NULL;
    }
    struct stat st;
    ok = ok && stat(m->fam.wip, &st) == 0 && (uint64_t)st.st_size == bytes;
    if (ok) ok = rs_o_rename(NULL, m->fam.wip, m->fam.neu);
    return ok;
}

static void mrg_abort(void *c)
{
    rs_mrg_t *m = c;
    if (m->f) {
        (void)fsg_close_write(m->f);
        m->f = NULL;
    }
    remove(m->fam.wip);
}

static bool mrg_cancel(void *c)
{
    rs_mrg_t *m = c;
    return m->cancel != NULL && m->cancel(m->cctx);
}

// Устаревший принятый файл слияния (neu) убирается с повторами, а если remove не проходит — переименованием в wip (его
// восстановление удаляет всегда): иначе при следующем старте neu с БОЛЬШИМ числом строк вытеснил бы dst со свежими.
static void rs_discard_neu(const char *neu, const char *wip)
{
    if (!hist_discard(&RS_OPS, NULL, neu, wip)) {
        ESP_LOGE(TAG, "устаревший файл слияния %s убрать не удалось: при следующем старте он может заменить историю с меньшим числом строк", neu);
    }
}

static bool rs_main_create_allowed(void)
{
    rs_fam_t fam;
    rs_family(filename, &fam);
    return hist_append_allowed(&RS_OPS, NULL, &fam.n);
}

// Замена: только если файл не менялся с момента чтения (поколение и размер), иначе слияние отброшено целиком. Замена —
// hist_swap: исходник остаётся под именем .bak, пока результат не встал на место; при отказе rename исходник возвращается.
static bool mrg_replace(void *c)
{
    rs_mrg_t *m = c;
    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        rs_discard_neu(m->fam.neu, m->fam.wip);
        return false;
    }
    struct stat st;
    off_t now_size = stat(m->fam.dst, &st) == 0 ? st.st_size : 0;
    if (s_generation != m->gen || now_size != m->src_size) {
        radon_stats_unlock();
        m->changed = true;
        rs_discard_neu(m->fam.neu, m->fam.wip);
        return false;
    }
    bool ok = hist_swap(&RS_OPS, NULL, m->fam.dst, m->fam.neu, m->fam.bak);
    if (ok) {
        radon_stats_bump_generation();
    } else if (rs_o_exists(NULL, m->fam.dst)) {
        rs_discard_neu(m->fam.neu, m->fam.wip);
    } else {
        ESP_LOGE(TAG, "замена %s не удалась: файла истории нет, полные копии сохранены (%s, %s), дозапись запрещена",
                 m->fam.dst, m->fam.neu, m->fam.bak);
    }
    radon_stats_unlock();
    return ok;
}

// Слияние по времени: файл (path == NULL — radon.csv) читается целиком в PSRAM под блокировкой, результат пишется во
// временный файл БЕЗ блокировки, замена — под блокировкой и только после проверки размера нового файла. rows — по
// возрастанию времени. Любой сбой до замены оставляет исходный файл нетронутым. Возврат — hist_rc_t.
// recon != NULL — режим сверки файла замера (hist_merge.h): rows — рабочий массив (сжимается), строки, уже бывшие в файле,
// пропускаются, сглаженные дубли убираются; если менять нечего, файл не трогается (st->unchanged).
int radon_stats_hist_merge(const char *path, radon_arch_row_t *rows, uint32_t n, uint32_t gen, const hist_recon_t *recon,
                           bool (*cancel)(void *), void *ctx, hist_stat_t *st, const hist_tail_t *tl)
{
    memset(st, 0, sizeof(*st));
    if (!mounted) return HIST_ERR_WRITE;
    if (rs_ota_refuse("слияние истории")) return HIST_ERR_OTA;   /* (3.4): архив и журнал */
    rs_mrg_t *m = heap_caps_calloc(1, sizeof(*m), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m) return HIST_ERR_MEM;
    rs_family(path ? path : filename, &m->fam);
    m->gen = gen;
    m->cancel = cancel;
    m->cctx = ctx;
    if (hist_recover(&RS_OPS, NULL, &m->fam.n) < 0) {
        ESP_LOGE(TAG, "слияние %s: остатки прежней замены восстановить не удалось", m->fam.dst);
        free(m);
        return HIST_ERR_WRITE;
    }
    int rc = 0;
    char *txt = NULL;
    hist_line_t *idx = NULL;
    size_t len = 0;
    if (!radon_stats_lock(RS_LOCK_MS_WRITE)) {
        free(m);
        return HIST_ERR_WRITE;
    }
    if (s_generation != gen) {
        rc = HIST_ERR_CHANGED;
    } else {
        struct stat sst;
        if (stat(m->fam.dst, &sst) == 0) len = (size_t)sst.st_size;
        m->src_size = (off_t)len;
        txt = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!txt) {
            rc = HIST_ERR_MEM;
        } else {
            txt[len] = 0;
            if (len > 0) {
                FILE *f = fopen(m->fam.dst, "r");
                bool ok = f != NULL && fread(txt, 1, len, f) == len;
                if (f) fclose(f);
                if (!ok) rc = HIST_ERR_WRITE;
            }
        }
    }
    radon_stats_unlock();
    if (rc == 0) {
        uint32_t cap = hist_count_lines(txt, len);
        idx = heap_caps_malloc((size_t)cap * sizeof(*idx), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!idx) {
            rc = HIST_ERR_MEM;
        } else {
            bool dry = recon && recon->rep && recon->rep->dry;   // подсчёт замены участка: ничего не пишется
            m->f = dry ? NULL : fopen(m->fam.wip, "w");
            if (!dry && !m->f) {
                rc = HIST_ERR_WRITE;
            } else {
                const hist_fs_t fs = { mrg_write, mrg_finish, mrg_abort, mrg_replace, mrg_cancel };
                rc = hist_merge_commit_tail(txt, len, idx, cap, rows, n, recon, &fs, m, st, tl);
                if (rc == HIST_ERR_REPLACE && m->changed) rc = HIST_ERR_CHANGED;
                if (rc != HIST_OK) mrg_abort(m);   /* ранние возвраты (ORDER, MEM) не закрывали файл и оставляли .wip */
                if (rc == HIST_OK && st->unchanged) mrg_abort(m);   // писать было нечего: временный файл убрать
            }
        }
    }
    free(idx);
    free(txt);
    ESP_LOGI(TAG, "слияние %s: код %d, старых строк %u, новых %u, байт %u", m->fam.dst, rc, (unsigned)st->old_rows,
             (unsigned)st->new_rows, (unsigned)st->bytes);
    free(m);
    return rc;
}

// ── Очередь живых точек: занятость ───────────────────────────────────────────────────────────────────────────
// hold_try — занять очередь, если её никто не держит (загрузка архива держит её сама через radon_stats_hold(true)).
bool radon_stats_hold_try(void)
{
    bool ok;
    portENTER_CRITICAL(&s_hold_mux);
    ok = !s_hold_on;
    if (ok) s_hold_on = true;
    portEXIT_CRITICAL(&s_hold_mux);
    return ok;
}

bool radon_stats_hold_active(void)
{
    return s_hold_on;
}

// ── Запись строк в историю и в файл идущего замера (журнал прибора) ────────────────────────────────────────────
// rows — по ВОЗРАСТАНИЮ времени; вызывающий держит очередь живых точек (hold). Дописывает в конец истории, если это безопасно
// (radex_arch_plan_write), иначе сливает по времени; то же для файла идущего замера (сверка с его содержимым). Ёмкость по
// обоим файлам считается ДО записи. Возврат — n, -1 — отказ или ошибка (история не тронута, если отказ до записи).
#ifdef CONFIG_RADEX_USB_POLL_PERIOD_S
#define RS_POLL_S CONFIG_RADEX_USB_POLL_PERIOD_S
#else
#define RS_POLL_S 600
#endif

int radon_stats_hist_store(radon_arch_row_t *rows, uint32_t n)
{
    static const hist_tail_t tl = { false, 0, "j" };   /* : журнал прибора — tsrc «j», часы прибора неизвестны   */
    if (!mounted || !rows || n == 0) return 0;
    radon_hist_scan_t sc;
    int m = -2;
    for (int a = 0; a < 3 && m == -2; a++) m = radon_stats_hist_scan(NULL, 1, 0, NULL, 0, NULL, &sc, NULL, NULL);
    if (m < 0) return -1;
    radon_hist_space_t sp;
    radon_stats_hist_space(&sp);
    size_t tbytes = sp.test_start > 0 ? sp.test_bytes : 0;
    int plan = radex_arch_plan_write(&sc.an, rows[0].ts, n);
    uint32_t cap;
    if (plan == RADEX_ARCH_PLAN_APPEND) {
        cap = hist_append_cap_rows(sp.file_bytes, tbytes, sp.fs_total, sp.fs_used);
    } else {
        int32_t mc = hist_merge_cap_rows(sp.file_bytes, tbytes, sp.fs_total, sp.fs_used);
        cap = mc < 0 ? 0 : (uint32_t)mc;
    }
    if (n > cap) {
        ESP_LOGW(TAG, "журнал: %u строк не помещаются в историю (ёмкость %u) — не записано", (unsigned)n, (unsigned)cap);
        return -1;
    }
    if (plan == RADEX_ARCH_PLAN_APPEND) {
        size_t expect = sc.bytes;
        if (radon_stats_hist_append(NULL, rows, n, sc.gen, &expect, &tl) < 0) return -1;
    } else {
        hist_stat_t hs;
        if (radon_stats_hist_merge(NULL, rows, n, sc.gen, NULL, NULL, NULL, &hs, &tl) != HIST_OK) return -1;
    }
    if (sp.test_start > 0) {
        char tf[48];
        radon_stats_test_file(sp.test_start, tf, sizeof(tf));
        uint32_t k0 = 0;
        while (k0 < n && rows[k0].ts < (int64_t)sp.test_start) k0++;
        radon_arch_row_t *tr = k0 < n ? heap_caps_malloc((size_t)(n - k0) * sizeof(*tr), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        if (tf[0] && tr) {
            memcpy(tr, rows + k0, (size_t)(n - k0) * sizeof(*tr));
            radon_hist_scan_t tsc;
            int tm = -2;
            for (int a = 0; a < 3 && tm == -2; a++) tm = radon_stats_hist_scan(tf, 1, 0, NULL, 0, NULL, &tsc, NULL, NULL);
            if (tm >= 0) {
                const hist_recon_t rcn = { HIST_RECON_WINDOW_S, HIST_RECON_PAIR_S, (RS_POLL_S > 600 ? RS_POLL_S : 600) + 60, NULL };
                hist_stat_t ts;
                int mrc = radon_stats_hist_merge(tf, tr, n - k0, tsc.gen, &rcn, NULL, NULL, &ts, &tl);
                if (mrc != HIST_OK) ESP_LOGW(TAG, "журнал: файл замера %s не обновлён (код %d)", tf, mrc);
            }
        }
        free(tr);
    }
    return (int)n;
}

// ── Журнал прибора: «Сохранить в историю» ────────────────────────────────────────────────────────────────────
// Записи журнала (BLE или USB) -> строки истории: radon = СЫРАЯ ОА (unk_f10), radon_avg = скользящее среднее (oa) — как у
// записей архива (radex_arch_journal_row); прежде в обе колонки шла oa, то есть сглаженное значение. Порядок записей в
// журнале — от новых к старым, поэтому строки собираются и записываются по ВОЗРАСТАНИЮ времени (прежний код дописывал их
// по убыванию и нарушал порядок файла). Дедуп с историей — теми же правилами, что у архива (radex_arch_mark): окно ±180 с и
// сопоставление по значению для живых точек с фазой 0..период опроса.
#define RS_JOURNAL_EX_MAX 512

static int rs_cmp_pt_desc(const void *a, const void *b)
{
    uint32_t x = ((const radex_arch_pt_t *)a)->t, y = ((const radex_arch_pt_t *)b)->t;
    return x < y ? 1 : (x > y ? -1 : 0);
}

static int rs_cmp_hp(const void *a, const void *b)
{
    int64_t x = ((const hist_pt_t *)a)->ts, y = ((const hist_pt_t *)b)->ts;
    return x < y ? -1 : (x > y ? 1 : 0);
}

// Рабочие массивы журнала — в PSRAM одним блоком (не на стеке httpd, не в статической внутренней RAM).
typedef struct {
    radex_arch_pt_t   pts[RADEX_J_MAX_REC];
    radon_arch_row_t  rows[RADEX_J_MAX_REC];
} rs_jbuf_t;

// Новые для истории строки журнала по возрастанию времени -> b->rows. Возврат — их число, -1 — ошибка.
static int rs_journal_plan(const radex_journal_t *j, time_t board_unix_now, rs_jbuf_t *b)
{
    if (!mounted || !j || !j->have_summary || j->n_records == 0) return -1;
    if (!is_valid_time(board_unix_now)) return -1;
    int64_t offset = radex_journal_calib_offset(board_unix_now, j->summary.time_raw);
    uint8_t n_rec = j->n_records > RADEX_J_MAX_REC ? RADEX_J_MAX_REC : j->n_records;
    radex_arch_pt_t *pts = b->pts;
    radon_arch_row_t *rows = b->rows;
    uint32_t np = 0;
    int64_t tmin = 0, tmax = 0;
    for (uint8_t i = 0; i < n_rec; i++) {
        radon_arch_row_t r;
        int64_t ts = (int64_t)radex_journal_calib_abs(j->records[i].time_raw, offset);
        if (ts <= 0 || ts > 0xFFFFFFF0LL || !radex_arch_journal_row(&j->records[i], ts, &r)) continue;
        radex_arch_pt_t *p = &pts[np++];
        p->t = (uint32_t)ts;
        p->oa = r.radon;
        p->avg = r.radon_avg;
        p->t10 = isnan(r.temp) ? 9999 : (int16_t)lroundf(r.temp * 10.0f);
        p->rh = isnan(r.hum) ? 255 : (uint8_t)lroundf(r.hum);
        p->skip = 0;
        if (np == 1 || ts < tmin) tmin = ts;
        if (np == 1 || ts > tmax) tmax = ts;
    }
    if (np == 0) return 0;
    qsort(pts, np, sizeof(pts[0]), rs_cmp_pt_desc);
    int lag = radex_arch_lag_s(pts, np, RS_POLL_S);
    hist_pt_t *ex = heap_caps_malloc(RS_JOURNAL_EX_MAX * sizeof(*ex), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *used = heap_caps_malloc(RS_JOURNAL_EX_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ex || !used) {
        free(ex);
        free(used);
        return -1;
    }
    int m = -2;
    bool trunc = false;
    for (int a = 0; a < 3 && m == -2; a++) {
        m = radon_stats_hist_scan(NULL, tmin - RADEX_ARCH_DEDUP_WINDOW_S, tmax + lag, ex, RS_JOURNAL_EX_MAX, &trunc, NULL, NULL, NULL);
    }
    if (m < 0) {
        free(ex);
        free(used);
        return -1;
    }
    if (trunc) ESP_LOGW(TAG, "журнал: окно сверки обрезано по %d строкам — возможны повторные записи", RS_JOURNAL_EX_MAX);
    qsort(ex, (size_t)m, sizeof(ex[0]), rs_cmp_hp);
    radex_arch_mark_t mk;
    radex_arch_mark(pts, np, 0, (int64_t)board_unix_now, ex, used, (uint32_t)m, RADEX_ARCH_DEDUP_WINDOW_S, lag, &mk);
    free(ex);
    free(used);
    int cnt = 0;
    for (int i = (int)np - 1; i >= 0; i--) {
        if (pts[i].skip == 0) radex_arch_pt_to_row(&pts[i], 0, &rows[cnt++]);
    }
    return cnt;
}

int radon_stats_journal_preview(const radex_journal_t *j, time_t board_unix_now)
{
    rs_jbuf_t *b = heap_caps_malloc(sizeof(*b), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return -1;
    int n = rs_journal_plan(j, board_unix_now, b);
    free(b);
    return n;
}

// -1 — ошибка или отказ по месту; -2 — занято (идёт загрузка архива или другое сохранение).
int radon_stats_journal_save(const radex_journal_t *j, time_t board_unix_now)
{
    if (!radon_stats_hold_try()) return -2;
    rs_jbuf_t *b = heap_caps_malloc(sizeof(*b), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int n = b ? rs_journal_plan(j, board_unix_now, b) : -1;
    if (n > 0 && radon_stats_hist_store(b->rows, (uint32_t)n) < 0) n = -1;
    free(b);
    radon_stats_hold(false);
    return n;
}
