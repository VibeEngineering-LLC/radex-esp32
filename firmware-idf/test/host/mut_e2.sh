#!/bin/bash
# Э2: мутационная приёмка хост-тестов. Строка test/host/mut_e2.txt: id|файл|было|стало|исходники теста (\n — перевод строки).
# Мутация «убита», если тест собрался и упал; не собрался или прошёл — провал приёмки. Запуск из корня firmware-idf в образе IDF.
set -u; W="-std=c99 -Wall -Wextra -Werror -Imain"; bad=0; n=0
while IFS='|' read -r id file from to src; do
  case "$id" in ''|'#'*) continue;; esac
  n=$((n+1)); rm -rf /tmp/m && mkdir -p /tmp/m && cp -r main test /tmp/m/
  if ! python3 -c 'import sys;p,a,b=sys.argv[1:];d=lambda s:s.replace("\\n","\n");t=open(p,encoding="utf-8").read();a=d(a);assert t.count(a)==1;open(p,"w",encoding="utf-8").write(t.replace(a,d(b)))' "/tmp/m/$file" "$from" "$to"; then
    echo "$id: ЯКОРЬ НЕ НАЙДЕН"; bad=$((bad+1)); continue; fi
  if ! (cd /tmp/m && gcc $W -o /tmp/mt $src -lm 2>/tmp/mc); then echo "$id: НЕ СОБРАЛСЯ $(head -c 200 /tmp/mc)"; bad=$((bad+1)); continue; fi
  if /tmp/mt >/tmp/mo 2>&1; then echo "$id: ВЫЖИЛА"; bad=$((bad+1))
  else echo "$id: убита, FAIL: $(grep -c '^FAIL' /tmp/mo) — $(grep -m2 '^FAIL' /tmp/mo | tr '\n' ' ')"; fi
done < test/host/mut_e2.txt
echo "мутаций: $n, не убито: $bad"; exit $bad
