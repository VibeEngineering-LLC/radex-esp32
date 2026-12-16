import sys
import os
import csv
import json
import math

MISSING = object()


def is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def format_value(value):
    if value is MISSING:
        return "отсутствует"
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, float):
        return repr(value)
    return str(value)


def format_ref_number(value):
    if value is None:
        return "н/д"
    if isinstance(value, float) and not math.isfinite(value):
        return "н/д"
    return f"{float(value):.6f}"


def main():
    if len(sys.argv) != 3:
        print("Использование: python3 rc15_all_check.py <csv> <json>")
        return 2

    csv_path = sys.argv[1]
    json_path = sys.argv[2]

    total = 0
    wc = 0
    wh = 0
    ts_min = None
    ts_max = None
    valid_oa = []

    with open(csv_path, "r", encoding="utf-8-sig", newline="") as csv_file:
        reader = csv.reader(csv_file)
        first_nonempty = True

        for row in reader:
            if not row or all(cell.strip() == "" for cell in row):
                continue

            if first_nonempty:
                first_nonempty = False
                if (
                    len(row) >= 4
                    and row[0].strip().lower() == "ts"
                    and row[1].strip().lower() == "oa"
                    and row[2].strip().lower() == "t10"
                    and row[3].strip().lower() == "rh"
                ):
                    continue

            while len(row) < 4:
                row.append("")

            ts = int(row[0].strip())
            oa = int(row[1].strip())
            t10_text = row[2].strip()
            rh_text = row[3].strip()

            total += 1

            if ts_min is None or ts < ts_min:
                ts_min = ts
            if ts_max is None or ts > ts_max:
                ts_max = ts

            if t10_text != "":
                wc += 1
            if rh_text != "":
                wh += 1

            if oa >= 0:
                valid_oa.append(oa)

    vn = len(valid_oa)
    ww = vn
    tfirst = ts_min
    tlast = ts_max
    rows = total

    if vn > 0:
        sum_oa = 0.0
        for value in valid_oa:
            sum_oa += float(value)
        mean = sum_oa / float(ww)

        ssq = 0.0
        for value in valid_oa:
            diff = float(value) - mean
            ssq += diff * diff

        vmin = min(valid_oa)
        vmax = max(valid_oa)
    else:
        mean = None
        ssq = None
        vmin = None
        vmax = None

    if vn > 1 and ww > 0 and ssq is not None:
        full_se = math.sqrt(ssq / ((vn - 1) * ww))
    else:
        full_se = None

    with open(json_path, "r", encoding="utf-8") as json_file:
        raw = json_file.read()
    answer = json.loads(raw[raw.index("{"):raw.rindex("<END>")] if "<END>" in raw else raw)   # обёртка стенда: тип|тело<END>rc=N

    if not isinstance(answer, dict):
        answer = {}

    errors = []

    def add_mismatch(field, answer_value, reference_value):
        errors.append(
            "НЕСООТВЕТСТВИЕ: "
            f"{field} ответ={format_value(answer_value)} "
            f"эталон={format_value(reference_value)}"
        )

    def check_exact(field, reference_value):
        answer_value = answer.get(field, MISSING)
        if reference_value is None:
            passed = answer_value is not MISSING and answer_value is None
        else:
            passed = (
                answer_value is not MISSING
                and not isinstance(answer_value, bool)
                and is_number(answer_value)
                and answer_value == reference_value
            )
        if not passed:
            add_mismatch(field, answer_value, reference_value)

    def check_tolerance(field, reference_value, tolerance):
        answer_value = answer.get(field, MISSING)
        passed = False

        if reference_value is None:
            passed = answer_value is not MISSING and answer_value is None
        elif (
            answer_value is not MISSING
            and is_number(answer_value)
            and math.isfinite(float(answer_value))
            and math.isfinite(float(reference_value))
        ):
            passed = abs(float(answer_value) - float(reference_value)) <= tolerance

        if not passed:
            add_mismatch(field, answer_value, reference_value)

    check_exact("vn", vn)
    check_exact("ww", ww)
    check_exact("tfirst", tfirst)
    check_exact("tlast", tlast)
    check_exact("wc", wc)
    check_exact("wh", wh)
    check_exact("total", total)
    check_exact("rows", rows)

    check_tolerance("mean", mean, 0.006)

    if ssq is None:
        ssq_tolerance = 0.001
    else:
        ssq_tolerance = max(0.001, abs(ssq) * 1e-6)
    check_tolerance("ssq", ssq, ssq_tolerance)

    check_tolerance("vmin", vmin, 0.006)
    check_tolerance("vmax", vmax, 0.006)

    base_name = os.path.basename(json_path)

    if base_name.endswith("_300.json"):
        max_parameter = 300
    elif base_name.endswith("_100.json"):
        max_parameter = 100
    else:
        max_parameter = 100

    points_limit = max(50, max_parameter)
    points = answer.get("points", MISSING)

    point_values = []

    if points is MISSING or not isinstance(points, list):
        add_mismatch("points", points, "список")
    else:
        if len(points) > points_limit:
            add_mismatch("len(points)", len(points), f"не более {points_limit}")

        if len(points) == 0:
            add_mismatch("points[-1].t", MISSING, tlast)
        else:
            last_point = points[-1]
            if not isinstance(last_point, dict) or "t" not in last_point:
                last_t = MISSING
            else:
                last_t = last_point.get("t")

            if (
                last_t is MISSING
                or isinstance(last_t, bool)
                or not is_number(last_t)
                or tlast is None
                or last_t != tlast
            ):
                add_mismatch("points[-1].t", last_t, tlast)

        for point in points:
            if not isinstance(point, dict):
                continue
            r_value = point.get("r")
            w_value = point.get("w")
            if (
                r_value is not None
                and is_number(r_value)
                and is_number(w_value)
                and math.isfinite(float(r_value))
                and math.isfinite(float(w_value))
            ):
                point_values.append((float(r_value), float(w_value)))

    if point_values:
        point_weight_sum = 0.0
        for r_value, w_value in point_values:
            point_weight_sum += w_value

        if point_weight_sum != 0.0:
            weighted_sum = 0.0
            for r_value, w_value in point_values:
                weighted_sum += r_value * w_value
            point_mean = weighted_sum / point_weight_sum

            point_ssq = 0.0
            for r_value, w_value in point_values:
                diff = r_value - point_mean
                point_ssq += w_value * diff * diff

            point_count = len(point_values)
            if point_count > 1 and point_weight_sum > 0.0:
                point_se = math.sqrt(
                    point_ssq / ((point_count - 1) * point_weight_sum)
                )
            else:
                point_se = None

            point_min = min(r_value for r_value, _ in point_values)
            point_max = max(r_value for r_value, _ in point_values)
        else:
            point_mean = None
            point_se = None
            point_min = None
            point_max = None
    else:
        point_mean = None
        point_se = None
        point_min = None
        point_max = None

    print(
        f"справка: {base_name} "
        f"полное mean={format_ref_number(mean)} "
        f"se={format_ref_number(full_se)} "
        f"min={format_ref_number(vmin)} "
        f"max={format_ref_number(vmax)} | "
        f"по точкам mean={format_ref_number(point_mean)} "
        f"se={format_ref_number(point_se)} "
        f"min={format_ref_number(point_min)} "
        f"max={format_ref_number(point_max)}"
    )

    for error in errors:
        print(error)

    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main())