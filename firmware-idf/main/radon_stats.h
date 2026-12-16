/* 
    История показаний радона на флеш-памяти, средние за периоды и оценка соответствия
    помещений нормативу по рациональному методу.
    *
    Все величины — по объёмной активности (ОА) радона, Бк/м³. Нормативы РФ по ОА:
    200 для новых и реконструированных зданий, 400 для эксплуатируемых (в НРБ-99/2009 они
    заданы по ЭРОА вдвое меньшими значениями, при факторе равновесия 0.5).
     */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "radex_journal_parse.h"/* radex_journal_t для journal_preview/save */
#include "hist_merge.h"/* HIST_TAG_MAX, hist_tail_t */

/**
 * Структура для хранения статистики за период.
 * mean — среднее значение ОА радона за период, Бк/м³.
 * points — количество измерений.
 * coverage — доля периода, покрытая измерениями (0..1).
 * span_sec — фактически охваченный срок в секундах.
 * valid — признак достаточности данных для достоверной оценки.
 */
typedef struct {
    float    mean;
    uint32_t points;
    float    coverage;
    uint32_t span_sec;
    bool     valid;
} radon_period_t;

/**
 * Результат оценки соответствия нормативу.
 * TOO_SHORT — измерение слишком короткое.
 * COMPLIES — соответствует нормативу.
 * EXCEEDS — превышает норматив.
 * UNCERTAIN — неопределённый результат («серая зона»).
 */
typedef enum {
    RADON_VERDICT_TOO_SHORT = 0,
    RADON_VERDICT_COMPLIES,
    RADON_VERDICT_EXCEEDS,
    RADON_VERDICT_UNCERTAIN
} radon_verdict_t;

/* 
    Результат оценки соответствия помещений нормативу.
    verdict — итоговая оценка.
    c — среднее значение ОА радона за период, Бк/м³.
    uv — временная неопределённость по таблице методики.
    kp — коэффициент кратности (−1, если не определён в ограниченном режиме вентиляции).
    crit1, crit2 — вычисленные значения критериев.
    days — длительность измерения в сутках.
    c_rl — применённый норматив (Бк/м³).
    restricted — режим вентиляции: true — окна и двери постоянно закрыты.
    u_d_eff — фактически применённая инструментальная неопределённость (доля, k=2),
      вошедшая в crit1/crit2 после применения нижнего порога 0.2.
      Ноль — оценка не дошла до применения u_d (verdict остался too_short раньше клампа).
     */
typedef struct {
    radon_verdict_t verdict;
    float    c;
    float    uv;
    float    kp;
    float    crit1;
    float    crit2;
    uint32_t days;
    float    c_rl;
    bool     restricted;
    float    u_d_eff;
    bool     crit2_met;   /* crit2 > c_rl по точному float (в JSON crit2 округлён до 0.1) */
} radon_assess_t;

/**
 * Инициализация модуля.
 * Возвращает true при успешной инициализации.
 */
bool radon_stats_init(void);
int  radon_stats_mount_error(void);   /* 0 — смонтировано; иначе esp_err_t отказа (раздел не форматировался, история цела) */

/* Файл истории /data/radon.csv записывается из задачи BLE-стека (колбэк измерения -> radon_stats_add) и читается из
   задачи httpd (/api/history/range, /api/export.csv, /api/tests/points). Поскольку это разные задачи FreeRTOS,
   требуется синхронизация доступа к файлу, особенно во время операций прореживания (remove + rename).
   
   Все публичные функции модуля берут мьютекс самостоятельно. Явная пара lock/unlock необходима только для
   web_server.c, который открывает radon_stats_file() через fopen(), минуя модуль. Мьютекс является рекурсивным, так
   как radon_stats_add() вызывает radon_stats_test_start(), а radon_stats_reset() — radon_stats_add(). Если lock
   вернул false, вызывать unlock запрещено. */
bool radon_stats_mutex_create(void);   /* зовётся из radon_stats_init() */
bool radon_stats_lock(uint32_t timeout_ms);
void radon_stats_unlock(void);
uint32_t radon_stats_lock_timeouts(void);   /* диагностика, в норме 0 */

/* Держать мьютекс всю потоковую отдачу (export/history_range) нельзя: на файле 188 КБ и RSSI -88 дБм один экспорт
   занимает ~14 с, дольше таймаута писателя, и показание из BLE-задачи теряется (lock_timeouts стал 1).
   
   Длинному читателю мьютекс на всю отдачу не нужен: штатный писатель только дописывает в конец, а дозапись читателю
   не вредит — он просто не увидит самых новых байт. Опасны лишь операции, которые файл пересобирают: прореживание при
   переполнении, radon_stats_compact(), radon_stats_reset(), radon_stats_start_test(). Каждая из них увеличивает
   счётчик поколения.
   
   Правило для читателя: запомнить поколение до начала отдачи и сверять его по ходу; изменилось — файл под нами
   пересобрали, ответ доотдавать нельзя, его надо оборвать. Так у писателя нет ожидания вовсе, а склеенного из двух
   разных файлов ответа не возникает. */
uint32_t radon_stats_generation(void);
void radon_stats_bump_generation(void);   /* Э2: xh.c и xlog.c (USB) сообщают о смене копии истории */

/**
 * Добавление нового измерения в историю.
 * ts — метка времени измерения.
 * radon — значение ОА радона, Бк/м³.
 * radon_avg — среднее значение ОА радона за период, Бк/м³.
 * temp — температура воздуха, °C.
 * hum — относительная влажность, %.
 */
/* dev — часы прибора этого замера (секунды Unix по поясу платы), 0 — неизвестны. */
void radon_stats_add(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum);

/* журнал прибора → radon.csv. Калибровка НА ЛЕТУ (journal_calib.h):
   offset = board_unix_now (часы шлюза, NTP) − summary.time_raw; дедуп ±180 с
   с уже существующими точками (окно вокруг диапазона записей журнала, не весь
   файл). preview — только считает НОВЫЕ точки; save — то же и записывает их
   (r4): по ВОЗРАСТАНИЮ времени, в конец истории или слиянием (порядок файла —
   инвариант), в историю и в файл идущего замера; radon = сырая ОА (unk_f10),
   radon_avg = скользящее (oa). Возврат: >=0 — число новых точек; -1 — не готово
   (часы шлюза не синхронизированы, нет сводки/записей) либо нет места; -2 —
   занято (идёт загрузка архива или другое сохранение). */
int radon_stats_journal_preview(const radex_journal_t *j, time_t board_unix_now);
int radon_stats_journal_save(const radex_journal_t *j, time_t board_unix_now);

/* перевести записи с относительными метками (отрицательные секунды
   от включения) в реальное время. Вызывать, когда часы стали известны.
   Возвращает число переведённых записей, 0 — переводить было нечего, -1 — сбой. */
int radon_stats_rebase(time_t now);

/* Оценка соответствия нормативу по интервалу истории (0 — граница не задана). radon_stats_period и radon_stats_assess
   удалены — вызовов не было, /api/stats считает через агрегат hist_agg.h. */
void radon_stats_assess_range(time_t from, time_t to,
                              float c_rl, float u_d, bool restricted,
                              radon_assess_t *out);
/* JSON одной оценки по интервалу — для маршрута /api/assess. */
int  radon_stats_assess_json(char *buf, size_t len, time_t from, time_t to,
                             float c_rl, float u_d, bool restricted);

/**
 * Формирование JSON-представления данных оценки.
 * buf — буфер для вывода.
 * len — длина буфера.
 * c_rl — применённый норматив (Бк/м³).
 * u_d — неопределённость измерения.
 * restricted — режим вентиляции: true — окна и двери постоянно закрыты.
 * Возвращает длину сформированной строки или -1 при ошибке.
 */
int  radon_stats_json(char *buf, size_t len, float c_rl, float u_d, bool restricted);

/**
 * Получение пути к файлу истории.
 * Возвращает указатель на строку с путём к файлу.
 */
const char *radon_stats_file(void);
#include <stdio.h>
/* Э2.6: открыть историю на чтение (path NULL — radon.csv). BLE — fopen; USB — поток копии журнала (xh_open). */
FILE *radon_stats_hist_fopen(const char *path);
/* канонический заголовок файла истории (экспорт подменяет им заголовок прежних версий). */
const char *radon_stats_csv_header(void);

/* Одна строка истории после разбора. w — вес строки: сколько исходных измерений в неё вошло.
   У сырой записи 1; у строки после уплотнения (radon_stats_compact) — число свёрнутых измерений,
   записанное шестым полем. Суточная средняя из 25 измерений и одиночная точка — не одно и то же.
   
   Разбор строки живёт в одном месте намеренно: ранее шестое поле читали несколько функций,
   что приводило к неверному количеству точек в /api/history/range. */
typedef struct {
    time_t   ts;
    float    radon;
    float    radon_avg;
    float    temp;
    float    hum;
    uint32_t w;
    int64_t  dev;                 /* часы прибора, секунды Unix; 0 — неизвестны */
    char     src[HIST_TAG_MAX];   /* источник метки ts (tsrc, hist_merge.h); "" — неизвестен */
} radon_row_t;
/* годная строка для всех чисел (range, stats, assess): конечное значение, не меньше 0, вес больше 0 */
static inline bool radon_row_valid(float radon, uint32_t w) { return radon == radon && radon >= 0.0f && radon <= 3.4e38f && w > 0; }

/* Разбор одной строки файла истории. false — строка не данные (заголовок, мусор, обрыв записи).
   Незаполненные поля получают NAN, вес — 1. */
bool radon_csv_parse(const char *line, radon_row_t *out);

/* Приём истории извне (POST /api/history/import). Приём потоковый: begin() открывает временный файл, line() проверяет
   и пишет одну строку, commit() под мьютексом подменяет рабочий файл целиком. До commit() рабочая история не
   трогается: обрыв связи посреди загрузки оставляет старые данные на месте. */
bool radon_stats_import_begin(void);
bool radon_stats_import_line(const char *line);
int  radon_stats_import_commit(void);   /* принято строк данных, -1 — ошибка */
void radon_stats_import_abort(void);
uint32_t radon_stats_import_rejected(void);        /* отклонено строк с весом больше 1 (USB) или с бесконечным значением (последний импорт) */
uint32_t radon_stats_import_staged(void);   /* строк данных в текущем импорте, до commit */
bool radon_stats_import_partial(uint32_t *want);   /* последний импорт записан не целиком; want — сколько строк планировалось */

/* Результат записывается отдельным файлом /data/test_<первая метка>.csv, общая история не изменяется. Возвращает
   начало импортированного замера (0 — неудача); rows_out (можно NULL) — количество принятых строк. */
time_t radon_stats_import_commit_as_test(int *rows_out);

// Последнее записанное значение радона (NAN, если записей нет).
// Нужно после перезагрузки: иначе первое значение примут за новое.
float radon_stats_last_radon(void);

// Общий файл /data/radon.csv хранит всю историю бессрочно (интервал не ограничен окном замера). При активном замере
// каждая запись дублируется в файл /data/test_<tstart>.csv (путь вычисляется из tstart, отдельного поля в NVS нет).
// radon_stats_reset() удаляет только файл текущего замера, общая история сохраняется. */
bool   radon_stats_start_test(void);   // отметить начало теста «сейчас» + создать файл замера
bool   radon_stats_reset(void);        // удалить ФАЙЛ ЗАМЕРА и снять отметку (общую историю не трогает)
time_t radon_stats_test_start(void);

/* Начало текущего сеанса измерений прибора (эпоха платы, 0 — неизвестно); без явной отметки замера — начало окна оценки. */
void   radon_stats_set_dev_session(int64_t start);
/* Начало оценки по методу выбирает пользователь (assess_start.h): arg — "s" или эпоха; seen — номер и начало сеанса прибора. */
bool   radon_stats_assess_start_set(const char *arg);
void   radon_stats_dev_session_seen(int32_t session, int64_t start);

/* ЭФФЕКТИВНОЕ начало замера. Явная отметка (кнопка «Новый замер»)
   имеет приоритет; без неё возвращает метку ПЕРВОЙ записи истории — замер идёт
   по умолчанию, ручной клик на свежей плате и после «Сброса» не нужен. 0 —
   данных в истории ещё нет вовсе. Числа заключения от этого не меняются:
   radon_stats_assess_range() при from=0 уже считала длительность от первой
   записи (radon_stats.c:429), то есть «без отметки» и «с первой записи» —
   один и тот же расчёт. Всё, что пишет и удаляет ФАЙЛ замера
   (radon_stats_add, radon_stats_reset, radon_stats_tests_list_json),
   по-прежнему работает по ЯВНОЙ отметке radon_stats_test_start(): файла
   /data/test_<epoch>.csv у неявного замера нет и быть не должно — он
   дублировал бы всю общую историю. */
time_t radon_stats_test_start_eff(void);

/* Завершение теста фиксирует состояние: файл замера и отметка начала сохраняются, заключение рассчитывается по окну
   [tstart, tend] и не меняется от новых показаний. Отметка конца хранится в NVS ключом "tend" рядом с "tstart".
   radon_stats_finish_test(): сохраняет текущий замер в файл и ставит отметку конца. Если tstart не задан, фиксируется
   начало (без него невозможно определить границу окна). radon_stats_test_end(): 0 — тест идёт или не начат, иначе
   метка конца. */
bool   radon_stats_finish_test(void);
time_t radon_stats_test_end(void);

/* Путь к файлу активного замера. Пишет в out путь вида "/data/test_<epoch>.csv",
   либо пустую строку, если замер не начат. out_sz — как минимум 40 байт. */
void radon_stats_test_file(time_t start, char *out, size_t out_sz);

/* список сохранённых замеров (прошлых и текущего) как JSON-массив
   в buf. Каждый элемент: start (epoch), points, span_sec, active (совпадает ли
   с текущим tstart). Возвращает длину строки либо -1 при переполнении buf. */
int radon_stats_tests_list_json(char *buf, size_t len);

/* заключение по ОДНОМУ сохранённому замеру — источником служит его
   файл /data/test_<start>.csv, а не общая история. Формат ответа тот же, что у
   radon_stats_assess_json. Возвращает длину строки, -1 при ошибке (в том числе
   если start не задан). */
/* from/to — необязательный интервал ВНУТРИ замера. from=0 значит
   «от начала замера», to=0 — «по последнюю запись файла». Граница раньше начала
   замера подтягивается к нему: за его пределами в файле данных всё равно нет. */
int radon_stats_assess_test_json(char *buf, size_t len, time_t start,
                                 float c_rl, float u_d, bool restricted,
                                 time_t from, time_t to);

/* имя (метка) замера. Хранится отдельным реестром /data/labels.csv,
   а НЕ в имени файла: SPIFFS собран с CONFIG_SPIFFS_OBJ_NAME_LEN=32, а
   "/test_1788463052.csv" — уже 20 символов, и имя файла разбирается обратно в
   epoch. get возвращает длину (0 — имени нет), set принимает пустую строку как
   «снять имя»; допустимые символы — латиница, цифры, дефис, подчёркивание,
   остальное отбрасывается. */
int  radon_stats_test_label_get(time_t start, char *out, size_t out_sz);
bool radon_stats_test_label_set(time_t start, const char *label);

/* снять текущий замер в файл /data/test_<start>.csv — записи общей
   истории от начала замера. Нужно потому, что замер идёт по умолчанию (от
   первой записи истории), а файл создаёт только кнопка «Новый замер»: без
   снимка «Сохранить замер» было бы нечего сохранять. Возвращает начало
   сохранённого замера, 0 при неудаче; points_out (можно NULL) — сколько
   записей попало в файл. */
time_t radon_stats_test_snapshot(uint32_t *points_out);

/* удалить сохранённый замер — файл и имя. Идущий замер не удаляет
   (возвращает false): для него есть «Сброс», и обходить его подтверждение
   отдельной кнопкой в списке нельзя. */
bool radon_stats_test_delete(time_t start);

/* Содержимое ОДНОГО файла замера в формате точек — тот же JSON, что отдаёт
   /api/history/range, для переиспользования на странице (тот же парсер точек).
   start — epoch, которым назван файл (id замера). Возвращает длину либо -1,
   если файла с таким start не существует. */
int radon_stats_test_points_json(time_t start, char *buf, size_t len);
/* уплотнение истории по возрасту данных. Свежее raw_days суток —
   как есть, до hour_days — среднечасовые, старше — среднесуточные.
   Возвращает число строк после уплотнения либо -1. */
int radon_stats_compact(uint32_t raw_days, uint32_t hour_days);   // 0, если тест не начат

/* Таблицы UV(t) и Kp(t) в формате JSON. Странице нужен ход доверительного интервала ВО ВРЕМЕНИ, то есть UV для каждой
   длительности, а не только для текущей. Отдаём таблицу, а не считаем границы на плате: копия таблицы в JS разошлась
   бы с прошивкой при первой же правке, а так источник один и тот же массив, что участвует в расчёте вердикта. Формат:
   {"normal":[[сут,uv,kp],…],"restricted":[[сут,uv,-1],…]} (у ограниченного режима Kp в методике не задан — отдаём
   -1). Возвращает длину либо -1, если не поместилось. */
int radon_stats_method_tables_json(char *buf, size_t len);

/* полная загрузка архива прибора в историю (radex_archive_job.c). Строки пишутся пачками; radon кладётся и в
   колонку radon, и в radon_avg. Реализация — в конце radon_stats.c. */
#include "hist_merge.h"   /* radon_arch_row_t {ts, radon, radon_avg, temp, hum}, hist_an_t, hist_stat_t */
typedef struct {
    size_t file_bytes;   /* radon.csv */
    size_t fs_total, fs_used;
    time_t test_start;   /* > 0 — идёт замер, в его файл дублируются новые строки */
    size_t test_bytes;   /* размер файла этого замера (0 — файла нет) */
} radon_hist_space_t;
typedef struct {
    hist_an_t an;        /* строк, упорядоченность, наибольшая метка */
    size_t    bytes;     /* размер файла на момент чтения */
    uint32_t  gen;       /* radon_stats_generation() на начало чтения */
} radon_hist_scan_t;
bool radon_stats_hist_space(radon_hist_space_t *out);
/* path == NULL — radon.csv. Метки строк в [lo, hi] -> out (не отсортированы); an — анализ порядка файла. Возврат: число
   меток; -1 — ошибка чтения или отмена; -2 — файл пересобран другим кодом во время чтения (повторить). */
int  radon_stats_hist_scan(const char *path, int64_t lo, int64_t hi, hist_pt_t *out, uint32_t max, bool *truncated,
                           radon_hist_scan_t *sc, bool (*cancel)(void *), void *ctx);
/* Дописать в конец (порядок гарантирует вызывающий: plan == APPEND). gen и *expect (размер файла) — из scan; -2 — файл менялся. */
/* tl — колонки dev_time и tsrc новых строк (NULL — шесть колонок). */
int  radon_stats_hist_append(const char *path, const radon_arch_row_t *rows, uint32_t n, uint32_t gen, size_t *expect,
                             const hist_tail_t *tl);
/* Слияние по времени (rows по возрастанию) в новый файл и замена. Возврат — hist_rc_t. recon != NULL — режим сверки
   файла замера: rows — рабочий массив (сжимается), уже бывшие в файле строки пропускаются, сглаженные дубли убираются. */
int  radon_stats_hist_merge(const char *path, radon_arch_row_t *rows, uint32_t n, uint32_t gen, const hist_recon_t *recon,
                            bool (*cancel)(void *), void *ctx, hist_stat_t *st, const hist_tail_t *tl);
/* На время задания живые точки копятся в очереди (8) и дописываются после hold(false) — история не меняется под слиянием. */
void radon_stats_hold(bool on);
bool radon_stats_hold_try(void);      /* занять очередь, если её никто не держит */
uint32_t radon_stats_hold_lost(void); /* точки очереди, которые не удалось записать (история занята дольше таймаута) */
bool radon_stats_hold_active(void);   /* очередь занята: идёт загрузка архива или сохранение журнала */
/* Записать строки (по возрастанию времени) в историю и в файл идущего замера: в конец, если безопасно, иначе слиянием. Вызывающий
   держит очередь (hold). -1 — отказ или ошибка. */
int  radon_stats_hist_store(radon_arch_row_t *rows, uint32_t n);
bool radon_stats_hold_push(time_t ts, int64_t dev, float radon, float radon_avg, float temp, float hum);

