// место в истории показаний (раздел storage, SPIFFS 2 МБ) — чистые расчёты без ESP-IDF, хост-тест
// test/host/test_radex_archive.c. Байты — «данные SPIFFS» (то, что отдаёт esp_spiffs_info: total/used).
// 
// Почему нужны: прореживание истории (radon_stats.c) пишет временный файл размером в половину истории, пока
// оригинал ещё на месте. Порог 1,8 МБ при разделе 2 МБ этого не допускает (1,8 + 0,9 > 2), поэтому прореживание
// теперь запускается ЗАРАНЕЕ — пока места на временный файл ещё хватает, — а если не хватает совсем, пропускается
// (прежний код тогда молча стирал историю, подменяя её обрезанным временным файлом).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define HIST_THIN_MAX_BYTES  1800000u   // прежний порог прореживания (radon_stats.c)
#define HIST_ROW_BYTES_MAX   58u        // Худший случай НОВОЙ строки (вес 1): время 10 знаков, radon и radon_avg до 1e6 («1000000.00» = 10), T «-60.0», RH
// «100», вес «1», 6 запятых и перевод строки = 45; + «,<dev_time 10 знаков>,<tsrc 1 буква>» = 13
#define HIST_ROW_BYTES_EST   49u        // типичная строка (34,1 байта; rc8 — плюс 13)
#define HIST_THIN_MARGIN     163840u    // прореживаем, когда свободно меньше «половина файла + это»
#define HIST_TMP_MARGIN      65536u     // минимум свободного сверх половины файла, чтобы временный файл поместился
#define HIST_THIN_MIN_FILE   262144u    // историю меньше этого не прореживаем: место занято НЕ ею (файлы замеров), выигрыш ничтожный

static inline size_t hist_avail(size_t total, size_t used)
{
    return total > used ? total - used : 0;
}

// 0 — прореживать не надо; 1 — надо, и место на временный файл есть; -1 — надо, но места нет (пропустить).
// total == 0 (esp_spiffs_info не ответил) — поведение прежнее: только порог по размеру файла.
// Решение зависит и от размера САМОЙ истории: если раздел занят другими файлами (сохранёнными замерами), а история
// мала, прореживание ничего не даёт и лишь стирало бы её вдвое при каждой точке (найдено проверяющим).
static inline int hist_thin_decision(size_t file, size_t total, size_t used)
{
    size_t avail = hist_avail(total, used);
    bool want = file > HIST_THIN_MAX_BYTES ||
                (total > 0 && file >= HIST_THIN_MIN_FILE && avail < file / 2 + HIST_THIN_MARGIN);
    if (!want) return 0;
    if (total > 0 && avail < file / 2 + HIST_TMP_MARGIN) return -1;
    return 1;
}

// Сколько НОВЫХ строк можно дописать (по HIST_ROW_BYTES_MAX каждая), чтобы прореживание после этого не
// потребовалось сразу: после n строк свободно avail - n*R, файл file + n*R, условие avail - n*R >= (file + n*R)/2 + M
// даёт n <= (avail - file/2 - M) / (1,5 * R). mult = 2, если каждая новая строка пишется ещё и в файл идущего
// замера (test_<start>.csv дублирует историю): тогда занято n*R*2 и n <= (avail - reserve) * 2 / ((2*mult + 1) * R).
// 0 — места неизвестно или нет.
static inline uint32_t hist_capacity_rows_m(size_t file, size_t total, size_t used, uint32_t mult)
{
    if (total == 0) return 0;
    size_t avail = hist_avail(total, used);
    size_t reserve = file / 2 + HIST_THIN_MARGIN;
    if (avail <= reserve) return 0;
    uint64_t n = ((uint64_t)(avail - reserve) * 2u) / ((2u * mult + 1u) * HIST_ROW_BYTES_MAX);
    return n > 65536u ? 65536u : (uint32_t)n;
}

static inline uint32_t hist_capacity_rows(size_t file, size_t total, size_t used)
{
    return hist_capacity_rows_m(file, total, used, 1u);
}

// Слияние по времени пишет НОВЫЙ файл рядом со старым (потоком, старый цел до проверки нового): нужно свободно
// не меньше file + n*R + HIST_TMP_MARGIN. n = 0 — только упорядочить уже нарушенный файл.
// Сколько новых строк можно вписать слиянием, когда слияние идёт и по файлу истории (file), и, если есть идущий
// замер (test_file > 0), по его файлу — по очереди: пик 1 = file + n*R + M; после него история выросла на n*R, пик 2 =
// test_file + n*R + M (замер получает те же n строк). -1 — не помещается даже n = 0 (упорядочить нарушенный файл
// нельзя: временный файл не влезет); иначе 0..65536.
static inline int32_t hist_merge_cap_rows(size_t file, size_t test_file, size_t total, size_t used)
{
    if (total == 0) return -1;
    size_t avail = hist_avail(total, used);
    if (avail < file + HIST_TMP_MARGIN) return -1;
    if (test_file > 0 && avail < test_file + HIST_TMP_MARGIN) return -1;
    uint64_t n1 = (uint64_t)(avail - file - HIST_TMP_MARGIN) / HIST_ROW_BYTES_MAX;
    uint64_t n = n1;
    if (test_file > 0) {
        uint64_t n2 = (uint64_t)(avail - test_file - HIST_TMP_MARGIN) / (2u * HIST_ROW_BYTES_MAX);
        if (n2 < n) n = n2;
    }
    return n > 65536u ? 65536 : (int32_t)n;
}

// Ёмкость ДОПИСЫВАНИЯ в историю (plan == APPEND) с учётом файла идущего замера: строки идут и в историю, и в замер; замер
// пишется слиянием в временный файл (test_file + n*R + M свободных ПОСЛЕ дописывания в историю). Считается по обоим файлам до
// записи: иначе история обновлена, а замер нет (проверяющий: история 600 КБ, замер 600 КБ, свободно 800 КБ — ёмкость
// дописывания 3279 строк, а слияние замера помещалось только до 1639).
static inline uint32_t hist_append_cap_rows(size_t file, size_t test_file, size_t total, size_t used)
{
    uint32_t cap = hist_capacity_rows_m(file, total, used, test_file > 0 ? 2u : 1u);
    if (test_file > 0) {
        int32_t mc = hist_merge_cap_rows(0, test_file, total, used);
        uint32_t m2 = mc < 0 ? 0u : (uint32_t)mc;
        if (m2 < cap) cap = m2;
    }
    return cap;
}

// Замена участка архивом: история сливается во временный файл (file + add_h*R + M свободных), затем так же файл
// замера — после истории свободного меньше на add_h*R (убранные строки для запаса не вычитаются).
static inline bool hist_replace_fits(size_t file, uint32_t add_h, size_t test_file, uint32_t add_t, size_t total, size_t used)
{
    if (total == 0) return false;
    size_t avail = hist_avail(total, used);
    size_t add = (size_t)add_h * HIST_ROW_BYTES_MAX;
    if (avail < file + add + HIST_TMP_MARGIN) return false;
    if (test_file == 0 && add_t == 0) return true;
    return avail - add >= test_file + (size_t)add_t * HIST_ROW_BYTES_MAX + HIST_TMP_MARGIN;
}

static inline bool hist_merge_fits(size_t file, uint32_t n, size_t total, size_t used)
{
    if (total == 0) return false;
    return hist_avail(total, used) >= file + (size_t)n * HIST_ROW_BYTES_MAX + HIST_TMP_MARGIN;
}
