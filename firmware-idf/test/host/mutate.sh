#!/bin/sh
# Мутационная проверка хост-тестов слияния истории и загрузки архива.
# Запуск из каталога firmware-idf в образе с gcc:
#   docker run --rm --entrypoint bash -v "<путь>/firmware-idf:/p" -w /p espressif/idf:v6.1 test/host/mutate.sh
# Для каждой модификации исходника (sed в КОПИИ дерева) проверяется: код компилируется, модификация применилась, и
# становятся красными ровно перечисленные проверки теста — количество FAIL-строк соответствует ожидаемому, все
# содержат нужную метку.
# Исправный код в этом скрипте не запускается (его выполняет test/host/run.ps1): успешный тест не считается валидным,
# пока не доказано, что он падает на соответствующей мутации.
set -u
SRC=$(pwd)
W="-std=c99 -Wall -Wextra -Imain"   # без -Werror: порча оставляет неиспользуемые функции и параметры
total=0
bad=0
# -opt2: для тестов, затрагивающих боевые проверки, количество красных зависит от боевых входов —
# считается здесь по тем же условиям, что в самих тестах. RADEX_EXPORT (export.csv платы): test_hist_out добавляет 4 боевые
# проверки графика «побайтно как rc12». Резервные копии ($RADEX_BACKUPS, иначе /backups, оба файла r4): test_hist_replace
# добавляет 2 боевые проверки «вне границ / в границах».
EX=0; [ -n "${RADEX_EXPORT:-}" ] && [ -r "$RADEX_EXPORT" ] && EX=1
BKD=${RADEX_BACKUPS:-/backups}
BK=0; [ -r "$BKD/radex_history_before_r4_20260919.csv" ] && [ -r "$BKD/radex_test1789577734_before_r4_20260919.json" ] && BK=1
echo "боевые входы: export.csv $EX, резервные копии $BK"

# имя | файл | sed-программа | цель (tar/thr/tsw/tlm/trp — набор тестов, thm = test_hist_merge) | метка в тексте FAIL | ожидаемое число FAIL
run_one() {
    name=$1; file=$2; expr=$3; target=$4; marker=$5; expect=$6
    total=$((total + 1))
    rm -rf /tmp/mut
    mkdir -p /tmp/mut
    cp -r "$SRC/main" "$SRC/test" /tmp/mut/
    cd /tmp/mut || exit 99
    sed -e "$expr" "$file" > /tmp/mut_new
    if cmp -s /tmp/mut_new "$file"; then
        echo "НЕ ПРИМЕНИЛАСЬ: $name"
        bad=$((bad + 1))
        cd "$SRC" || exit 99
        return
    fi
    cp /tmp/mut_new "$file"
    case $target in
        tar) srcs="test/host/test_radex_archive.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c" ;;
        thr) srcs="test/host/test_hist_reconcile.c main/hist_merge.c" ;;
        tsw) srcs="test/host/test_hist_swap.c main/hist_swap.c" ;;
        tlm) srcs="test/host/test_live_match.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c" ;;
        trp) srcs="test/host/test_hist_replace.c main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c" ;;
        thb) srcs="test/host/test_radex_hdr_b3.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c" ;;
        thw) srcs="test/host/test_hist_wr.c" ;;
        tha) srcs="test/host/test_hist_agg.c" ;;
        tcc) srcs="test/host/test_cnt_cache.c" ;;
        tot) srcs="test/host/test_ota_check.c" ;;
        trb) srcs="test/host/test_hist_rebase.c main/hist_merge.c" ;;
        tsp) srcs="test/host/test_hist_spiffs.c main/hist_merge.c" ;;
        trw) srcs="test/host/test_hist_row.c main/hist_merge.c" ;;
        tsg) srcs="test/host/test_src_gate.c" ;;
        tho) srcs="test/host/test_hist_out.c" ;;
        # тела обработчиков вырезаются из ИСПОРЧЕННОЙ копии (ws_extract.sh); не вырезались — «не компилируется»
        two) sh test/host/ws_extract.sh . /tmp/mut_wsx > /dev/null || rm -f /tmp/mut_wsx/ws_ext.inc
             srcs="test/host/test_ws_out.c main/hist_merge.c -I/tmp/mut_wsx -Wl,--wrap=fopen -Wl,--wrap=fclose" ;;
        *)   srcs="test/host/test_hist_merge.c main/hist_merge.c" ;;
    esac
    # shellcheck disable=SC2086
    if ! gcc $W -o /tmp/mut_bin $srcs -lm 2> /tmp/mut_err; then
        echo "НЕ КОМПИЛИРУЕТСЯ: $name"
        head -3 /tmp/mut_err
        bad=$((bad + 1))
        cd "$SRC" || exit 99
        return
    fi
    out=$(/tmp/mut_bin 2>&1)
    n=$(printf '%s\n' "$out" | grep -c '^FAIL:')
    hit=$(printf '%s\n' "$out" | grep '^FAIL:' | grep -c -F "$marker")
    if [ "$n" = "$expect" ] && [ "$hit" = "$expect" ]; then
        echo "КРАСНЫЙ как ожидалось ($n): $name"
    else
        echo "НЕ ТО: $name: красных $n, с меткой «$marker» $hit, ожидалось $expect"
        printf '%s\n' "$out" | grep '^FAIL:' | head -5
        bad=$((bad + 1))
    fi
    cd "$SRC" || exit 99
}

run_one "слияние убрано: новые строки всегда дописываются в конец" main/radex_archive.c \
    's/return RADEX_ARCH_PLAN_MERGE;/return RADEX_ARCH_PLAN_APPEND;/' tar "план:" 2
run_one "нарушенный файл считается упорядоченным (дописывание вместо починки)" main/radex_archive.c \
    's/if (!an->sorted || first_new_ts < an->max_ts)/if (first_new_ts < an->max_ts)/' tar "план: файл нарушен" 1
run_one "в историю уходит скользящее среднее вместо сырой ОА (return avg)" main/radex_archive.c \
    's/p->oa = recs\[i\].oa;/p->oa = recs[i].avg;/' tar "значения:" 2
run_one "плохие значения (NaN, inf, отрицательные) не отсеиваются" main/radex_archive.c \
    's/if (!isfinite(pts\[i\].oa)/if (0 \&\& !isfinite(pts[i].oa)/' tar "плохие значения" 1
run_one "?max=0 принимается" main/radex_archive.c \
    's/if (v == 0) return false;//' tar "" 2
run_one "сортировка индекса строк убрана (нарушенный файл не чинится)" main/hist_merge.c \
    's/qsort(idx, n, sizeof(\*idx), cmp_line);//' thm "" 3
run_one "размер нового файла не проверяется перед заменой" main/hist_merge.c \
    's/if (!fs->finish(ctx, em.bytes)) {/if (0) {/' thm "сбой:" 3
run_one "ошибка записи временного файла игнорируется" main/hist_merge.c \
    's/if (!ok) e->err = true;//' thm "ошибка записи посреди слияния" 1
run_one "при равных метках новая строка идёт раньше старой" main/hist_merge.c \
    's/idx\[i\].key <= nw\[j\].ts/idx[i].key < nw[j].ts/' thm "при равных метках" 1
run_one "оборванный хвост не отсекается" main/hist_merge.c \
    "s/if (n == 0 || buf\[n - 1\] == '\\\\n') return n;/return n;/" thm "хвост:" 3
run_one "прореживание не смотрит на размер самой истории" main/hist_space.h \
    's/file >= HIST_THIN_MIN_FILE && //' thm "прореживание:" 2
run_one "ёмкость не учитывает дублирование в файл замера" main/hist_space.h \
    's/(2u \* mult + 1u)/(2u + 1u)/' thm "" 3
run_one "ёмкость слияния не учитывает файл замера" main/hist_space.h \
    's/(2u \* HIST_ROW_BYTES_MAX)/(1u * HIST_ROW_BYTES_MAX)/' thm "" 2

# r3: сверка файла замера (hist_merge_commit_ex)
run_one "сверка с собственным содержимым файла выключена (новая строка никогда не дубль)" main/hist_merge.c \
    's/dup = true;/dup = false;/' thr "" 3
run_one "сглаженные пары не убираются" main/hist_merge.c \
    's/if (raw_mate) drop_line(&idx\[i\], st);/if (0 \&\& raw_mate) drop_line(\&idx[i], st);/' thr "" 3
run_one "окно пары 30 с расширено до окна 180 с (законные соседи задеваются)" main/hist_merge.c \
    's/> rc->pair_s) break;/> rc->window_s) break;/' thr "" 1
run_one "признак сглаженной строки никогда не ставится" main/hist_merge.c \
    's/return memcmp(p + a0, p + b0, a1 - a0) == 0;/return false;/' thr "" 7
run_one "убранные строки всё равно пишутся в новый файл" main/hist_merge.c \
    's/if (take_old && (idx\[i\].fl & HIST_FL_DROP)) {/if (0) {/' thr "" 7
run_one "файл без изменений всё равно переписывается" main/hist_merge.c \
    's/if (nothing) {/if (0) {/' thr "" 1
run_one "уже бывшие в истории записи помечаются 1 (не годятся для файла замера)" main/radex_archive.c \
    's/pts\[i\].skip = 2;/pts[i].skip = 1;/' tar "уже бывшие в истории" 1

# r4: безопасная замена и восстановление (hist_swap.c)
run_one "восстановление: «dst есть — удалить neu» вместо выбора более полного файла (случай проверяющего)" main/hist_swap.c \
    's/if (best != 0) {/if (0) {/' tsw "" 10
run_one "замена без возврата исходника при отказе второго rename" main/hist_swap.c \
    's/if (o->exists(c, bak)) ren(o, c, bak, dst);//' tsw "" 2
run_one "замена без bak: remove(dst) до rename (прежняя схема)" main/hist_swap.c \
    's/if (!ren(o, c, dst, bak)) return false;/o->remove(c, dst);/' tsw "" 7
run_one "дозапись разрешена при непринятом файле слияния" main/hist_swap.c \
    's/if (n->neu \&\& o->exists(c, n->neu)) return false;//' tsw "" 1
run_one "неполный wip не удаляется при восстановлении" main/hist_swap.c \
    's/if (n->wip \&\& o->exists(c, n->wip)) o->remove(c, n->wip);//' tsw "" 2
run_one "повторов rename нет (HIST_SWAP_RETRIES = 0)" main/hist_swap.h \
    's/#define HIST_SWAP_RETRIES 3/#define HIST_SWAP_RETRIES 0/' tsw "" 1
# r4: сопоставление записей архива с живыми точками по значению и фазе (radex_archive.c, hist_merge.c)
run_one "правило по значению выключено: запись сопоставляется только по окну ±180 с" main/radex_archive.c \
    's/if (!dup \&\& used \&\& lag_s > window_s) {/if (0) {/' tlm "" 7
run_one "занятая живая строка достаётся второй записи (нет однозначности)" main/radex_archive.c \
    's/if (used\[k\] || !val_close(existing\[k\].v, pts\[i\].oa)) continue;/if (!val_close(existing[k].v, pts[i].oa)) continue;/' tlm "" 1
run_one "строка соседнего цикла в окне ±180 с считается парой (нет отсева по значению соседа)" main/radex_archive.c \
    's/if (!mine \&\& (val_close(ev, pv) || val_close(ev, nv))) continue;//' tlm "" 2
run_one "допуск на округление ОА равен нулю" main/radex_archive.h \
    's/#define RADEX_ARCH_VAL_TOL         0.006f/#define RADEX_ARCH_VAL_TOL         0.0f/' tlm "" 1
run_one "предел ОА снят (3e38 проходит как значение)" main/radex_archive.h \
    's/#define RADEX_ARCH_OA_MAX          1.0e6f/#define RADEX_ARCH_OA_MAX          1.0e38f/' tlm "" 4
run_one "журнал: в radon кладётся oa (сглаженное), а не сырая" main/radex_archive.c \
    's/out->radon = (isfinite(raw) \&\& raw >= 0.0f \&\& raw <= RADEX_ARCH_OA_MAX) ? raw : oa;/out->radon = oa;/' tlm "" 1
run_one "файл замера: правило по значению выключено" main/hist_merge.c \
    's/if (!dup \&\& rc->lag_s > rc->window_s) {/if (0) {/' tlm "" 4
run_one "ёмкость дописывания не учитывает слияние файла замера" main/hist_space.h \
    's/if (m2 < cap) cap = m2;//' thm "ёмкость дописывания учитывает" 1

# режим замены участка архивом (hist_merge.c replace_plan, radex_archive.c replace_check)
run_one "замена: строки правее последней записи архива (хвост в пределах lag) не убираются" main/hist_merge.c \
    's/if (o->key > hi \&\& o->key <= tail_hi) drop_line(o, st);//' trp "" $((2 + 2 * BK))
run_one "замена: убираются и строки вне границ архива (слева от первой записи)" main/hist_merge.c \
    's/if (o->key >= lo \&\& o->key <= hi) {/if (o->key <= hi) {/' trp "" $((2 + 2 * BK))
run_one "замена: в границах ничего не убирается" main/hist_merge.c \
    's/if (o->key >= lo \&\& o->key <= hi) {/if (0) {/' trp "" $((4 + 2 * BK))
run_one "замена: точно такая же строка не узнаётся (всё убирается и пишется заново)" main/hist_merge.c \
    's/if (k > 1 \&\& k < (int)sizeof(b)) {/if (0) {/' trp "" $((5 + 2 * BK))
run_one "замена: отказ при разорванной цепочке убран" main/radex_archive.c \
    's/if (!info->chain_ok) return RADEX_ARCH_ERR_CHAIN;//' trp "" 1
run_one "замена: отказ при неполном чтении убран" main/radex_archive.c \
    's/if (info->total != expect_total || info->read != info->total || n != info->read) return RADEX_ARCH_ERR_PARTIAL;//' trp "" 1
run_one "замена: отказ при дыре внутри границ убран" main/radex_archive.c \
    's/if (pts\[i\].skip == 3) return RADEX_ARCH_ERR_HOLE;//' trp "" 2
run_one "замена: total из первого заголовка не сверяется (264 из 408 после перезаписи total проходит)" main/radex_archive.c     's/info->total != expect_total || info->read != info->total/info->read != info->total/' tar "PARTIAL" 2
run_one "замена: прочитано меньше заявленного не отклоняется (read != total не проверяется)" main/radex_archive.c     's/ || info->read != info->total || n != info->read) return RADEX_ARCH_ERR_PARTIAL;/ || n != info->read) return RADEX_ARCH_ERR_PARTIAL;/' tar "PARTIAL" 1
run_one "замена: подсчёт без записи (dry) — новые строки не считаются" main/hist_merge.c \
    's/st->new_rows = nn;//' trp "" 3
run_one "слияние: оборванный хвост файла не отделяется (pos < len вместо elen)" main/hist_merge.c \
    's/while (pos < elen) {/while (pos < len) {/' thm "" 2
run_one "восстановление: остаточный bak с большим числом строк вытесняет годный файл" main/hist_swap.c \
    's/if (r\[0\] > 0) {/if (0) {/' tsw "" 2
run_one "сверка файла замера: занятая строка не помечается (нет общего порядка с пометкой)" main/hist_merge.c \
    's/if (mine) o->fl |= HIST_FL_USED;//' tlm "" 1
run_one "живой повтор: окно вдвое шире (законный следующий цикл гасится)" main/hist_merge.h \
    's/#define HIST_LIVE_DUP_S 590/#define HIST_LIVE_DUP_S 1190/' tlm "" 1
run_one "ёмкость: размер строки 54 вместо 58 (rc8)" main/hist_space.h \
    's/HIST_ROW_BYTES_MAX   58u/HIST_ROW_BYTES_MAX   54u/' thm "" 2

# (проход G): dst только с заголовком, устаревший neu, строгий разбор запроса
run_one "восстановление: dst только с заголовком (0 строк) считается целым — bak и файл прежней схемы удаляются" main/hist_swap.c     's/if (r\[0\] > 0) {/if (r[0] >= 0) {/' tsw "" 2
run_one "восстановление: файл прежней схемы удаляется и при dst с 0 строк" main/hist_swap.c     's/} else if (r\[0\] < 0 \&\& r\[3\] != -2 \&\& dst_ex) {/} else if (r[3] != -2 \&\& dst_ex) {/' tsw "" 1
run_one "устаревший neu: без переименования в wip при отказе remove" main/hist_swap.c     's/return wip != NULL \&\& ren(o, c, p, wip);/return false;/' tsw "" 2
run_one "запрос: dry без mode=replace принимается" main/radex_archive.c     's/ || (has_dry \&\& !has_mode)//' tar "запрос:" 1
run_one "запрос: max вместе с mode принимается" main/radex_archive.c     's/(has_max \&\& has_mode) || //' tar "запрос:" 1
run_one "запрос: mode сравнивается по префиксу (replaceXXXX проходит)" main/radex_archive.c     's/strcmp(v, "replace") == 0) {/strncmp(v, "replace", 7) == 0) {/' tar "запрос:" 1
run_one "запрос: повтор mode принимается" main/radex_archive.c     's/\&\& !has_mode \&\& strcmp/\&\& strcmp/' tar "запрос:" 1
run_one "запрос: неизвестный параметр игнорируется" main/radex_archive.c     's/^            return is_max ? RADEX_ARCH_Q_BAD_MAX : RADEX_ARCH_Q_BAD_MODE;/            (void)0;/' tar "запрос:" 4

# (issue #2): индекс сессии в заголовке 0x0C0D — один байт
run_one "заголовок: индекс сессии снова u16 (байт @3 = 0x03 даёт 768/771)" main/radex_ekosf.c     's/out->cur_session = d\[2\];/out->cur_session = rd16(d + 2);/' thb "" 5
run_one "заголовок: ссылка prev_session снова u16 (старший байт не отбрасывается)" main/radex_ekosf.c     's/? 0xFFFF : d\[off + 16\];/? 0xFFFF : rd16(d + off + 16);/' thb "синтетика" 1
# дозапись истории с восстановлением (hist_wr.h)
# очередь и обслуживание раздела в своей задаче; первые две порчи — класс дефекта rc1 (мера под мьютексом истории)
run_one "запись: сборка мусора под мьютексом истории (как в rc1)" main/hist_wr.h     's/bool freed = o->gc(ctx);/o->lock(ctx); bool freed = o->gc(ctx); o->unlock(ctx);/' thw "дисциплина замков" 7
run_one "запись: проверка раздела под мьютексом истории (как в rc1)" main/hist_wr.h     's/(void)o->check(ctx);/o->lock(ctx); (void)o->check(ctx); o->unlock(ctx);/' thw "дисциплина замков" 4
run_one "запись: повтора после сборки мусора нет" main/hist_wr.h     's/#define HIST_WR_GC_TRIES 3/#define HIST_WR_GC_TRIES 0/' thw "" 16
run_one "запись: проверка раздела каждый раз, а не один раз за запуск" main/hist_wr.h     's/ \&\& !st->check_done) {/) {/' thw "ничто не помогает" 1
run_one "запись: переполнение очереди не считается потерей" main/hist_wr.h     's/else hist_wr_lose(st, it);/else (void)0;/' thw "" 3
run_one "запись: остаток очереди после обслуживания не считается потерей" main/hist_wr.h     's/for (uint32_t i = 0; i < st->qn; i++) hist_wr_lose(st, \&st->q\[i\]);//' thw "" 4
run_one "запись: флаг обслуживания не снимается" main/hist_wr.h     '/^static inline void hist_wr_maint/,/^}/s/st->maint = false;/st->maint = true;/' thw "" 9
run_one "запись: флаг обслуживания не ставится" main/hist_wr.h     '/^static inline void hist_wr_maint/,/^}/s/st->maint = true;/st->maint = false;/' thw "" 3
# однопроходный агрегат /api/stats (hist_agg.h)
run_one "агрегат: отметка конца замера не отсекает строки" main/hist_agg.h     's/if (x->to != 0 \&\& ts > x->to) continue;//' tha "" 3
run_one "агрегат: вес строки игнорируется" main/hist_agg.h     's/x->points += w;/x->points += 1;/' tha "" 22
run_one "агрегат: левая граница окна строгая" main/hist_agg.h     's/ts < x->from) continue;/ts <= x->from) continue;/' tha "" 7
run_one "агрегат: негодные метки считаются" main/hist_agg.h     's/if (!radex_time_valid((time_t)ts)) return;//' tha "" 8
run_one "агрегат: эффективное начало — последняя метка, а не первая" main/hist_agg.h     's/if (a->first_ts == 0) a->first_ts = ts;/a->first_ts = ts;/' tha "начало" 2
run_one "агрегат: кэш годен и на предельном возрасте" main/hist_agg.h     's/k->at - c->at < HIST_AGG_MAX_AGE_S/k->at - c->at <= HIST_AGG_MAX_AGE_S/' tha "кэш" 1
run_one "агрегат: кэш не смотрит на размер файла" main/hist_agg.h     's/ \&\& c->size == k->size//' tha "кэш" 1
# issue #3: числа идущего замера в списке /api/tests (hist_agg.h, radon_stats.c)
run_one "список: идущий замер считается по файлу-снимку (как до исправления)" main/hist_agg.h     's/    if (active \&\& a) {/    if (0) {/' tha "идущий замер" 6
run_one "список: длительность идущего — по файлу" main/hist_agg.h     's/\*span = x->points > 0 ? (uint32_t)(x->max_ts - x->min_ts) : 0;/*span = file->points > 0 ? (uint32_t)(file->last_ts - file->first_ts) : 0;/' tha "идущий замер" 4
run_one "список: архивный замер берёт агрегат истории" main/hist_agg.h     's/    if (active \&\& a) {/    if (a) {/' tha "архивный замер" 2
run_one "список: вес строки файла игнорируется" main/hist_agg.h     's/    c->points += w;/    c->points += 1;/' tha "весом" 1
run_one "список прошивка: идущий замер без агрегата (числа файла)" main/radon_stats.c     's/hist_agg_test_counts(ag, is_active,/hist_agg_test_counts(NULL, is_active,/' tsg "issue #3" 1

# кэш подсчёта по файлам замеров (test_cnt_cache.h)
run_one "кэш замеров: start не сравнивается" main/test_cnt_cache.h     's/key\.start == k->start \&\&/key.start >= 0 \&\&/' tcc "" 1
run_one "кэш замеров: size не сравнивается" main/test_cnt_cache.h     's/key\.size  == k->size \&\&/key.size >= 0 \&\&/' tcc "" 2
run_one "кэш замеров: mtime не сравнивается" main/test_cnt_cache.h     's/key\.mtime == k->mtime \&\&/key.size >= 0 \&\&/' tcc "" 1
run_one "кэш замеров: поколение не сравнивается" main/test_cnt_cache.h     's/key\.gen   == k->gen) {/key.size >= 0) {/' tcc "" 1
run_one "кэш замеров: отрицательный размер принят" main/test_cnt_cache.h     's/if (k->size < 0)$/if (k->size < -100)/' tcc "" 1
run_one "кэш замеров: вытеснение не по кругу" main/test_cnt_cache.h     's/c->next = (c->next + 1u) % TCC_SLOTS;/c->next = 0;/' tcc "" 2
run_one "кэш замеров: тот же start занимает второй слот" main/test_cnt_cache.h     's/c->slot\[i\]\.used \&\& c->slot\[i\]\.key\.start == k->start/c->slot[i].used \&\& c->slot[i].key.start == -12345/' tcc "" 1
run_one "кэш замеров: сброс не очищает" main/test_cnt_cache.h     's/memset(c, 0, sizeof(\*c));/c->next = 0;/' tcc "" 7

# прошивка по сети (ota_check.h)
run_one "OTA: чип образа не проверяется" main/ota_check.h     's/!= chip_id) return OTA_IMG_CHIP;/!= chip_id) (void)0;/' tot "чип" 1
run_one "OTA: описание приложения не проверяется (factory.bin проходит)" main/ota_check.h     's/if (m != 0xABCD5432u) return OTA_IMG_DESC;//' tot "" 2
run_one "OTA: имя проекта не проверяется" main/ota_check.h     's/!= 0) return OTA_IMG_PROJECT;/!= 0) (void)0;/' tot "проект" 1

# очередь записи не застревает (разбор rc2, F3/F4); первые две порчи возвращают поведение rc2
run_one "запись: будить только при отказе записи (как в rc2, F3/F4)" main/hist_wr.h     's/bool wake = !st->maint;/bool wake = failed \&\& !st->maint;/' thw "" 4
run_one "запись: конец обслуживания теряет позднюю точку (как в rc2, F3)" main/hist_wr.h     's/if (st->qn == 0 || stopped) {/if (1) {/' thw "" 2
run_one "запись: без задачи обслуживания очередь не разбирается (F4)" main/hist_wr.h     's/if (have_task) return true;/return have_task;/' thw "" 2
run_one "запись: пробуждение всегда идёт в полное обслуживание" main/hist_wr.h     's/if (!hist_wr_qempty(o, ctx, st)) hist_wr_maint(o, ctx, st);/hist_wr_maint(o, ctx, st);/' thw "" 1
# пароль с солью и итерациями, частота неверных попыток, подтверждение образа (разбор rc2, F2/F5)
run_one "OTA: подтверждение без срока жизни образа" main/ota_check.h     's/ \&\& up_s >= OTA_HEALTH_MIN_UP_S \&\& / \&\& /' tot "подтверждение" 2
run_one "OTA: отката по сроку нет" main/ota_check.h     's/if (up_s >= OTA_HEALTH_DEADLINE_S) return OTA_HV_ROLLBACK;//' tot "подтверждение" 2

# : порчи с пометкой «как в rc3» возвращают прежнее поведение
run_one "OTA R1: подтверждение по разовым отметкам, без свежести (как в rc3)" main/ota_check.h     's/return beat >= 0 \&\& beat <= up_s \&\& up_s - beat <= OTA_HEALTH_FRESH_S;/return beat >= 0;/' tot "подтверждение" 3
run_one "OTA R1: подтверждение в своей точке доступа" main/ota_check.h     's/if (sta_ok \&\& up_s/if (up_s/' tot "подтверждение" 2
run_one "OTA R1: подтверждение без отметки задачи связи" main/ota_check.h     's/        ota_beat_fresh(link_beat, up_s)) {/        true) {/' tot "подтверждение" 1
run_one "OTA R4: проверка нового образа не мешает OTA (как в rc3)" main/ota_check.h     's/if (pending) return OTA_G_PENDING;//' tot "вход" 1
run_one "OTA R4: 409 не раньше остальных отказов" main/ota_check.h     's/if (done) return OTA_G_DONE;//' tot "вход" 1
run_one "OTA R6: отказ никогда не дочитывает тело (как в rc3)" main/ota_check.h     's/return content_len <= OTA_DRAIN_MAX;/return false;/' tot "отказ" 1
run_one "OTA R6: отказ дочитывает и образ" main/ota_check.h     's/return content_len <= OTA_DRAIN_MAX;/return true;/' tot "отказ" 1
run_one "запись R8: отброшенная копия считается записанной (как в rc3)" main/hist_wr.h     's/if (r == HIST_WR_OK) n++;/n++;/' thw "" 1
run_one "запись R8: отброшенная копия не учитывается" main/hist_wr.h     's/if (r == HIST_WR_DROP) st->drop_test++;//' thw "" 1
run_one "запись R9: перевод метки не сохраняется в очереди (как в rc3)" main/hist_wr.h     's/if (st->qn > 0) st->q\[0\] = it;/(void)0;/' thw "" 2
run_one "запись R10: копия отбрасывается при любом завершённом замере (как в rc3)" main/hist_wr.h     's/if (test_end > 0 \&\& it->ts > test_end) return HIST_WR_DROP;/if (test_end > 0) return HIST_WR_DROP;/' thw "подготовка" 2
run_one "запись R10: копия пишется в чужой замер" main/hist_wr.h     's/if (test_start <= 0 || test_start != it->aux) return HIST_WR_DROP;/if (test_start <= 0) return HIST_WR_DROP;/' thw "подготовка" 1
run_one "запись: перевод метки без uptime" main/hist_wr.h     's/it->ts = now - up_s - it->ts;/it->ts = now - it->ts;/' thw "подготовка" 3
run_one "запись: реальная метка переводится повторно" main/hist_wr.h     's/if (it->ts < 0 \&\& clock_ok) it->ts/if (clock_ok) it->ts/' thw "подготовка" 2

run_one "OTA P2-3: своя точка доступа не отклоняется (как в rc4)" main/ota_check.h     's/if (!sta_ok) return OTA_G_NOSTA;//' tot "вход" 1

run_one "rc6 NTP: перенос истории снова в обратном вызове SNTP (как в rc5)" main/main.c     '/^static void on_time_synced/,/^}/s/    if (s_ts_task) xTaskNotifyGive(s_ts_task);/    radon_stats_rebase(time(NULL));/' tsg "NTP" 2
run_one "rc6 NTP: журнал в обратном вызове SNTP" main/main.c     's/    net_time_mark_sntp();/    net_time_mark_sntp(); ESP_LOGI(TAG, "x");/' tsg "NTP" 1
run_one "rc6 NTP: задача time_sync не создаётся" main/main.c     's/xTaskCreate(time_sync_task/xTaskCreate(NULL/' tsg "NTP" 1
run_one "rc6 NTP: пауза после отказа записи не соблюдается" main/main.c     's/if (!ts_rb_may_try(up, fail_at)) {/if (0) {/' tsg "NTP" 1
run_one "rc6 перенос: файл открывается, даже когда учёт закрыт" main/hist_rebase.h     's/    if (!ts_neg_need(neg)) return 0;//' trb "пропуск" 1
run_one "rc6 перенос: запись буфером newlib 128 Б (как в rc5)" main/hist_rebase.h     's/#define HIST_RB_BUF 4096/#define HIST_RB_BUF 128/' trb "перенос" 1
run_one "rc6 перенос: строка, записанная во время прохода, теряется" main/hist_rebase.h     's/ts_neg_done(neg, snap);/ts_neg_done(neg, ts_neg_snap(neg));/g' trb "гонка" 1
run_one "rc6 перенос: пауза после отказа записи короче часа" main/hist_rebase.h     's/#define TS_RB_HOLD_FAIL_S (6 \* 3600)/#define TS_RB_HOLD_FAIL_S 600/' trb "повтор" 1
run_one "rc6 история: строка с относительной меткой не учитывается" main/radon_stats.c     's/    if (ts < 0) ts_neg_produced(\&s_neg);//' tsg "история" 1
run_one "rc6 история: файлы переноса с буфером libc по умолчанию" main/radon_stats.c     's/    if (f \&\& hist_rb_buffer(f, s_rb_buf) != 0) {/    if (0) {/' tsg "история" 2
run_one "rc6 Wi-Fi: пауза переподключения снова в цикле событий (как в rc5)" main/wifi_manager.c     's/            esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms \* 1000u);/            vTaskDelay(pdMS_TO_TICKS(delay_ms));/' tsg "Wi-Fi" 1
run_one "rc6 Improv: замок журнала без ограничения (как в rc5)" main/improv_serial.c     's/if (xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(IMPROV_TX_WAIT_MS)) != pdTRUE) return 0;/xSemaphoreTake(s_tx_mux, portMAX_DELAY);/' tsg "Improv" 1
run_one "rc6 OTA P3-2: откат подтверждает работающий образ" main/ota_update.c     '/^static void ota_rollback_now/,/^}/s/    esp_restart();/    esp_ota_mark_app_valid_cancel_rollback();/' tsg "OTA откат" 2
run_one "rc6 OTA P2-2: сторож без паники на время проверки (как в rc5)" main/ota_update.c     's/    ota_twdt_panic(true);//' tsg "OTA сторож" 1
run_one "rc7 P1-1: перенос снова в обработчике /api/time (как в rc6)" main/web_server.c     's/    net_time_rebase_kick();/    radon_stats_rebase(new_time);/' tsg "время вручную" 1
run_one "rc7 P1-1: пробуждение задачи само переписывает историю" main/main.c     '/^void net_time_rebase_kick/,/^}/s/    if (s_ts_task) xTaskNotifyGive(s_ts_task);/    if (s_ts_task) radon_stats_rebase(time(NULL));/' tsg "время вручную" 1
run_one "rc7 P1-2: признака OTA нет в /api/system" main/web_server.c     's/, ota_enabled() ? "true" : "false");/);/' tsg "признак в /api/system" 1
run_one "rc7 P2-1: перенос не занимает раздел" main/hist_wr.h     '/^static inline bool hist_wr_claim/,/^}/s/if (got) st->maint = true;/(void)0;/' thw "" 5
run_one "rc7 P2-1: флаг после переноса не снимается" main/hist_wr.h     '/^static inline bool hist_wr_release/,/^}/s/st->maint = false;/st->maint = true;/' thw "перенос" 2
run_one "rc7 P2-1: точка последнего мига остаётся без хозяина" main/hist_wr.h     's/    bool left = st->qn > 0;/    bool left = false;/' thw "перенос" 1
run_one "rc7 P2-1: очередь после переноса не пишется" main/hist_wr.h     '/^static inline bool hist_wr_release/,/^}/s/    st->rec_flush += hist_wr_flush(o, ctx, st, NULL);//' thw "" 5
run_one "rc7 P2-1: прошивка переносит без захвата раздела (как в rc6)" main/radon_stats.c     's/    if (!rs_wr_claim()) {/    if (0) {/' tsg "история" 1
run_one "rc7 P2-1: точка после 10 с ожидания теряется (как в rc6)" main/radon_stats.c     '/rc7 (P2-1): точка не теряется/,/return;/s/if (t != 0) rs_wr_defer_new(t, dev, radon, radon_avg, temp, hum);/(void)t;/' tsg "история" 1
run_one "rc7 P2-3: перенос не уступает ядро" main/hist_rebase.h     's/ \&\& io->yield) io->yield(ctx);/ \&\& io->yield) (void)0;/' trb "уступка" 1
run_one "rc7 P2-3: уступка раз в 100000 строк" main/hist_rebase.h     's/#define HIST_RB_YIELD_LINES 128/#define HIST_RB_YIELD_LINES 100000/' trb "уступка" 1
run_one "rc7 P2-3: прошивка не уступает ядро" main/radon_stats.c     's/^    vTaskDelay(1);/    (void)0;/' tsg "история" 1
run_one "rc7 P2-3: сборка мусора в окне проверки образа" main/radon_stats.c     '/^static bool rs_wr_gc/,/^}/s/    rs_wr_wait_ota();//' tsg "история" 1
run_one "rc7 P2-3: перенос в окне проверки образа" main/main.c     's/        if (ota_verify_pending()) {/        if (0) {/' tsg "NTP" 1
run_one "rc7 P2-4: отказ esp_wifi_connect без повтора (как в rc6)" main/wifi_manager.c     's/    if (again) esp_timer_start_once(s_reconnect_timer, (uint64_t)WIFI_RECONNECT_RETRY_MS \* 1000u);//' tsg "Wi-Fi" 1
run_one "rc7 P3-2: раздел не смонтирован — «занято» (как в rc6)" main/radon_stats.c     's/    if (!mounted) return HIST_RB_NOFILE;/    if (!mounted) return HIST_RB_BUSY;/' tsg "история" 1
run_one "rc7 P3-2: нет файла истории — «занято» (как в rc6)" main/hist_rebase.h     's/        if (!in) return pos == 0 ? HIST_RB_NOFILE : HIST_RB_BUSY;/        if (!in) return HIST_RB_BUSY;/' trb "отказ" 1
run_one "rc7 P3-4: операция с файлом до буфера" main/radon_stats.c     '/^static FILE \*rs_rb_open_in/,/^}/s/^    FILE \*f = fopen(filename, "r");/    FILE *f = fopen(filename, "r"); if (f) (void)fgetc(f);/' tsg "история" 1
# перенос меток на месте (hist_rebase.h), формат строки (hist_merge.c, dev_clock.h), привязки в прошивке
run_one "rc8 перенос: буква r не ставится" main/hist_rebase.h     "s/    out\[s\] = 'r';//" trb "" 10
run_one "rc8 перенос: сирота переводится по первой записи таблицы" main/hist_rebase.h     "s/    if (!o) return (c == 'p' || line\[0\] == '-') ? HIST_RB_L_ORPHAN : HIST_RB_L_NONE;/    if (!o \&\& n > 0) o = t; if (!o) return HIST_RB_L_ORPHAN;/" trb "" 3
run_one "rc8 перенос: верность строки по 10 знакам метки" main/hist_rebase.h     's/return memcmp(out, line, len) == 0 ? HIST_RB_L_OK/return memcmp(out, line, 10) == 0 ? HIST_RB_L_OK/' trb "" 2
run_one "rc8 перенос: верная строка тоже правится" main/hist_rebase.h     's/return memcmp(out, line, len) == 0 ? HIST_RB_L_OK : HIST_RB_L_PATCH;/return HIST_RB_L_PATCH;/' trb "" 6
run_one "rc8 таблица: повтор включения добавляется второй раз" main/hist_rebase.h     's/    if (hist_rb_off_find(t, n, boot)) return n;//' trb "таблица" 2
run_one "rc8 таблица: полная таблица не сдвигается" main/hist_rebase.h     's/        memmove(t, t + 1, (size_t)(cap - 1) \* sizeof(\*t));//' trb "таблица" 1
run_one "rc8 порция: по одной правке" main/hist_rebase.h     's/#define HIST_RB_BATCH 32/#define HIST_RB_BATCH 1/' trb "порци" 1
run_one "rc8 отказ: ошибка записи правки не замечается" main/hist_rebase.h     's/            if (!io->patch(ctx, batch, nb)) return HIST_RB_FAIL;/            (void)io->patch(ctx, batch, nb);/' trb "" 9   # +1 — t_sent (отказ в первой порции обязан дать HIST_RB_FAIL)
run_one "rc8 запись: метка, переведённая в очереди, остаётся p" main/hist_wr.h     "s/    if (it->src == 'p' .. it->ts >= 0) it->src = 'r';//" thw "rc8" 1
run_one "rc8 формат: относительная метка короче 10 знаков" main/hist_merge.c     's/"-%09lld"/"-%lld"/' trw "10 знаков" 1
run_one "rc8 формат: хвост только при часах прибора" main/hist_merge.c     's/    if (!tl || (!tl->has_dev .. !tag\[0\])) {/    if (!tl || !tl->has_dev) {/' trw "" 2
run_one "rc8 хвост: грамматика источника не проверяется" main/hist_merge.c     's/    if (m < tn .. hist_tag_ok(q, m)) {/    if (m < tn) {/' trw "грамматик" 2
run_one "rc8 импорт: метки p/r чужого файла не обезличиваются" main/hist_merge.c     's/strcpy(tag, ts > 0 ? "r" : "");/(void)ts;/' trw "импорт" 1
run_one "rc8 часы прибора: без перевода по поясу платы" main/dev_clock.h     's/    return (int64_t)mktime(.tm);/    return (int64_t)t;/' trw "часы прибора" 2
run_one "rc8 прошивка: правка с O_APPEND" main/radon_stats.c     's/    int fd = open(filename, O_RDWR);/    int fd = open(filename, O_RDWR | O_APPEND);/' tsg "правка на месте" 1
run_one "rc8 прошивка: смещение включения не пишется в NVS" main/radon_stats.c     's/        if (!rs_rb_offs_save(tab, nt)) {/        if (0) {/' tsg "NVS" 1
run_one "rc8 прошивка: исправленный файл без нового поколения" main/radon_stats.c     's/    if (st.sent > 0) radon_stats_bump_generation();/    (void)st.sent;/' tsg "поколение" 1
run_one "rc8 прошивка: перевод в очереди не тем смещением" main/radon_stats.c     's/hist_wr_prepare(it, clk, off + up, up,/hist_wr_prepare(it, clk, clk, up,/' tsg "перевод в очереди" 1
run_one "rc8 прошивка: заголовок шести колонок переписывается" main/radon_stats.c     's/ || strcmp(line, RADON_CSV_HEADER6_TXT) == 0//' tsg "шести колонок" 1
run_one "rc8 прошивка: уплотнение сворачивает относительные строки" main/radon_stats.c     's/        if (ts < 0) {   \/\* rc8/        if (0) {   \/* rc8/' tsg "уплотнение rc" 2
run_one "rc8 прошивка: экспорт отдаёт заголовок как в файле" main/web_server.c     's/radon_stats_csv_header()/chunk/' tsg "экспорт rc8" 1
run_one "T-146: живая точка без часов прибора" main/main.c     's/            if (!radex_usb_dev_clock_epoch(.dev)) dev = 0;/            dev = 0;/' tsg "живая точка" 1
run_one "T-146: одна запись архива без хвоста" main/radex_archive_job.c     '0,/, .s_tail);/s//, NULL);/' tsg "строки архива" 1
run_one "T-146: журнал без источника j" main/radon_stats.c     's/{ false, 0, "j" }/{ false, 0, "" }/' tsg "журнала" 1
run_one "T-146: импорт не обезличивает метки" main/radon_stats.c     's/    hist_tag_import(row.src, (int64_t)row.ts);/    (void)row.ts;/' tsg "импорт обезличивает" 1
run_one "rc9 P3-1: позиция строки по strlen" main/hist_rebase.h     '/^static inline size_t hist_rb_getline/,/^}/s/    while (n > 0 .. b\[n\] != 0) n--;/    n = strlen(b);/' trb "P3-1" 2
run_one "rc9 P3-1: сверка диска всегда совпало" main/hist_rebase.h     's/    return (r == HIST_RB_L_PATCH || r == HIST_RB_L_OK) .. memcmp(want, p->text, len) == 0;/    (void)r; return true;/' trb "сверка диска" 1
run_one "rc9 P3-2: другое смещение того же включения не замечается" main/hist_rebase.h     's/    return o->off == off ? 0 : -1;/    return 0;/' trb "P3-2" 1
run_one "rc9 P2-1: отказ отметки не останавливает правки" main/hist_rebase.h     's/                if (b < 0) return HIST_RB_FAIL;/                (void)b;/' trb "отметка не записалась" 1
run_one "rc9 P2-1: отметка не снимается после прохода" main/hist_rebase.h     's/    if (begun .. own .. io->end) io->end(ctx);/    (void)begun;/' trb "снимается после прохода" 1
run_one "rc9 P2-1: отметка снимается и без правок" main/hist_rebase.h     's/    if (begun .. own .. io->end) io->end(ctx);/    if (io->end) io->end(ctx);/' trb "" 2   # красит и «чужая отметка» (t_foreign) — та же порча снимает и чужую
run_one "rc9 P2-1: восстановление без проверки раздела" main/hist_rebase.h     's/    (void)io->fsck(ctx);   \/\/ rc10 (P2-1): всегда при отметке//' trb "проверка раздела идёт всегда" 1
run_one "rc9 P2-1: отметка не снимается при старте" main/hist_rebase.h     '/^static inline int hist_rb_recover/,/^}/s/    io->clear(ctx);//' trb "отметка снимается во всех" 1
run_one "rc9 P2-1 модель: восстановление без проверки раздела" main/hist_rebase.h     's/    (void)io->fsck(ctx);   \/\/ rc10 (P2-1): всегда при отметке//' tsp "" 8
run_one "rc9 P2-1 модель: правки без отметки" main/hist_rebase.h     's/            if (!begun .. io->begin) {/            if (0) {/' tsp "" 10
run_one "rc9 P3-4: без запасного вида в шесть колонок" main/hist_merge.c     's/    k = hist_row_fmt(b, n, r, w, NULL);/    k = 0;/' trw "формат rc" 2
run_one "rc9 P3-3: сравнение с хвостом (как в rc8)" main/hist_merge.c     's/int k = hist_row_fmt(b, sizeof(b), .nw\[j\], 1u, NULL);/int k = hist_row_fmt(b, sizeof(b), \&nw[j], 1u, tl);/' trp "замена rc9" 3
run_one "rc9 P3-3: хвост строки файла не допускается" main/hist_merge.c     "s/(idx\[i\].len == m || txt\[idx\[i\].off + m\] == ',' || /(idx[i].len == m || /" trp "замена rc9" 2
run_one "rc9 P3-1 прошивка: правка без сверки диска" main/radon_stats.c     's/        if (ok .. !hist_rb_verify(disk, p\[i\].len, .p\[i\], c->t, c->n)) {/        if (0) {/' tsg "правка rc9" 1
run_one "rc9 P2-1 прошивка: восстановление не вызывается" main/radon_stats.c     's/^    int rb_rec = rs_rb_recover_boot();/    int rb_rec = HIST_RB_REC_CLEAN;/' tsg "восстановление rc9" 1
run_one "rc9 P3-2 прошивка: номер включения не выбирается заново" main/radon_stats.c     's/        for (int k = 0; k < 16 .. hist_rb_off_find(tb, ntb, s_boot_id); k++) s_boot_id = esp_random();//' tsg "номер выбирается заново" 1
run_one "rc9 P3-2 прошивка: другое смещение не останавливает перенос" main/radon_stats.c     's/    if (ost < 0) {/    if (0) {/' tsg "другим смещением" 1
run_one "rc9 P2-2 прошивка: прореживание подменяет историю при ошибке чтения" main/radon_stats.c     's/        werr = werr || rerr;//' tsg "прореживание rc9" 1
run_one "rc9 P2-2 прошивка: уплотнение подменяет историю при ошибке чтения" main/radon_stats.c     's/^    if (rerr) {$/    if (0) {/' tsg "уплотнение rc9: ошибка" 1
run_one "rc9 P3-4 прошивка: строка без проверки длины" main/radon_stats.c     's/    if (!hist_row_fmt_fit(b, sizeof(b), .a, w, .tl, .cut)) {/    if (!hist_row_fmt(b, sizeof(b), \&a, w, \&tl)) {/' tsg "строка rc9" 1
run_one "rc9 P3-5 прошивка: группа после строки как есть" main/radon_stats.c     '/rc9 (P3-5): накопленная группа — раньше этой строки/,/grp_key = -1;/s/write_group(/(void)(/' tsg "накопленная группа" 1
run_one "rc9 P2-1 прошивка: отказ NVS не останавливает правки" main/radon_stats.c     '/^static int rs_rb_begin/,/^}/s/^    return b;$/    return b < 0 ? 1 : b;/' tsg "отметка rc9" 1   # begin через hist_rb_mark_up
run_one "rc10 getline: буфер без заполнителя" main/hist_rebase.h     's/    memset(b, ...., cap);//' trb "" 23   # +3 — t_foreign, t_seek_err, t_sent читают файл тем же getline
run_one "rc10 P2-1: проверка раздела только при ошибке чтения (как rc9)" main/hist_rebase.h     's/    (void)io->fsck(ctx);   \/\/ rc10 (P2-1): всегда при отметке/    if (v0 == 0) (void)io->fsck(ctx);/' trb "проверка раздела идёт всегда" 1
run_one "rc10 P2-1 модель: проверка раздела только при ошибке чтения (как rc9)" main/hist_rebase.h     's/    (void)io->fsck(ctx);   \/\/ rc10 (P2-1): всегда при отметке/    if (v0 == 0) (void)io->fsck(ctx);/' tsp "" 4
run_one "rc10 P3-4: «не проверить» снимает отметку" main/hist_rebase.h     's/    if (v1 == -2) return HIST_RB_REC_UNCHECKED;//' trb "rc10 P2-1" 2
run_one "rc10 окно g: потеря файла не отличается от «читается»" main/hist_rebase.h     's/    else res = (v0 == -1 .. d < 2) ? HIST_RB_REC_NOFILE : HIST_RB_REC_LOST;/    else res = HIST_RB_REC_READ_OK;/' trb "исходы по таблице" 1
run_one "rc10 P3-3: ошибка чтения до правок без отметки" main/hist_rebase.h     's/            if (io->begin) (void)io->begin(ctx);   \/\/ rc10 (P3-3): ошибка чтения и до первой правки — отметка//' trb "P3-3" 1
run_one "rc10 P3-2: признак укороченной строки не ставится" main/hist_merge.c     's/        if (cut) \*cut = true;//' trw "P3-2" 1
run_one "rc10 P3-1: копия строк ts<0 без отбора" main/hist_merge.c     's/        } else if (neg(line)) {/        } else if (1) {/' trw "уплотнение rc1" 3   # +1 — t_neg_defer копирует тем же hist_copy_neg
run_one "rc10 P3-1: позиция чтения не восстанавливается" main/hist_merge.c     's/    if (fseek(fin, back, SEEK_SET) != 0) n = -1;//' trw "позиция чтения" 1
run_one "rc10 прошивка: строка ts<0 рвёт группу (как rc9)" main/radon_stats.c     's/            if (grp_key != -1) {   \/\* rc10 (P3-1)/            if (0) {   \/* rc10 (P3-1)/' tsg "уплотнение rc10" 1
run_one "rc10 прошивка: после записи группы строки ts<0 не копируются" main/radon_stats.c     '0,/total_out += rs_cpt_neg(fin, fout/s/total_out += rs_cpt_neg(fin, fout, .def_from, def_to, .cerr);/(void)0;/' tsg "уплотнение rc10" 1
run_one "rc10 прошивка: ошибка копии строк ts<0 не останавливает замену" main/radon_stats.c     's/    rerr = rerr || cerr;.*$//' tsg "уплотнение rc10" 1
run_one "rc10 прошивка: укороченная строка без журнала" main/radon_stats.c     '0,/if (cut) ESP_LOGW(/s/if (cut) ESP_LOGW(/if (0) ESP_LOGW(/' tsg "строка rc10" 1
run_one "rc10 прошивка: «нет файла» без ENOENT" main/radon_stats.c     's/errno == ENOENT ? -1 : -2/-1/' tsg "восстановление rc10" 1
run_one "rc10 прошивка: нехватка памяти — «ошибка чтения»" main/radon_stats.c     's/    if (!b) { close(fd); return -2; }/    if (!b) { close(fd); return 0; }/' tsg "восстановление rc10" 1
run_one "rc10 прошивка: исход «не проверить» не в журнал" main/radon_stats.c     's/    if (r == HIST_RB_REC_UNCHECKED)/    if (0)/' tsg "восстановление rc10" 1
run_one "rc10 прошивка: стоящая отметка переписывается в NVS" main/radon_stats.c     's/    int b = hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL);/    int b = rs_rb_put(NULL, 1) ? 1 : -1;/' tsg "отметка rc10" 1   # запись мимо hist_rb_mark_up
run_one "rc11 П-2: проход снимает чужую отметку" main/hist_rebase.h     's/    if (begun .. own .. io->end)/    if (begun \&\& io->end)/' trb "чужая отметка" 1
run_one "rc11 П-3: уровень отметки не учитывается" main/hist_rebase.h     's/(v0 == -1 .. d < 2)/(v0 == -1)/' trb "исходы по таблице" 1
run_one "rc11 П-3: «файла нет» как «читается» (как rc10)" main/hist_rebase.h     's/? HIST_RB_REC_NOFILE :/? HIST_RB_REC_READ_OK :/' trb "исходы по таблице" 1
run_one "rc11 П-3: уровень «файл был» не ставится" main/hist_rebase.h     's/    if (v0 != -1 .. d < 2 .. io->seen) io->seen(ctx);.*$//' trb "П-3" 1
run_one "rc11 П-3: уровень «файл был» и без файла" main/hist_rebase.h     's/    if (v0 != -1 .. d < 2 .. io->seen)/    if (io->seen)/' trb "П-3" 1
run_one "rc11 M2: ошибка fseek без запроса отметки" main/hist_rebase.h     's/            if (io->begin) (void)io->begin(ctx);   \/\/ rc10 (P3-3): ошибка чтения — отметка, при старте проверка раздела//' trb "M2" 1
run_one "rc11 3.1: строки, отданные в запись, не считаются" main/hist_rebase.h     's/            st->sent += nb;.*$//' trb "3.1" 1
run_one "rc11 3.1: счёт после записи (как patched)" main/hist_rebase.h     '/            st->sent += nb;/d; s/            st->patched += nb;/            st->patched += nb; st->sent += nb;/' trb "3.1" 1
run_one "rc11 M4: начало диапазона — каждая строка ts<0" main/hist_merge.h     's/    if (\*from < 0) \*from = at;/    *from = at;/' trw "M4, M5" 1
run_one "rc11 M5: конец диапазона — только первая строка ts<0" main/hist_merge.h     's/    \*to = next;/    if (*to < 0) *to = next;/' trw "M4, M5" 1
run_one "rc11 П-4: позиция не получена — не ошибка" main/hist_merge.h     's/    return at >= 0 .. next >= 0;/    return true;/' trw "позиция не получена" 1
run_one "rc11 П-1 / rc12 П-7 прошивка: errno не учитывается — пустой файл при любой ошибке открытия" main/radon_stats.c     's/hist_start_missing(open_err, rb_rec,/hist_start_missing(ENOENT, rb_rec,/' tsg "П-7" 1   # старт через hist_start_missing; «не проверить» — t_start_missing
run_one "rc11 П-5 прошивка: проверка после возврата слияния (как rc10)" main/radon_stats.c     '/^    int rb_rec = rs_rb_recover_boot();/d; s/^    int recover_bad = rs_mrg_recover();/    int recover_bad = rs_mrg_recover(); int rb_rec = rs_rb_recover_boot();/' tsg "восстановление rc" 1
run_one "rc11 П-2: стоящая отметка считается своей" main/hist_rebase.h     's/    if (level > 0) return 0;/    if (level > 0) return 1;/' trb "постановка отметки" 1   # логика — hist_rb_mark_up
run_one "rc11 П-3 прошивка: уровень 2 не пишется" main/radon_stats.c     's/    if (!rs_rb_dirty_put(2))/    if (!rs_rb_dirty_put(1))/' tsg "П-3" 1
run_one "rc11 П-3 прошивка: исход «файла нет» без строки журнала" main/radon_stats.c     's/    else if (r == HIST_RB_REC_NOFILE)/    else if (0)/' tsg "П-3" 1
run_one "rc11 П-4 прошивка: уплотнение без hist_neg_defer" main/radon_stats.c     's/                if (!hist_neg_defer(.def_from, .def_to, at, ftell(fin))) cerr = true;.*$//' tsg "уплотнение rc10" 1
run_one "rc11 3.1 прошивка: поколение только по исправленным" main/radon_stats.c     's/    if (st.sent > 0) radon_stats_bump_generation();/    if (st.patched > 0) radon_stats_bump_generation();/' tsg "поколение" 1
run_one "rc11 3.4 прошивка: отказ без проверки образа" main/radon_stats.c     's/    if (!ota_verify_pending()) return false;/    if (1) return false;/' tsg "OTA rc11" 1
run_one "rc11 3.4 прошивка: прореживание в окне проверки" main/radon_stats.c     's/    if (thin > 0 .. rs_ota_refuse("прореживание")) thin = 0;.*$//' tsg "прореживание" 1
run_one "rc11 3.4 прошивка: уплотнение в окне проверки" main/radon_stats.c     's/    if (rs_ota_refuse("уплотнение")) return -1;.*$//' tsg "уплотнение — отказ" 1
run_one "rc11 3.4 прошивка: импорт в окне проверки" main/radon_stats.c     's/    if (rs_ota_refuse("импорт")) return false;.*$//' tsg "импорт — отказ" 1
run_one "rc11 3.4 прошивка: слияние в окне проверки" main/radon_stats.c     's/    if (rs_ota_refuse("слияние истории")) return HIST_ERR_OTA;.*$//' tsg "слияние архива" 1
run_one "rc11 веб: 503 без проверки образа" main/web_server.c     's/    if (!ota_verify_pending()) return false;/    if (1) return false;/' tsg "веб rc11: 503" 1
run_one "rc11 веб (rc7 P2-3): перезагрузка в окне проверки" main/web_server.c     's/    if (web_ota_refuse(req, "перезагрузка")) return ESP_OK;.*$//' tsg "перезагрузка" 1
run_one "rc11 веб: уплотнение в окне проверки" main/web_server.c     's/    if (web_ota_refuse(req, "уплотнение")) return ESP_OK;.*$//' tsg "уплотнение — 503" 1
run_one "rc11 веб: загрузка архива в окне проверки" main/web_server.c     's/    if (web_ota_refuse(req, "загрузка архива")) return ESP_OK;.*$//' tsg "загрузка архива" 1
run_one "rc11 веб: сохранение журнала в окне проверки" main/web_server.c     's/    if (web_ota_refuse(req, "сохранение журнала")) return ESP_OK;.*$//' tsg "сохранение журнала" 1
run_one "rc11 веб: импорт в окне проверки" main/web_server.c     's/    if (web_ota_refuse(req, "импорт")) return ESP_OK;.*$//' tsg "импорт — 503" 1
run_one "rc12 П-2: ошибка чтения NVS как «отметки нет»" main/hist_rebase.h     '/^static inline int hist_rb_level/,/^}/s/^    return -1;$/    return 0;/' trb "уровень NVS" 1
run_one "rc12 O3: уровень отметки сведён к 0/1" main/hist_rebase.h     's/    if (rc == HIST_RB_NVS_OK) return (int)v;/    if (rc == HIST_RB_NVS_OK) return v != 0;/' trb "уровень NVS" 1
run_one "rc12 O3 прошивка: уровень отметки сведён к 0/1" main/radon_stats.c     's/    int lv = hist_rb_level(rc, v);/    int lv = hist_rb_level(rc, v != 0);/' tsg "уровень NVS" 1
run_one "rc12 П-2 прошивка: ошибка NVS как «нет ключа»" main/radon_stats.c     's/(e == ESP_ERR_NVS_NOT_FOUND ? HIST_RB_NVS_NONE : HIST_RB_NVS_ERR)/(HIST_RB_NVS_NONE)/' tsg "уровень NVS" 1
run_one "rc12 П-2: непрочитанный уровень — своя отметка 1" main/hist_rebase.h     's/    if (level == 0) return put(ctx, 1) ? 1 : -1;/    if (level <= 0) return put(ctx, 1) ? 1 : -1;/' trb "постановка отметки" 1
run_one "rc12 П-3: стоящая отметка переписывается уровнем 1" main/hist_rebase.h     's/    if (level > 0) return 0;/    if (level > 0) return put(ctx, 1) ? 0 : -1;/' trb "постановка отметки" 1
run_one "rc12 П-3 прошивка: ошибка чтения пишет 1 безусловно (как rc11)" main/radon_stats.c     's/    if (hist_rb_mark_up(rs_rb_dirty_level(), rs_rb_put, NULL) < 0)   .*$/    if (!rs_rb_dirty_put(1))/' tsg "П-3" 1
run_one "rc12 П-2: непрочитанный уровень при старте — как «отметки нет»" main/hist_rebase.h     's/    if (d < 0) return HIST_RB_REC_NOMARK;/    if (d < 0) return HIST_RB_REC_CLEAN;/' trb "исходы по таблице" 1
run_one "rc12 П-7: пустой файл при любой ошибке открытия" main/hist_rebase.h     's/    if (err != ENOENT) return HIST_START_KEEP_ERR;//' trb "П-7" 1
run_one "rc12 П-1: «не проверить» создаёт пустой файл" main/hist_rebase.h     's/    if (rb_rec == HIST_RB_REC_UNCHECKED) return HIST_START_KEEP_UNCHECKED;//' trb "П-7" 1
run_one "rc12 O1: 503 перезагрузки после взведённого таймера" main/web_server.c     '/if (web_ota_refuse(req, "перезагрузка")) return ESP_OK;/d; s/^    err = esp_timer_start_once(s_reboot_timer, 500000);$/&\n    if (web_ota_refuse(req, "перезагрузка")) return ESP_OK;/' tsg "O1" 1
run_one "rc12 O5: после 503 обработчик продолжает работу" main/web_server.c     '/^static bool web_ota_refuse/,/^}/ s/^    return true;$/    return false;/' tsg "O5" 1
run_one "rc12 O6: прореживание в окне (проверка после thin_done)" main/radon_stats.c     '/if (thin > 0 && rs_ota_refuse("прореживание")) thin = 0;/d; s/^    thin_done:;$/&\n    if (thin > 0 \&\& rs_ota_refuse("прореживание")) thin = 0;/' tsg "O6" 1
run_one "rc12 O7: rs_ota_refuse никогда не отказывает" main/radon_stats.c     '/^static bool rs_ota_refuse/,/^}/ s/^    return true;$/    return false;/' tsg "O7" 1
run_one "rc12 O8: 503 импорта после начала импорта" main/web_server.c     '/if (web_ota_refuse(req, "импорт")) return ESP_OK;/d; s/^    lpos = 0; \/\/ .*$/&\n    if (web_ota_refuse(req, "импорт")) return ESP_OK;/' tsg "O8" 1
# OTA без пароля — порчи возвращают проверку пароля, паузу или выключенную OTA
run_one "v1.14.3 OTA: в обработчик вернулся отказ 401 (пароль)" main/ota_update.c     's/^    const esp_partition_t \*part = esp_ota_get_next_update_partition(NULL);$/    if (!httpd_req_get_hdr_value_len(req, "Authorization")) return ota_reject(req, "401 Unauthorized", "x");\n&/' tsg "OTA без пароля" 1
run_one "v1.14.3 OTA: признак OTA в образе — false" main/ota_update.c     's/{ return true; }   \/\/ v1.14.3/{ return false; }   \/\/ v1.14.3/' tsg "ota_enabled в образе" 1
run_one "v1.14.3 OTA: подтверждение снова с дополнительным условием" main/ota_update.c     's/ota_health_decide(up, hb, lb, sta);/ota_health_decide(up, hb, lb, sta \&\& s_ota_done);/' tsg "OTA без пароля" 1
run_one "v1.14.3 OTA: вход снова с паузой (429)" main/ota_check.h     's/    if (!sta_ok) return OTA_G_NOSTA;/&\n    if (sta_ok) return 3;/' tot "вход" 1
# -opt1: оптимизации
run_one "opt1 C1: объявление radon_stats_assess возвращено" main/radon_stats.h     's/^void radon_stats_assess_range(time_t from, time_t to,$/void radon_stats_assess(float c_rl, float u_d, bool restricted, radon_assess_t *out);\n&/' tsg "C1" 1
run_one "opt1 C2: дефолт неопределённости 30 -> 20" main/web_server.c     's/    int32_t ud = 30;/    int32_t ud = 20;/' tsg "C2" 1
run_one "opt1 C2: ключ NVS ud переименован" main/web_server.c     's/nvs_get_i32(h, "ud", \&ud);/nvs_get_i32(h, "u", \&ud);/' tsg "C2" 1
run_one "opt1 C2: /api/assess снова открывает NVS сам" main/web_server.c     '/^static esp_err_t handle_assess/,/^}/ s/^    ws_assess_params(&crl, &ud, &restr);$/&\n    { nvs_handle_t h2; if (nvs_open("radon", NVS_READONLY, \&h2) == ESP_OK) nvs_close(h2); }/' tsg "C2" 1
run_one "opt1 C3: пустой файл читается как хвост" main/hist_merge.c     's/    if (stat(path, \&st) != 0 || st.st_size <= 0) return 0;/    if (stat(path, \&st) != 0) return 0;/' thm "хвост файла" 1
run_one "opt1 C3: окно хвоста от начала файла" main/hist_merge.c     's/fseek(f, -(long)want, SEEK_END)/fseek(f, 0, SEEK_SET)/' thm "хвост файла" 1
run_one "opt1 C3: ошибка чтения хвоста как «файла нет»" main/hist_merge.c     's/    if (!ok) return -1;/    if (!ok) return 0;/' thm "хвост файла" 1
run_one "opt1 C3 прошивка: ошибка чтения хвоста — «чинить нечего»" main/radon_stats.c     's/    if (r < 0) return false;$/    if (r < 0) return true;/' tsg "C3" 1
run_one "opt1 F3 прошивка: завершающий чанк раньше сверки поколения (как rc12)" main/web_server.c     '/^static esp_err_t handle_export_body/,/^}/ { /    return httpd_resp_send_chunk(req, NULL, 0); \/\/ завершение/d; s|^    // #RADEX-172: поколение сверяется ДО|    httpd_resp_send_chunk(req, NULL, 0);\n&| }' tsg "F3" 1
run_one "opt1 F3: ошибка чтения как конец файла" main/hist_out.h     's/    return ferror(f) ? -2 : 0;/    return 0;/' tho "выгрузка: ошибка чтения" 1
run_one "opt1 F3: отказ отправки блока не останавливает поток" main/hist_out.h     '/^    while ((n = fread/,/^    }/ s/            return -1;/            continue;/' tho "отказ отправки" 1
run_one "opt1 F3: отказ отправки заголовка игнорируется" main/hist_out.h     's/        if (send(ctx, canon_hdr, strlen(canon_hdr)) != 0)/        if ((send(ctx, canon_hdr, strlen(canon_hdr)), 0))/' tho "отказ отправки" 1
# 2 красных: случай «старый заголовок» проверяется при блоке 4096 и 1024; opt2: ещё 2 — заголовок длиннее 1023 Б при 4096 и 1024
run_one "opt1 F3: заголовок отдаётся как в файле" main/hist_out.h     's/send(ctx, canon_hdr, strlen(canon_hdr))/send(ctx, buf, strlen(buf))/' tho "заголов" 4
run_one "opt1 F2 прошивка: JSON закрывается раньше сверки поколения (как rc12)" main/web_server.c     '/^static esp_err_t handle_history_range_body/,/^}/ { /    if (hist_range_tail(&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;/d; s|^    // #RADEX-172: поколение — ДО закрытия|    if (hist_range_tail(\&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;\n\&| }' tsg "F2" 1
# 6 красных: запятая портит каждый непустой ответ — все 6 образцов t_range_samples с точками (7-й — пустой интервал);
# opt2 (П-2): с RADEX_EXPORT ещё 4 — боевые проверки t_range_real
run_one "opt1 F2: запятая перед первой точкой" main/hist_out.h     's/hout_put(o, sent > 0 ? pt : pt + 1, (size_t)pl + (sent > 0 ? 1 : 0))/hout_put(o, sent >= 0 ? pt : pt + 1, (size_t)pl + (sent >= 0 ? 1 : 0))/' tho "побайтно как rc12" $((6 + 4 * EX))
# 3 красных: число вызовов отправки проверяют три проверки накопителя в t_range_fail; байты ответа при этом верны
run_one "opt1 F2: накопитель отправляет каждый кусок сразу" main/hist_out.h     '/^static inline int hout_put/,/^}/ s/^    o->len += n;$/    o->len += n; hout_flush(o);/' tho "график: " 3
run_one "opt1 F2: ошибка отправки игнорируется накопителем" main/hist_out.h     '/^static inline int hout_flush/,/^}/ s/^    o->err = o->send(o->ctx, o->buf, o->len);$/    (void)o->send(o->ctx, o->buf, o->len);/' tho "отказ отправки на k-м вызове (k = 1..3)" 1
# -opt2: разбор opt1, П-1 — ошибка чтения в графике обрывает ответ
run_one "opt2 П-1: первый проход графика не видит ошибку чтения" main/hist_out.h     's/    return ferror(f) ? -1 : rows;/    return rows;/' tho "ошибка чтения в первом проходе" 3
run_one "opt2 П-1: второй проход графика не видит ошибку чтения" main/hist_out.h     's/    return ferror(f) ? -2 : sent;/    return sent;/' tho "ошибка чтения во втором проходе" 3
# opt2 П-3: порчи изменённых мест opt1, которые прежние тесты не ловили; поведенческие —
# через настоящие тела обработчиков (test_ws_out.c, ws_extract.sh), без проверки подстрок
run_one "opt2 П-3 I: отсечка второго прохода sent > rows" main/hist_out.h     's/        if (sent >= rows) break;/        if (sent > rows) break;/' tho "не больше строк, чем насчитал первый" 1
run_one "opt2 П-3 B: буфер выгрузки не освобождается" main/web_server.c     '/^    if (buf != chunk) free(buf);$/d' two "освобождён" 1
run_one "opt2 П-3 C: запасной буфер 1 КиБ при cap 4096" main/web_server.c     '/^        cap = sizeof(chunk);$/d' two "не больше 1024 Б за раз" 1
# 2 красных: тот же return ESP_FAIL обрывает и отказ отправки, и ошибку чтения второго прохода (П-1, -2)
run_one "opt2 П-3 D: отказ отправки графика — ESP_OK" main/web_server.c     '/^static esp_err_t handle_history_range_body/,/^}/ { /^    if (sent < 0) {$/,/^    }$/ s/return ESP_FAIL;/return ESP_OK;/ }' two "график: " 4
run_one "opt2 П-3 E: хвост файла не открылся — «файла нет»" main/hist_merge.c     '/^int hist_tail_read/,/^}/ s/^    if (!f) return -1;$/    if (!f) return 0;/' two "не открылся" 1
run_one "opt2 П-3 F: truncate по размеру окна" main/radon_stats.c     's/return truncate(path, (off_t)size - (off_t)(want - keep)) == 0;/return truncate(path, (off_t)want - (off_t)(want - keep)) == 0;/' two "оборванная строка отсечена" 1
run_one "opt2 П-3 G: режим вентиляции из NVS теряется" main/web_server.c     's/^    \*restr_out = restr;$/    *restr_out = 0;/' two "значения из NVS" 1
run_one "opt2 П-3 H: сверка поколения выгрузки выключена («&& 0»)" main/web_server.c     '/^static esp_err_t handle_export_body/,/^}/ s/^    if (radon_stats_generation() != gen0) {$/    if (radon_stats_generation() != gen0 \&\& 0) {/' two "смена поколения во время отдачи" 1
run_one "opt2 П-3 K: ошибка хвоста графика игнорируется" main/web_server.c     's/^    if (hist_range_tail(&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;$/    (void)hist_range_tail(\&o, pt, sizeof(pt), sent);/' two "хвоста JSON" 1
run_one "opt2 П-3 L: окно последней строки всегда «с начала файла»" main/radon_stats.c     's/return hist_tail_last(buf, want, (size_t)size == want, ts, v);/return hist_tail_last(buf, want, true, ts, v);/' two "окно 256" 1
run_one "opt2 П-1 обработчик: ошибка первого прохода графика не обрывает ответ" main/web_server.c     '/^    if (rows < 0) {$/,/^    }$/d' two "первом проходе" 3
# 2 красных: обе проверки П-6 (ответ ≤1 КиБ и длиннее) идут через одну сверку поколения
run_one "opt2 П-6: сверка поколения графика выключена" main/web_server.c     '/^static esp_err_t handle_history_range_body/,/^}/ s/^    if (radon_stats_generation() != gen0) {$/    if (radon_stats_generation() != gen0 \&\& 0) {/' two "смена поколения, ответ" 2
run_one "opt2 П-6: JSON графика закрывается раньше сверки поколения" main/web_server.c     '/^static esp_err_t handle_history_range_body/,/^}/ { /^    if (hist_range_tail(&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;$/d; s|^    // #RADEX-172: поколение — ДО закрытия|    if (hist_range_tail(\&o, pt, sizeof(pt), sent) != 0) return ESP_FAIL;\n&| }' two "смена поколения, ответ" 2
run_one "opt2 П-5: заголовок выгрузки читается всем блоком (как opt1)" main/hist_out.h     's/    if (fgets(buf, (int)(cap < HIST_EXPORT_HDR_MAX ? cap : HIST_EXPORT_HDR_MAX), f) \&\& /    if (fgets(buf, (int)cap, f) \&\& /' tho "длиннее 1023 Б" 1
# -opt3: разбор opt2, П-1, П-2 — порчи, которые тесты opt2 не ловили; по 2 красных у R2/R5 (ошибка на смещении 0 и в
# середине до интервала/первой точки).
# R12 (убрана проверка o->err в emit) и R15 (fgets заголовка всегда 1024) — эквивалентные, поведения не меняют, не включены.
run_one "opt3 R2 count: ошибка только если rows>0" main/hist_out.h 's/    return ferror(f) ? -1 : rows;/    return (ferror(f) \&\& rows > 0) ? -1 : rows;/' tho "ошибка чтения в первом проходе" 2
run_one "opt3 R5 emit: -2 только если sent>0" main/hist_out.h 's/    return ferror(f) ? -2 : sent;/    return (ferror(f) \&\& sent > 0) ? -2 : sent;/' tho "ошибка чтения во втором проходе" 2
run_one "opt3 R2 обработчик: count: ошибка только если rows>0" main/hist_out.h 's/    return ferror(f) ? -1 : rows;/    return (ferror(f) \&\& rows > 0) ? -1 : rows;/' two "первом проходе" 2
run_one "opt3 R5 обработчик: emit: -2 только если sent>0" main/hist_out.h 's/    return ferror(f) ? -2 : sent;/    return (ferror(f) \&\& sent > 0) ? -2 : sent;/' two "втором проходе" 2
run_one "opt3 R9 утечка FILE при ошибке 1-го прохода" main/web_server.c '/^static esp_err_t handle_history_range_body/,/^}/{ /^    int rows = hist_range_count/{n;d}; s/^    if (rows == 0) {$/    fclose(f);\n&/ }' two "fopen = fclose" 1
run_one "opt3 R10 утечка FILE при ошибке 2-го прохода" main/web_server.c '/^static esp_err_t handle_history_range_body/,/^}/{ /^    int sent = hist_range_emit/{n;d}; s/^    if (radon_stats_generation() != gen0) {$/    fclose(f);\n&/ }' two "fopen = fclose" 1
# тип тела /api/ota — только application/octet-stream (защита от межсайтового простого запроса). Разбор заголовка
# запроса (ota_req_type_ok: размер буфера, обнуление при ошибке чтения) проверяется ЗАПУСКОМ с подменой чтения заголовка (t_req);
# обработчик — по тексту исходника (место вызова, какой заголовок читает обёртка).
run_one "OTA тип: любой тип принимается" main/ota_check.h     's/    if (!v) return false;/    return true;/' tot "тип" 7
run_one "OTA тип: имя типа без проверки окончания (octet-streamX проходит)" main/ota_check.h     "s/    return v\[n\] == '\\\\0' || v\[n\] == ';' || v\[n\] == ' ' || v\[n\] == '\\\\t';/    return true;/" tot "только точное совпадение" 1
run_one "OTA тип: регистр различается" main/ota_check.h     "s/        if (c >= 'A' \&\& c <= 'Z') c = (char)(c + ('a' - 'A'));//" tot "регистр не важен" 1
run_one "OTA тип: параметры через «;» не допускаются" main/ota_check.h     "s/ || v\[n\] == ';'//" tot "параметры после типа" 1
run_one "OTA тип: пробел после типа не допускается" main/ota_check.h     "s/ || v\[n\] == ' '//" tot "тип" 2
run_one "OTA тип: табуляция после типа не допускается" main/ota_check.h     "s/ || v\[n\] == '\\\\t'//" tot "табуляция после типа" 1
run_one "OTA тип: буфер заголовка 24 байта (обычный заголовок не влезает)" main/ota_check.h     's/#define OTA_CT_BUF 128/#define OTA_CT_BUF 24/' tot "заголовок до 127 байт" 1
run_one "OTA тип: буфер заголовка 64 байта (значение в 127 байт не влезает)" main/ota_check.h     's/#define OTA_CT_BUF 128/#define OTA_CT_BUF 64/' tot "заголовок до 127 байт" 1
run_one "OTA тип: буфер заголовка 256 байт (предел 127 байт не держится)" main/ota_check.h     's/#define OTA_CT_BUF 128/#define OTA_CT_BUF 256/' tot "значение в 128 байт" 1
run_one "OTA тип: при ошибке чтения заголовка буфер не обнуляется" main/ota_check.h     's/ct\[0\] = .\\0.;/;/' tot "при ошибке чтения заголовка" 2
run_one "OTA тип: обработчик не проверяет тип" main/ota_update.c     's/    if (!ota_req_type_ok(ota_ct_get, req)) {/    if (0) {/' tsg "OTA тип тела" 1
run_one "OTA тип: отказ другим статусом (не 415)" main/ota_update.c     's/"415 Unsupported Media Type"/"400 Bad Request"/' tsg "OTA тип тела" 1
run_one "OTA тип: заголовок читается не тот" main/ota_update.c     's/"Content-Type", buf, n)/"Content-Length", buf, n)/' tsg "OTA тип тела" 1
run_one "OTA тип: проверка после отказов по состоянию" main/ota_update.c     '/^    if (!ota_req_type_ok(ota_ct_get, req)) {$/,/^    }$/d; s/^    int g = ota_gate(s_ota_done, s_pending, ota_sta_ok());$/&\n    if (!ota_req_type_ok(ota_ct_get, req)) return ota_reject(req, "415 Unsupported Media Type", "x");/' tsg "OTA тип тела" 1
echo "МУТАЦИЙ: $total, не сработали как ожидалось: $bad"
exit "$bad"
