// Полная загрузка архива прибора по USB — чистая логика без ESP-IDF, хост-тест test/host/test_radex_archive.c.
// Порядок запросов:
// 0x0C04 -> 0x0C0D (заголовок: сессии по 18 байт, от новой к старой) -> ОДИН 0x0C05 на последнюю запись -> страницы
// 0x0C0E по 22 записи; страницы идут СКВОЗЬ сессии по убыванию. Читатель принимает ввод-вывод через radex_arch_io_t
// (в прошивке — radex_archive_job.c поверх radex_usb.c, в тесте — модель прибора), поэтому на хосте проверяется на
// синтетическом архиве любого объёма.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "radex_ekosf.h"
#include "hist_merge.h"      // radon_arch_row_t, hist_an_t

#define RADEX_ARCH_MAX_RECORDS     65536u   // сквозной индекс — u16: записей не больше 65 536
#define RADEX_ARCH_DEDUP_WINDOW_S  180
#define RADEX_ARCH_OA_MAX          1.0e6f   // ОА выше — не значение (в исходной строке истории не поместилось бы)
#define RADEX_ARCH_VAL_TOL         0.006f   // допуск сравнения ОА живой строки и записи архива (округление до 2 знаков)
#define RADEX_ARCH_PAGE_GAP_MS     100      // Пауза между страницами: ~125 мс.
#define RADEX_ARCH_SEEK_SETTLE_MS  150      // пауза после 0x0C05: ~103 мс

// Запись в промежуточном буфере (PSRAM): 16 байт. Порядок в буфере — как читается: новейшая первой.
// oa — СЫРАЯ ОА цикла (USB @8), avg — скользящее среднее записи (USB @12). Колонка radon истории = oa — как у живых
// точек (radon_last). Колонка radon_avg НЕ равна живой: у живой точки это средняя сессии прибора (параметр 0x0040), у
// записи архива — скользящее среднее. Расчёты (оценка, методика) берут radon.
typedef struct {
    uint32_t t;      // с от 2000-01-01 по часам прибора (местное)
    float    oa;     // сырая ОА цикла, Бк/м3
    float    avg;    // скользящее среднее ОА, Бк/м3
    int16_t  t10;    // температура x10, °C
    uint8_t  rh;     // влажность, %
    uint8_t  skip;   // 0 — новая; 1 — повтор внутри архива; 2 — уже есть в истории; 3 — негодная (время или значение вне допустимого)
    uint16_t idx;    // Э2: номер записи в сессии (radex_arch_rec_t.idx) — ключ записи журнала
    uint8_t  sess;   // Э2: индекс сессии, младший байт (raw0)
    uint8_t  dflags; // Э2: байт флагов записи прибора
} radex_arch_pt_t;

// Ввод-вывод. Все функции вызываются из одной задачи.
typedef struct {
    bool (*header)(void *ctx, radex_arch_hdr_t *h);                    // 0x0C04 + 0x0C0D; false — сбой
    bool (*seek)(void *ctx, uint16_t gidx);                            // 0x0C05 + пауза; false — сбой
    int  (*page)(void *ctx, radex_arch_rec_t *out, int max);           // 0x0C0E: число записей; 0 — конец (заглушка); <0 — сбой
    bool (*cancel)(void *ctx);                                         // true — прервать (отмена или обрыв USB)
    void (*progress)(void *ctx, uint32_t read, uint32_t want);         // после каждой страницы; может быть NULL
} radex_arch_io_t;

typedef enum {
    RADEX_ARCH_OK          = 0,
    RADEX_ARCH_ERR_IO      = -1,   // сбой USB (заголовок, позиционирование или страница)
    RADEX_ARCH_ERR_SEQ     = -2,   // порядок записей нарушен (пропуск, дубль, чужая сессия)
    RADEX_ARCH_ERR_CANCEL  = -3,   // отменено
    RADEX_ARCH_ERR_HEADER  = -4,   // заголовок противоречив (сумма записей сессий не равна сквозному индексу + 1)
    RADEX_ARCH_ERR_EMPTY   = -5,   // в приборе нет записей
    RADEX_ARCH_ERR_SHORT   = -6,   // поток закончился раньше, чем набрано нужное число записей
    RADEX_ARCH_ERR_CAP     = -7,   // буфер меньше нужного
    RADEX_ARCH_ERR_FULL    = -8,   // новых записей больше, чем помещается в историю (ничего не записано)
    RADEX_ARCH_ERR_TIMEOUT = -9,   // задание не стартовало за отведённое время (или прибор пропал до старта)
    RADEX_ARCH_ERR_NOCLOCK = -10,  // часы прибора не прочитаны: абсолютное время записей неизвестно, в историю не писать
    RADEX_ARCH_ERR_CHAIN   = -11,  // замена участка: список сессий неполный (chain_ok == false)
    RADEX_ARCH_ERR_PARTIAL = -12,  // замена участка: прочитан не весь архив (max или число записей не по заголовку)
    RADEX_ARCH_ERR_HOLE    = -13   // замена участка: между годными записями есть негодные (время или значение)
} radex_arch_rc_t;

typedef struct {
    uint32_t total;        // записей в приборе (сквозной индекс + 1)
    uint32_t want;         // сколько читаем (min(total, want_max))
    uint32_t read;         // прочитано и принято
    uint32_t pages;        // запрошено страниц
    uint32_t reseeks;      // повторов 0x0C05 из-за чужой позиции первой страницы
    uint16_t last_gidx;
    uint16_t cur_session;
    uint8_t  n_sess;       // сессий в заголовке (не больше RADEX_ARCH_MAX_SESS = 26: заголовок 486 Б; поведение прибора при большем числе сессий не известно)
    bool     chain_ok;     // список сессий полный (у самой старой нет ссылки на предыдущую)
    uint32_t newest_t;     // время новейшей записи, с от 2000 (0 — нет)
    bool     ring;         // память прибора перезаписана по кругу: доступны только последние total записей
} radex_arch_info_t;

// Замена участка на перезаписанном кольце: сколько самых старых строк архива (по возрастанию времени) не включать в
// замену, чтобы не удалить точки платы, которых в приборе уже нет.
uint32_t radex_arch_ring_trim(const radon_arch_row_t *rows, uint32_t nn, int lag_s);

// Сколько новейших записей идёт в замену участка. На перезаписанном кольце — только текущая сессия: поправка часов одна
// (по нынешним часам прибора), а смена часов закрывает сессию, поэтому метки прежних сессий могут быть сдвинуты и замена
// по ним удалила бы точки платы, которых в приборе нет.
static inline uint32_t radex_arch_replace_span(const radex_arch_info_t *info, uint32_t cur_count)
{
    return info->ring && cur_count < info->read ? cur_count : info->read;
}

// Только заголовок (предпросмотр). hdr — буфер вызывающего (не на стек: ~520 байт).
int radex_arch_header(const radex_arch_io_t *io, void *ctx, radex_arch_hdr_t *hdr, radex_arch_info_t *info);

// Заголовок + чтение до want = min(total, want_max) НОВЕЙШИХ записей в dst[0..read-1] (новейшая первой).
// Все записи сверяются с ожидаемой парой (сессия, номер): в перечисленных сессиях строго, в неперечисленных
// (если сессий больше 26) — по цепочке номеров. Первая страница не с ожидаемой позиции — один повтор 0x0C05.
// Чтение по заголовку, уже прочитанному radex_arch_header (без повторного запроса заголовка): hdr и info — его результат.
int radex_arch_read_body(const radex_arch_io_t *io, void *ctx, const radex_arch_hdr_t *hdr, radex_arch_pt_t *dst,
                         uint32_t dst_cap, uint32_t want_max, radex_arch_info_t *info);
int radex_arch_read_all(const radex_arch_io_t *io, void *ctx, radex_arch_hdr_t *hdr, radex_arch_pt_t *dst,
                        uint32_t dst_cap, uint32_t want_max, radex_arch_info_t *info);

typedef struct {
    uint32_t novel;          // новых (skip == 0)
    uint32_t dup_existing;   // уже есть в истории (±window_s)
    uint32_t dup_self;       // повтор внутри самого архива (±window_s)
    uint32_t bad_time;       // абсолютное время вне допустимых границ
    uint32_t bad_val;        // ОА не число (NaN, inf) или отрицательная — в историю не идёт
} radex_arch_mark_t;

// Абсолютное время = t + offset. existing — строки истории (метка и значение radon) по возрастанию времени (m штук),
// used — рабочий массив на m байт («строка уже сопоставлена записи»). Ставит pts[i].skip. Живая точка истории привязана к
// времени опроса и позже конца цикла на 0..период опроса; lag_s — верхняя граница этого сдвига (radex_arch_lag_s).
// Правила сопоставления — в radex_archive.c (комментарий к функции).
void radex_arch_mark(radex_arch_pt_t *pts, uint32_t n, int64_t offset, int64_t now_unix, const hist_pt_t *existing,
                     uint8_t *used, uint32_t m, int window_s, int lag_s, radex_arch_mark_t *out);

// Замена участка архивом: можно ли (см. radex_archive.c). mark уже выполнен БЕЗ строк истории. RADEX_ARCH_OK или код ошибки
// (CHAIN, PARTIAL, EMPTY, HOLE); при ошибке в историю ничего не пишется.
// expect_total — число записей по ПЕРВОМУ заголовку задания (тому, что видел предпросмотр): любое расхождение с тем, что
// оказалось в info после чтения, и любая неполнота (read != total) — PARTIAL.
int radex_arch_replace_check(const radex_arch_pt_t *pts, uint32_t n, const radex_arch_info_t *info, uint32_t expect_total);

// Верхняя граница сдвига живой метки: max(период цикла прибора по записям, период опроса) + 60 с, не больше 7260 с.
int radex_arch_lag_s(const radex_arch_pt_t *pts, uint32_t n, int poll_s);

// Строка истории из записи журнала: radon = сырая ОА (unk_f10), radon_avg = oa; при негодной сырой radon = oa.
// false — запись негодна (oa не число, отрицательная или больше RADEX_ARCH_OA_MAX).
bool radex_arch_journal_row(const radex_journal_record_t *r, int64_t ts, radon_arch_row_t *out);

// Строка истории из записи архива: radon = oa (сырая), radon_avg = avg (скользящее), время = t + offset;
// температура вне -60..90 и влажность вне 0..100 — NAN («нет данных»).
void radex_arch_pt_to_row(const radex_arch_pt_t *p, int64_t offset, radon_arch_row_t *r);

// Как писать новые строки в файл истории (radon.csv или файл замера): по анализу файла (an) и первой (самой ранней)
// метке новых строк first_new_ts (nn — сколько их).
typedef enum {
    RADEX_ARCH_PLAN_NONE   = 0,   // писать нечего и файл в порядке
    RADEX_ARCH_PLAN_APPEND = 1,   // файл в порядке и все новые строки не старше его хвоста — дописать в конец
    RADEX_ARCH_PLAN_MERGE  = 2    // вставить по времени и/или упорядочить уже нарушенный файл
} radex_arch_plan_t;
int radex_arch_plan_write(const hist_an_t *an, int64_t first_new_ts, uint32_t nn);

// Разбор параметра max из строки запроса: только десятичные цифры, значение 1..RADEX_ARCH_MAX_RECORDS. false — иначе.
bool radex_arch_parse_max(const char *s, uint32_t *out);

// Строгий разбор строки запроса POST /api/archive/start (без «?»; порядок ключей любой, каждый не более одного раза):
// "" — загрузка; "max=N" — загрузка последних N; "mode=replace" — замена участка; "mode=replace&dry=1" — её подсчёт.
// Всё прочее (неизвестный ключ, повтор, значение mode не replace, слишком длинное значение, dry без mode=replace,
// max вместе с mode, пустое значение) — ошибка, запрос не запускается. Возврат — RADEX_ARCH_Q_*.
#define RADEX_ARCH_Q_LOAD        0
#define RADEX_ARCH_Q_REPLACE     1
#define RADEX_ARCH_Q_REPLACE_DRY 2
#define RADEX_ARCH_Q_BAD_MAX    (-1)
#define RADEX_ARCH_Q_BAD_MODE   (-2)
int radex_arch_parse_query(const char *q, uint32_t *max);

// Проверка ёмкости истории ДО записи: OK — новые записи помещаются; RADEX_ARCH_ERR_FULL — нет, писать нельзя.
int radex_arch_fit(uint32_t novel, uint32_t cap_rows);

// Оценка оставшегося времени, с: pages_done страниц за elapsed_ms, всего pages_total.
uint32_t radex_arch_eta_s(uint32_t pages_done, uint32_t elapsed_ms, uint32_t pages_total);
