// Перенос относительных меток истории в реальное время выполняется на месте. Чистая логика без ESP-IDF, хост-тест
// test/host/test_hist_rebase.c.
//
// Реализация на месте: строка с относительной меткой пишется так, что её перевод не меняет длины. Метка — ровно 10
// знаков ('-' и 9 цифр, диапазон 2001–2286 гг.), в колонке tsrc — «p<включение>+<секунда работы>»; перевод меняет 10
// знаков метки и букву p на r. Правка на месте требует от SPIFFS лишь нескольких страниц на строку.
//
// Устойчивость к обрыву питания: перевод строки — функция только от её собственной метки tsrc (включение B и секунда
// U) и смещения включения B из таблицы (NVS). Повторный проход даёт тот же результат, недоведённые и «рваные» строки
// (строка на границе двух страниц SPIFFS) доводятся следующим проходом. Строка, для включения которой смещения нет,
// не переводится.
//
// Обработка ошибок SPIFFS: SPIFFS удаляет старую страницу ДО записи индекса — обрыв в этом окне делает файл
// нечитаемым с этой страницы, пока раздел не проверен; отсюда отметка begin/end и hist_rb_recover при старте.
// «Рваная» строка (начало на новой странице, конец на старой) появляется только после такой проверки и доводится
// следующим проходом.
//
// Сохранённые механизмы: обратный вызов SNTP только будит задачу time_sync (main.c); файл не открывается на запись,
// если относительных меток не было (учёт ts_neg_t); буфер чтения HIST_RB_BUF; уступка ядра; пауза после отказа
// записи.
#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hist_merge.h"

#define HIST_RB_BUF 4096   // буфер FILE для чтения: picolibc на ESP по умолчанию 128 Б (BUFSIZ), то есть вызов SPIFFS на 3–4 строки

// Результат переноса: число строк, статус занятости или ошибки чтения (повторить), отказ записи (не повторять часто),
// отсутствие файла истории или раздела (rc7: ожидание синхронизации времени).
#define HIST_RB_BUSY (-1)
#define HIST_RB_FAIL (-2)
#define HIST_RB_NOFILE (-3)
#define TS_RB_RETRY_BUSY_MS (5 * 60 * 1000)
#define TS_RB_HOLD_FAIL_S (6 * 3600)
// Образ на проверке после OTA: перенос откладывается, следующая попытка через заданный интервал.
#define TS_RB_RETRY_OTA_MS (30 * 1000)
// Уступка ядра каждые N строк чтения и после каждой порции правок: предотвращение превышения сторожевого таймера (10
// с) для задач простоя.
#define HIST_RB_YIELD_LINES 128
// правок в одной порции (файл чтения закрыт, правки пишутся, чтение продолжается с запомненного места) и наибольшая
// строка, которую перенос правит (длиннее — не трогается).
#define HIST_RB_BATCH 32
#define HIST_RB_LINE 128
// включений в таблице смещений (NVS radon/rb_offs).
#define HIST_RB_OFFS 8

// После отказа записи (fail_at_s — секунда работы отказа, <0 — отказа не было) следующая попытка не раньше чем через
// TS_RB_HOLD_FAIL_S, даже если SNTP будит задачу каждый час.
static inline bool ts_rb_may_try(int64_t up_s, int64_t fail_at_s)
{
    return fail_at_s < 0 || up_s - fail_at_s >= TS_RB_HOLD_FAIL_S;
}

// Буфер задаётся явно (buf на HIST_RB_BUF байт, живёт до fclose). Вызывать сразу после fopen, до любой операции с файлом:
// в picolibc (libc сборки, CONFIG_LIBC_PICOLIBC) setvbuf после первой операции молча ничего не меняет и возвращает 0;
// порядок «fopen, сразу этот вызов» держит test_src_gate. Возврат: 0 — буфер задан (или buf == NULL), иначе отказ setvbuf.
static inline int hist_rb_buffer(FILE *f, char *buf)
{
    return buf ? setvbuf(f, buf, _IOFBF, HIST_RB_BUF) : 0;
}

// Учёт строк с относительной меткой. seq растёт с каждой записанной такой строкой; done — значение seq, при котором
// последний проход дошёл до конца файла без ошибок. Перенос нужен, пока done != seq. После старта seq = 1, done = 0:
// что лежит в файле с прошлого включения, неизвестно — первый проход обязателен (он же доводит строки, оборванные питанием).
typedef struct {
    uint32_t seq;
    uint32_t done;
} ts_neg_t;

#define TS_NEG_INIT { 1u, 0u }

static inline void ts_neg_produced(ts_neg_t *n)
{
    __atomic_add_fetch(&n->seq, 1u, __ATOMIC_RELAXED);
}

static inline uint32_t ts_neg_snap(const ts_neg_t *n)
{
    return __atomic_load_n(&n->seq, __ATOMIC_RELAXED);
}

static inline bool ts_neg_need(const ts_neg_t *n)
{
    return __atomic_load_n(&n->done, __ATOMIC_RELAXED) != ts_neg_snap(n);
}

// snap — ts_neg_snap() ДО прохода: строка, записанная во время прохода, снова делает перенос нужным.
static inline void ts_neg_done(ts_neg_t *n, uint32_t snap)
{
    __atomic_store_n(&n->done, snap, __ATOMIC_RELAXED);
}

// Смещение включения: реальное время минус секунда работы этого включения (метка строки = off + U).
typedef struct {
    uint32_t boot;
    int64_t  off;
} hist_rb_off_t;

static inline const hist_rb_off_t *hist_rb_off_find(const hist_rb_off_t *t, int n, uint32_t boot)
{
    for (int i = 0; i < n; i++) {
        if (t[i].boot == boot) return &t[i];
    }
    return NULL;
}

// Добавить смещение включения в таблицу на cap записей (n — сколько уже есть). Включение уже есть — таблица не меняется
// (смещение фиксируется один раз за включение); таблица полна — убирается старейшая запись (первая). Возврат — новое n.
static inline int hist_rb_off_put(hist_rb_off_t *t, int n, int cap, uint32_t boot, int64_t off)
{
    if (n < 0) n = 0;
    if (n > cap) n = cap;
    if (hist_rb_off_find(t, n, boot)) return n;
    if (n == cap) {
        memmove(t, t + 1, (size_t)(cap - 1) * sizeof(*t));
        n--;
    }
    t[n].boot = boot;
    t[n].off = off;
    return n + 1;
}

// Классы строки для переноса.
enum {
    HIST_RB_L_NONE = 0,   // не относительная и без метки p/r: не трогать
    HIST_RB_L_OK,         // метка p/r, смещение известно, строка уже верна
    HIST_RB_L_PATCH,      // метка p/r, смещение известно, строку надо исправить (out — правильная строка той же длины)
    HIST_RB_L_ORPHAN,     // метка p (или time < 0 с меткой r), смещения включения нет: время неизвестно, не переводится
    HIST_RB_L_LEGACY      // time < 0 без метки (строки rc6/rc7): включение неизвестно, не переводится.
};

// line — строка файла длиной len с '\n' в конце (len < HIST_RB_LINE). out — буфер не меньше len: при HIST_RB_L_PATCH и
// HIST_RB_L_OK в нём правильная строка — 10 знаков метки = off + U, буква метки tsrc = 'r', остальное байт в байт.
static inline int hist_rb_fix(const char *line, size_t len, const hist_rb_off_t *t, int n, char *out)
{
    if (len < 2 || len >= HIST_RB_LINE || line[len - 1] != '\n') return line[0] == '-' ? HIST_RB_L_LEGACY : HIST_RB_L_NONE;
    size_t e = len - 1;
    if (line[e - 1] == '\r') e--;
    size_t s = e;
    while (s > 0 && line[s - 1] != ',') s--;
    char c = 0;
    uint32_t boot = 0;
    int64_t up = 0;
    if (s == 0 || !hist_tag_rel(line + s, e - s, &c, &boot, &up)) {
        return line[0] == '-' ? HIST_RB_L_LEGACY : HIST_RB_L_NONE;
    }
    const char *comma = memchr(line, ',', len);
    if (!comma || comma - line != 10) return HIST_RB_L_ORPHAN;
    const hist_rb_off_t *o = hist_rb_off_find(t, n, boot);
    if (!o) return (c == 'p' || line[0] == '-') ? HIST_RB_L_ORPHAN : HIST_RB_L_NONE;
    int64_t ts = o->off + up;
    if (ts < 1000000000LL || ts > 9999999999LL) return HIST_RB_L_ORPHAN;
    char d[24];
    snprintf(d, sizeof(d), "%010lld", (long long)ts);
    memcpy(out, line, len);
    memcpy(out, d, 10);
    out[s] = 'r';
    return memcmp(out, line, len) == 0 ? HIST_RB_L_OK : HIST_RB_L_PATCH;
}

// Правка: строка длиной len на смещении off файла заменяется text той же длины.
typedef struct {
    uint32_t off;
    uint16_t len;
    char     text[HIST_RB_LINE];
} hist_rb_patch_t;

// Позиция правки считается по прочитанным байтам, а не по strlen: байт NUL внутри строки (сбой флеша) сдвигал правки.
// getc в picolibc захватывает мьютекс на каждый байт (5101 мс против 1214 мс при fgets). Буфер заполнен ненулевым
// байтом: fgets пишет k байт и NUL в b[k], последний NUL в буфере — конец прочитанного, даже если внутри строки есть
// NUL.
static inline size_t hist_rb_getline(FILE *f, char *b, size_t cap)
{
    memset(b, '\n', cap);
    if (cap < 2 || !fgets(b, (int)cap, f)) return 0;
    size_t n = cap - 1;
    while (n > 0 && b[n] != 0) n--;
    return n;
}
// Перед записью правки на её месте в файле должна лежать строка, совпадающая с p->text; иначе смещение разошлось с
// файлом — правка не пишется. disk — len байт с диска по смещению p->off.
static inline bool hist_rb_verify(const char *disk, size_t len, const hist_rb_patch_t *p,
                                  const hist_rb_off_t *t, int n)
{
    if (len != p->len || len >= HIST_RB_LINE || memchr(disk, 0, len) != NULL)
        return false;
    char want[HIST_RB_LINE];
    int r = hist_rb_fix(disk, len, t, n, want);
    return (r == HIST_RB_L_PATCH || r == HIST_RB_L_OK) && memcmp(want, p->text, len) == 0;
}

// 1 — записи включения нет, 0 — есть с тем же смещением,
// -1 — номер совпал с прошлым включением (другое смещение): строки двух включений не различить, перенос не идёт.
static inline int hist_rb_off_state(const hist_rb_off_t *t, int n, uint32_t boot, int64_t off)
{
    const hist_rb_off_t *o = hist_rb_off_find(t, n, boot);
    if (!o) return 1;
    return o->off == off ? 0 : -1;
}

typedef struct {
    FILE *(*open_in)(void *ctx);                                // файл истории на чтение
    bool (*patch)(void *ctx, const hist_rb_patch_t *p, int n);  // записать n правок на их места; false — ошибка записи
    void (*yield)(void *ctx);                                   // уступить ядро (на плате vTaskDelay(1)); NULL — не уступать
    // до первой правки прохода — отметка «правка идёт». 1 — отметку поставил этот вызов,
    // 0 — она уже стояла (не своя: ошибка чтения, прерванный проход), <0 — не записана, правок нет; NULL — нет
    int (*begin)(void *ctx);
    void (*end)(void *ctx);     // проход с правками дошёл до конца без ошибок — снять СВОЮ отметку; NULL — нет
} hist_rb_io_t;

typedef struct {
    long patched;   // строк исправлено
    long ok;        // строк с меткой p/r, уже верных
    long orphan;    // HIST_RB_L_ORPHAN
    long legacy;    // HIST_RB_L_LEGACY
    long lines;     // строк прочитано (с заголовком)
    long sent;      // строк отдано в запись, и в отказавшей порции — файл мог измениться
} hist_rb_stat_t;

// Перенос. t/nt — таблица смещений включений; batch — HIST_RB_BATCH правок (рабочий буфер вызывающего). Возврат: >0 —
// исправлено строк; 0 — исправлять нечего (запись не открывалась); HIST_RB_NOFILE — файл истории не открылся;
// HIST_RB_BUSY — ошибка чтения (или файл пропал между порциями); HIST_RB_FAIL — ошибка записи правки. Учёт закрывается
// только после прохода до конца файла без ошибок; строки ORPHAN и LEGACY его открытым не держат.
// перед первой правкой — io->begin (отметка переживает обрыв питания, при старте — hist_rb_recover), после прохода
// без ошибок — io->end; при отказе отметка остаётся.
static inline long hist_rb_run(const hist_rb_io_t *io, void *ctx, ts_neg_t *neg, const hist_rb_off_t *t, int nt,
                               hist_rb_patch_t *batch, hist_rb_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    if (!ts_neg_need(neg)) return 0;
    uint32_t snap = ts_neg_snap(neg);
    long pos = 0;
    bool cont = false;
    bool begun = false;
    bool own = false;     // отметку поставил этот проход
    for (;;) {
        FILE *in = io->open_in(ctx);
        if (!in) return pos == 0 ? HIST_RB_NOFILE : HIST_RB_BUSY;
        if (pos > 0 && fseek(in, pos, SEEK_SET) != 0) {
            fclose(in);
            if (io->begin) (void)io->begin(ctx);   // ошибка чтения — отметка, при старте проверка раздела
            return HIST_RB_BUSY;
        }
        char line[HIST_RB_LINE];
        int nb = 0;
        size_t len;
        while (nb < HIST_RB_BATCH && (len = hist_rb_getline(in, line, sizeof(line))) > 0) {
            long at = pos;
            pos += (long)len;
            if (++st->lines % HIST_RB_YIELD_LINES == 0 && io->yield) io->yield(ctx);
            bool whole = len > 0 && line[len - 1] == '\n';
            bool clean = strlen(line) == len;   // Строка с NUL внутри не обрабатывается.
            bool skip = cont || at == 0 || !whole || !clean;
            cont = !whole;
            if (skip) continue;
            int r = hist_rb_fix(line, len, t, nt, batch[nb].text);
            if (r == HIST_RB_L_PATCH) {
                batch[nb].off = (uint32_t)at;
                batch[nb].len = (uint16_t)len;
                nb++;
            } else if (r == HIST_RB_L_OK) {
                st->ok++;
            } else if (r == HIST_RB_L_ORPHAN) {
                st->orphan++;
            } else if (r == HIST_RB_L_LEGACY) {
                st->legacy++;
            }
        }
        bool rd_err = ferror(in) != 0;
        fclose(in);
        if (rd_err) {
            if (io->begin) (void)io->begin(ctx);   // Ошибка чтения и состояние до первой правки — отметка.
            return HIST_RB_BUSY;
        }
        if (nb > 0) {
            if (!begun && io->begin) {
                int b = io->begin(ctx);
                if (b < 0) return HIST_RB_FAIL;   // Без отметки правки не выполняются.
                own = b > 0;                      // : отметку поставил этот проход — ему её и снимать
            }
            begun = true;
            st->sent += nb;   // (3.1): до записи — порция, отказавшая посреди, тоже могла изменить файл
            if (!io->patch(ctx, batch, nb)) return HIST_RB_FAIL;
            st->patched += nb;
            if (io->yield) io->yield(ctx);
        }
        if (nb < HIST_RB_BATCH) break;
    }
    ts_neg_done(neg, snap);
    if (begun && own && io->end) io->end(ctx);   // Успешный проход снимает только свою отметку.
    return st->patched;
}

// SPIFFS IDF v6.1 (spiffs_object_modify) помечает старую страницу данных удалённой ДО записи индекса; обрыв в этом
// окне оставляет индекс на удалённую страницу. Отметка «правка идёт» (begin/end) переживает обрыв; при старте с
// отметкой — проверка раздела.
// Проверка раздела при стоящей отметке — ВСЕГДА, а не только при ошибке чтения. Обрыв после шага d (LU старой
// страницы «удалена», заголовок цел) чтением не виден, а сборка мусора ищет живые страницы по LU (spiffs_gc.c:423,
// :436) — такую страницу не переносит и стирает вместе с блоком. Чтение до и после проверки — для итога в журнале (до
// проверки читался, после файла нет — окно g).
// Обрыв во время проверки раздела, удалившей файл, — на следующем старте файла нет ни до, ни после проверки. Чтобы
// этот исход не выглядел как «файла не было», перед проверкой отметка поднимается до уровня 2 («файл был»).
typedef struct {
    int  (*dirty)(void *ctx);    // отметка: 0 — нет, 1 — стоит, 2 — стоит и файл был до начатой при старте проверки
    int  (*verify)(void *ctx);   // файл истории целиком: 1 — прочитан, 0 — ошибка чтения, -1 — файла нет, -2 — не проверить
    bool (*fsck)(void *ctx);     // проверка и починка раздела
    void (*clear)(void *ctx);    // снять отметку
    void (*seen)(void *ctx);     // : до проверки раздела файл был — отметка 2; NULL — нет
} hist_rb_rec_io_t;

enum {
    HIST_RB_REC_NOMARK = -4,    // Уровень отметки не прочитан из NVS — ни проверки, ни снятия.
    HIST_RB_REC_UNCHECKED = -3, // Файл не читается (open не ENOENT, нет памяти) — отметка сохраняется
    HIST_RB_REC_LOST = -2,      // после проверки раздела файла нет, а до неё (в этом или прошлом старте) был или не читался
    HIST_RB_REC_BAD = -1,       // и после проверки раздела чтение с ошибкой
    HIST_RB_REC_CLEAN = 0,      // отметки нет — файл не читался, проверки нет
    HIST_RB_REC_READ_OK = 1,    // отметка была, файл читается до и после проверки раздела
    HIST_RB_REC_FIXED = 2,      // до проверки раздела ошибка чтения, после — читается
    HIST_RB_REC_NOFILE = 3      // (П-3): отметка была, файла нет ни до, ни после проверки, и прошлый старт его не видел
};

// Уровень отметки по ответу NVS. rc: HIST_RB_NVS_OK — прочитано значение v, HIST_RB_NVS_NONE — нет ключа или раздела
// NVS (ESP_ERR_NVS_NOT_FOUND), HIST_RB_NVS_ERR — любая другая ошибка. Возврат: уровень v, 0 — отметки нет, -1 — не
// прочитать (не «нет»: такой уровень не даёт права ни ставить свою отметку, ни снимать).
enum { HIST_RB_NVS_OK = 0, HIST_RB_NVS_NONE = 1, HIST_RB_NVS_ERR = 2 };

static inline int hist_rb_level(int rc, uint8_t v)
{
    if (rc == HIST_RB_NVS_OK) return (int)v;
    if (rc == HIST_RB_NVS_NONE) return 0;
    return -1;
}

// Поставить отметку «правка идёт», не понижая уровень. level — прочитанный уровень (hist_rb_level), put — запись
// уровня в NVS. Возврат: 1 — отметку поставил этот вызов (снимет тот, кто поставил); 0 — отметка уже стояла или
// уровень не прочитан и записан 2 (не своя — снимает только проверка при старте); -1 — не записана. Уровень 2 при
// непрочитанном не понижает ни 1, ни 2; вызывают только читавшие файл, значит «файл был» верно.
static inline int hist_rb_mark_up(int level, bool (*put)(void *ctx, uint8_t v), void *ctx)
{
    if (level > 0) return 0;
    if (level == 0) return put(ctx, 1) ? 1 : -1;
    return put(ctx, 2) ? 0 : -1;
}

// Старт, файл истории не открылся на чтение. err — errno сразу после fopen, rb_rec — исход hist_rb_recover, copies —
// рядом копии слияния (восстановление не удалось или семья файлов не пуста). Создать пустой файл (fopen "w", O_TRUNC)
// можно только если файла нет (ENOENT): при любой другой ошибке файл есть, и создание обрезало бы его.
enum { HIST_START_CREATE = 0, HIST_START_KEEP_ERR = 1, HIST_START_KEEP_UNCHECKED = 2, HIST_START_KEEP_COPIES = 3 };

static inline int hist_start_missing(int err, int rb_rec, bool copies)
{
    if (err != ENOENT) return HIST_START_KEEP_ERR;
    if (rb_rec == HIST_RB_REC_UNCHECKED) return HIST_START_KEEP_UNCHECKED;
    if (copies) return HIST_START_KEEP_COPIES;
    return HIST_START_CREATE;
}
static inline int hist_rb_recover(const hist_rb_rec_io_t *io, void *ctx)
{
    int d = io->dirty(ctx);
    if (d < 0) return HIST_RB_REC_NOMARK;   // (П-2): уровень не прочитан — отметку не трогать, следующий старт прочитает снова
    if (d == 0) return HIST_RB_REC_CLEAN;
    int v0 = io->verify(ctx);
    if (v0 != -1 && d < 2 && io->seen) io->seen(ctx);   // : до проверки — «файл был», переживает обрыв проверки
    (void)io->fsck(ctx);   // Всегда при отметке
    int v1 = io->verify(ctx);
    if (v1 == -2) return HIST_RB_REC_UNCHECKED;
    int res;
    if (v1 > 0) res = v0 > 0 ? HIST_RB_REC_READ_OK : HIST_RB_REC_FIXED;
    else if (v1 == 0) res = HIST_RB_REC_BAD;
    else res = (v0 == -1 && d < 2) ? HIST_RB_REC_NOFILE : HIST_RB_REC_LOST;   // (П-3)
    io->clear(ctx);
    return res;
}
