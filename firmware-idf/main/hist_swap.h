// (r4): безопасная замена файла истории и восстановление после сбоя — чистая логика без ESP-IDF, хост-тест
// test/host/test_hist_swap.c (файловая система в памяти со сбоями и обрывом питания на каждом шаге).
// 
// Замена файла dst новым файлом tmp: rename(dst -> bak), rename(tmp -> dst), remove(bak). Исходный файл всегда существует
// под каким-то из имён: до второго rename — как bak, после — как dst; если второй rename не удался (даже после повторов),
// исходник возвращается на место. Прежняя схема remove(dst) + rename(tmp, dst) при сбое rename оставляла полный файл
// единственной копией под временным именем, а следующая дозапись создавала НОВЫЙ пустой dst — и восстановление при старте
// удаляло временный файл с полной историей.
// 
// Имена файлов одной «семьи» (dst — radon.csv или test_<старт>.csv):
//   wip — слияние пишется сюда (неполный файл: при восстановлении удаляется всегда);
//   neu — слияние записано полностью, размер проверен, файл «принят» переименованием wip -> neu;
//   bak — исходный dst на время замены;
//   old — файл слияния прежних сборок (r2/r3, имя mrg_*.csv, неизвестно, полный ли): используется, только если dst нет.
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool (*exists)(void *c, const char *p);
    bool (*rename)(void *c, const char *from, const char *to);   // to не существует
    bool (*remove)(void *c, const char *p);                      // true — файла не осталось
    long (*rows)(void *c, const char *p);                        // число строк данных; -1 — файл негоден (нет заголовка)
} hist_ops_t;

typedef struct {
    const char *dst;
    const char *wip;
    const char *neu;
    const char *bak;
    const char *old;
} hist_names_t;

#define HIST_SWAP_RETRIES 3   // повторов rename после первой попытки

// true — dst теперь содержимое tmp, bak убран. false — dst остался прежним или возвращён из bak; если вернуть не удалось,
// dst нет, а полные файлы лежат под именами tmp и bak (hist_recover вернёт их, hist_append_allowed запретит дозапись).
bool hist_swap(const hist_ops_t *o, void *c, const char *dst, const char *tmp, const char *bak);

// Восстановление (при старте и перед дозаписью): wip удаляется; если dst цел (заголовок и хотя бы одна строка; dst только с заголовком цел НЕ считается — любая копия с данными лучше), из neu и dst остаётся файл с
// БОЛЬШИМ числом строк (при равенстве — dst), а bak и old удаляются (устаревший bak не вытесняет цел dst); если dst нет или
// негоден — из neu, bak, old выбирается файл с большим числом строк (при равенстве раньше в списке), он становится dst,
// остальные удаляются. Возврат: 0 — dst есть (или файлов семьи нет вовсе); -1 — dst вернуть не удалось, файлы сохранены.
int hist_recover(const hist_ops_t *o, void *c, const hist_names_t *n);

// Убрать устаревший принятый файл p (neu): remove с повторами; если не вышло — переименовать в wip (его восстановление
// удаляет всегда), чтобы устаревший файл с БОЛЬШИМ числом строк не вытеснил цел dst со свежими строками. true — p больше нет
// под своим именем.
bool hist_discard(const hist_ops_t *o, void *c, const char *p, const char *wip);

// Можно ли дописывать в dst: false, если dst нет, а рядом лежит непринятый файл семьи (neu, bak, old) — создание нового
// пустого dst затёрло бы полную историю при восстановлении.
bool hist_append_allowed(const hist_ops_t *o, void *c, const hist_names_t *n);
