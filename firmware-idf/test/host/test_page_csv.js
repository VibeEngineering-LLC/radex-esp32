// : вкладка «Графики» разбирает выгрузку истории (multiAddSeries) одинаково при шести и восьми колонках.
// Функция берётся из исходника страницы и исполняется с подменёнными функциями отрисовки.
// Запуск: node test/host/test_page_csv.js [путь к index.src.html] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
const a = src.indexOf('function multiAddSeries(name, csvText) {');
const b = src.indexOf('/* Пресеты привязываем один раз', a);
if (a < 0 || b < 0) { console.log('RED   функция multiAddSeries не найдена'); process.exit(1); }
const run = new Function('series', 'multiUpdateLegend', 'multiUpdateStats', 'multiRedraw', 'csv',
  src.slice(a, b) + '\nmultiAddSeries("x", csv); return series;');
const nop = () => {};
const six = 'time,radon,radon_avg,temp,hum,n\n1796497630,87.33,73.64,25.4,14,1\n1796498230,90.00,74.00,25.5,15,1\n';
const eight = 'time,radon,radon_avg,temp,hum,n,dev_time,tsrc\n1796497630,87.33,73.64,25.4,14,1,1796497601,n\n' +
  '1796498230,90.00,74.00,25.5,15,1,,j\n-000003630,80.00,70.00,25.0,10,1,,p1a2b3c4d+3630\n';
let fails = 0;
function check(cond, msg) { console.log((cond ? 'ok    ' : 'RED   ') + msg); if (!cond) fails++; }
const s6 = run([], nop, nop, nop, six)[0], s8 = run([], nop, nop, nop, eight)[0];
check(s6.error === '' && s6.points.length === 2, 'страница: шесть колонок — две точки');
check(s8.error === '' && s8.points.length === 2, 'страница: восемь колонок — две точки (относительная метка не рисуется, rc9 P3-6)');
check(s8.points.every(p => p.t > 0), 'страница: точки с отрицательной меткой не рисуются (rc9 P3-6)');
check(JSON.stringify(s8.points) === JSON.stringify(s6.points), 'страница: точки восьми колонок те же, что у шести');
process.exit(fails);
