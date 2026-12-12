"""mutate_page.py <firmware-idf> <mutate_page.json>: порчи страницы opt-ui — каждая в копии index.src.html, счёт RED-строк своего теста."""
import json, pathlib, subprocess, sys
fw = pathlib.Path(sys.argv[1])
src = fw.joinpath("web/index.src.html").read_bytes().decode("utf-8").replace("\r\n", "\n")
tmp = pathlib.Path(__import__("tempfile").gettempdir()) / "mut_page_ui.html"   # копия вне дерева репозитория
bad = 0
M = json.load(open(sys.argv[2], encoding="utf-8"))
for name, test, old, new, exp in M:
    n = src.count(old)
    if n != 1:
        print("НЕ ПРИМЕНИЛАСЬ (%d): %s" % (n, name)); bad += 1; continue
    tmp.write_text(src.replace(old, new), encoding="utf-8")
    out = subprocess.run(["node", str(fw / "test/host" / test), str(tmp)], capture_output=True, text=True, encoding="utf-8").stdout
    red = [x for x in out.splitlines() if x.startswith("RED")] + ([] if "провалов" in out else ["RED   нет итоговой строки (тест не завершился)"])
    good = len(red) == exp
    bad += 0 if good else 1
    print("%s (%d, ожидалось %d): %s" % ("КРАСНЫЙ как ожидалось" if good else "НЕ ТО", len(red), exp, name))
    for x in red:
        print("    " + x)
print("ПОРЧ: %d, не сработали как ожидалось: %d" % (len(M), bad))
sys.exit(bad)
