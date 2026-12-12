#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Упорядочить (и при необходимости почистить) выгрузку истории radex-esp32 (radon-history.csv) перед импортом на плату.

Зачем. Предрелизные сборки функции «Загрузить весь архив (USB)» дописывали записи архива прибора в КОНЕЦ истории, даже когда они старше хвоста, и клали
в колонки radon/radon_avg сглаженное среднее вместо сырой ОА. Прошивка v1.14.1 новые загрузки делает правильно, а уже испорченную историю
чинит слиянием при следующей загрузке архива или режимом «Заменить участок архивом»; этот скрипт — способ сделать то же самое вне платы и
убрать неверные значения.

Порядок действий на плате (сырую ОА восстановить из файла нельзя — её там нет, поэтому строки удаляются и читаются из прибора заново):
  1. Выгрузить историю: http://<плата>/api/export.csv -> radon-history.csv (копию сохранить).
  2. python fix_history_csv.py radon-history.csv fixed.csv --drop-from <с> --drop-to <по>   (границы — unix-время загруженных
     ранее строк архива; без --drop-* только упорядочивает).
  3. Загрузить fixed.csv на плату: POST /api/history/import (тело — содержимое файла; история заменяется целиком).
  4. Убедиться, что на плате прошивка v1.14.1 или новее, и нажать «Загрузить весь архив (USB)»: строки вернутся из прибора с сырой ОА, каждая на своём месте.
Строки без разбираемой положительной метки (мусор, относительные отрицательные метки) остаются рядом с предыдущей, как в прошивке;
пустые строки отбрасываются. Сортировка устойчивая: при равных метках порядок файла сохраняется.
"""
import argparse
import sys

HEADER = "time,radon,radon_avg,temp,hum,n"


def line_ts(line):
    """Метка строки: целое до первой запятой; None — строка без метки."""
    head, sep, _ = line.partition(",")
    if not sep:
        return None
    head = head.strip()
    if not head.lstrip("-").isdigit() or len(head.lstrip("-")) > 18:
        return None
    return int(head)


def main():
    ap = argparse.ArgumentParser(description="Упорядочить выгрузку истории radex-esp32")
    ap.add_argument("src", help="входной CSV (radon-history.csv)")
    ap.add_argument("dst", nargs="?", help="выходной CSV; без него — только проверка порядка (код 1, если нарушен)")
    ap.add_argument("--drop-from", type=int, default=None, help="удалить строки с меткой не раньше этой (unix, с)")
    ap.add_argument("--drop-to", type=int, default=None, help="удалить строки с меткой не позже этой (unix, с)")
    args = ap.parse_args()
    if (args.drop_from is None) != (args.drop_to is None):
        ap.error("--drop-from и --drop-to задаются вместе")
    with open(args.src, encoding="utf-8", newline="") as f:
        raw = f.read().splitlines()
    header = raw[0] if raw else HEADER
    rows = []          # (ключ, номер строки, текст)
    prev_key = -(2 ** 62)
    inversions = 0
    first_inv = 0
    last_valid = 0
    dropped = 0
    for n, text in enumerate(raw[1:], start=1):
        if not text.strip():
            continue
        ts = line_ts(text)
        if ts is not None and ts > 0:
            if last_valid and ts < last_valid:
                inversions += 1
                first_inv = first_inv or n
            last_valid = ts
            prev_key = ts
            if args.drop_from is not None and args.drop_from <= ts <= args.drop_to:
                dropped += 1
                continue
        rows.append((prev_key, n, text))
    print("строк данных: %d, обратных шагов по времени: %d%s, удалено: %d" % (
        len(rows) + dropped, inversions, " (первый на строке %d)" % first_inv if inversions else "", dropped))
    if args.dst is None:
        return 1 if inversions else 0
    rows.sort(key=lambda r: (r[0], r[1]))
    with open(args.dst, "w", encoding="utf-8", newline="") as f:
        f.write(header + "\n")
        for _, _, text in rows:
            f.write(text + "\n")
    print("записано: %s, строк данных: %d" % (args.dst, len(rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
