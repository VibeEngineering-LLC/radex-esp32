#!/bin/bash
# Мутирование хост-тестов: проверяем, что каждая мутация красит тест
set -u
SRC=$(pwd)
total=0
bad=0

# Компиляция и запуск: target — имя цели, dir — рабочий каталог
build_run() {
    local target=$1
    local dir=$2
    cd "$dir" || return 99
    case "$target" in
        txr)
            gcc -std=c99 -Wall -Wextra -Imain -o /tmp/mut_bin test/host/test_xlog_rec.c -lm || return 98
            ;;
        txg)
            gcc -std=c99 -Wall -Wextra -Imain -o /tmp/mut_bin test/host/test_xlog_ring.c -lm || return 98
            ;;
        tsg)
            gcc -std=c99 -Wall -Wextra -Imain -o /tmp/mut_bin test/host/test_src_gate.c || return 98
            ;;
        tot|tgh)   # USB-вариант: test_ota_check.c / test_ota_gh.c
            local f=check; [ "$target" = tgh ] && f=gh
            gcc -std=c99 -Wall -Wextra -Imain -o /tmp/mut_bin "test/host/test_ota_$f.c" -lm || return 98
            ;;
    esac
    /tmp/mut_bin > /tmp/mut_out.txt 2>&1
    local rc=$?
    return $rc
}

# --- Базовый прогон: без мутаций всё должно быть зелёным ---
for t in ${TARGETS:-txr txg tsg}; do
    build_run "$t" "$SRC"
    rc=$?
    n=$(grep -c '^FAIL' /tmp/mut_out.txt || true)
    echo "BASE $t: rc=$rc fails=$n"
    if [ "$rc" -ne 0 ]; then
        bad=$((bad + 1))
    fi
done

# --- Цикл по мутациям ---
while IFS='|' read -r name file target marker prog; do
    # Пропуск пустых строк и комментариев
    [ -z "$name" ] && continue
    case "$name" in \#*) continue ;; esac

    total=$((total + 1))

    # Копируем исходники во временную директорию
    rm -rf /tmp/mut
    mkdir -p /tmp/mut
    cp -r "$SRC/main" "$SRC/test" "$SRC/CMakeLists.txt" /tmp/mut/

    # Применяем sed-программу к файлу
    sed -e "$prog" "/tmp/mut/$file" > /tmp/mut_new
    if cmp -s /tmp/mut_new "/tmp/mut/$file"; then
        echo "MUT $name: НЕ ПРИМЕНИЛАСЬ"
        bad=$((bad + 1))
        continue
    fi
    cp /tmp/mut_new "/tmp/mut/$file"

    # Сборка и запуск в мутированном дереве
    build_run "$target" /tmp/mut
    rc=$?
    cd "$SRC"

    if [ "$rc" -eq 98 ]; then
        echo "MUT $name: НЕ СОБРАЛАСЬ"
        bad=$((bad + 1))
        continue
    fi

    # Считаем FAIL-строки и строки с нужной меткой
    n=$(grep -c '^FAIL' /tmp/mut_out.txt || true)
    m=$(grep '^FAIL' /tmp/mut_out.txt | grep -c -F -- "$marker" || true)

    # Сбой бинарника (segfault и т.п.) — считаем красным
    if [ "$rc" -ge 128 ]; then
        n=-1
    fi

    if [ "$m" -ge 1 ] || [ "$rc" -ge 128 ]; then
        echo "MUT $name ($file, $target): КРАСНЫЙ rc=$rc fails=$n с меткой «$marker»=$m"
        # Первая FAIL-строка, содержащая метку
        grep '^FAIL' /tmp/mut_out.txt | grep -m1 -F -- "$marker" | sed 's/^/  /'
    else
        echo "MUT $name: НЕ ПОКРАСИЛА метку «$marker» (rc=$rc fails=$n)"
        bad=$((bad + 1))
    fi
done < "$SRC/${TABLE:-test/host/mutate_xlog.txt}"

echo "MUTATIONS: total=$total bad=$bad"
exit $bad
