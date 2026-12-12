// v1.14.5: карточка «Размер истории» показывает отказ хранилища (stats.storage.error), а не прочерк или размер.
// Функция updateSystemDisplay берётся из исходника страницы и исполняется с подменёнными document и форматтерами.
// Запуск: node test/host/test_page_storage.js [путь к index.src.html] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
const a = src.indexOf('function updateSystemDisplay() {');
const b = src.indexOf('function updateStatsDisplay() {', a);
if (a < 0 || b < 0) { console.log('RED   функция updateSystemDisplay не найдена'); process.exit(1); }
const body = src.slice(a, b);

function makeEnv(stats) {
  const els = {};
  const document = { getElementById: id => (els[id] = els[id] || { textContent: '', innerHTML: '' }) };
  const window = {};
  const data = {};
  const system = { uptime_sec: 10, wifi_rssi: -50, wifi_tx_dbm: 8, ble_tx_dbm: 9, free_heap: 1000, heap_total: 2000 };
  const formatUptime = x => String(x);
  const formatBytes = x => x + ' Б';
  return { data, system, stats, window, document, formatUptime, formatBytes, els };
}

let fails = 0;
function check(cond, msg) { console.log((cond ? 'ok    ' : 'RED   ') + msg); if (!cond) fails++; }

function run(storage) {
  const env = makeEnv({ storage });
  const fn = new Function('env', 'with (env) { ' + body + '\n return updateSystemDisplay; }')(env);
  fn();
  return env.els['history-size'].textContent;
}

check(run({ ok: false, bytes: 0, points: 0, error: 'read_failed', errno: 5 }) === 'хранилище недоступно (read_failed)',
  'страница: отказ чтения истории — «хранилище недоступно (read_failed)»');
check(run({ ok: false, bytes: 0, points: 0, error: 'mount_failed', esp_err: 261 }) === 'хранилище недоступно (mount_failed)',
  'страница: хранилище не смонтировано — «хранилище недоступно (mount_failed)»');
check(run({ ok: true, bytes: 2048, points: 3, error: '' }) === '2048 Б',
  'страница: исправное хранилище — размер файла');
check(run({ ok: true, bytes: 0, points: 0, error: '' }) === '—',
  'страница: пустая история — прочерк');

process.exit(fails);
