const fs = require('fs');
const path = require('path');

const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');

function grab(name) { const i = src.indexOf('function ' + name + '('); let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) { if (src[k] === '{') d++; else if (src[k] === '}' && --d === 0) break; } return src.slice(i, k + 1); }

const names = [
  'historyWeight',
  'historyMeasurements',
  'medianStepSec',
  'measStepSec',
  'deviceSessionOf',
  'formatStepShort',
  'historyFullStats',
  'historyStepSec',
  'resultsTableData',
  'medianStepNote'
];

const body = names.map(grab).join('\n') +
  '\nhistory.full = historyFullStats(history.data);' +
  '\nreturn { rows: resultsTableData(), note: medianStepNote([]), full: history.full };';

const factory = new Function(
  'stats',
  'history',
  'document',
  'annualRange',
  'formatTestDuration',
  'pageMeanValue',
  body
);

function run(data) {
  const stats = { test: { start: 1700100000 }, assess: {} };
  const history = { points: [], total: 1000, data };
  return factory(
    stats,
    history,
    { getElementById: () => ({ textContent: '1' }) },
    () => null,
    () => '—',
    null
  );
}

function intervalRow(rows) {
  if (!Array.isArray(rows)) return [];
  return rows.find(r => r && r[0] === 'Интервал измерений') || [];
}

let fails = 0;
function check(cond, msg) {
  if (cond) {
    console.log('ok    ' + msg);
  } else {
    console.log('RED   ' + msg);
    fails++;
  }
}

const baseData = {
  vn: 1000,
  ww: 1000,
  mean: 100,
  ssq: 0,
  vmin: 100,
  vmax: 100,
  tfirst: 1700100000,
  tlast: 1700100000 + 999 * 600 + 15 * 86400,
  wc: 500,
  wh: 334,
  med: 600,
  medc: 1200,
  medh: 1800
};

const main = run(Object.assign({}, baseData));
const row = intervalRow(main.rows);

check(row[1] === '10 мин', 'радон: интервал 10 мин при дыре 15 суток');
check(row[2] === '20 мин', 'температура: свой интервал 20 мин');
check(row[3] === '30 мин', 'влажность: свой интервал 30 мин');
check(typeof main.note === 'string' && main.note.includes('10 мин'), 'подпись графика: 10 мин');

const oldData = Object.assign({}, baseData);
delete oldData.med;
delete oldData.medc;
delete oldData.medh;

const old = run(oldData);
const oldRow = intervalRow(old.rows);

check(oldRow[1] === '—', 'без медианы платы интервал не показывается');
check(old.note === '', 'без медианы платы подписи интервала нет');

console.log('test_rc15_median: ' + fails + ' fail(s)');
process.exit(fails);