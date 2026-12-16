// таблица количественных данных — у температуры и влажности свои «Количество измерений» и «Интервал».
// Запуск: node test/host/test_results_table.js [путь к index.src.html] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
function grab(name) { const i = src.indexOf('function ' + name + '('); let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) { if (src[k] === '{') d++; else if (src[k] === '}' && --d === 0) break; } return src.slice(i, k + 1); }
const body = ['historyWeight', 'historyMeasurements', 'medianStepSec', 'measStepSec', 'deviceSessionOf', 'formatStepShort', 'historyStepSec', 'resultsTableData'].map(grab).join('\n');
const run = new Function('stats', 'history', 'document', 'annualRange', 'formatTestDuration', 'pageMeanValue', body + '\nreturn resultsTableData();');
const doc = { getElementById: () => ({ textContent: '1' }) };
/* 13 точек — прореженная выдача 4000 измерений с шагом 10 мин */
const pts = [];
for (let i = 0; i < 12; i++) pts.push({ t: 1796497630 + i * 184615, r: 80, c: i < 6 ? 25 : null, h: i % 2 ? 40 : null });
pts[11].h = null; pts.push({ t: 1796497630 + 12 * 184615, r: 80, c: 25, h: 41 });
const rows = run({ test: { start: 1796497630 }, assess: {} }, { points: pts, total: 4000, full: { w: 4000, wc: 4000, wh: 2000, med: 600, medc: 600, medh: 1200, first: 1796497630, last: 1796497630 + 3999 * 600 } }, doc, () => null, () => '—', null);
const all = run({ test: { start: 1796497630 }, assess: {} }, { points: pts.map(p => ({ t: p.t, r: 80, c: 25, h: 40 })), total: 4000, full: { w: 4000, wc: 4000, wh: 4000, med: 600, medc: 600, medh: 600, first: 1796497630, last: 1796497630 + 3999 * 600 } }, doc, () => null, () => '—', null);
let fails = 0;
function check(cond, msg) { console.log((cond ? 'ok    ' : 'RED   ') + msg); if (!cond) fails++; }
const n = rows.find(r => r[0] === 'Количество измерений'), s = rows.find(r => r[0] === 'Интервал измерений');
check(n && n[1] === '4000' && n[2] === '4000' && n[3] === '2000', 'таблица: количество — радон по total платы, температура и влажность по своим точкам');
check(s && s[1] === '10 мин' && s[2] === '10 мин' && s[3] === '20 мин', 'таблица: интервал — у каждой величины свой (по всем строкам окна)');
const m = all.find(r => r[0] === 'Количество измерений');
check(m && m[2] === '4000' && m[3] === '4000', 'таблица: величина есть во всех точках — то же число, что у радона');
const vis = src.replace(/<!--[\s\S]*?-->/g, '').replace(/\/\*[\s\S]*?\*\//g, '');
check(vis.includes('<div class="card-title">Предыдущие тесты <span') && !/Замеры|список замеров/.test(vis),
  'страница (п.10): список на вкладке «Графики» называется «Предыдущие тесты», прежнего названия в видимом тексте нет');
process.exit(fails);
