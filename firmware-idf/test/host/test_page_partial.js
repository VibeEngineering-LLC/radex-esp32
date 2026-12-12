// (issue #4): отказ одного запроса главной страницы не гасит остальные поля (updateAllData).
// Функция берётся из исходника страницы и исполняется с подменёнными fetch, document и функциями отрисовки.
// Запуск: node test/host/test_page_partial.js [путь к index.src.html] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
const a = src.indexOf('async function updateAllData() {');
const b = src.indexOf('function updateDataDisplay()', a);
if (a < 0 || b < 0) { console.log('RED   функция updateAllData не найдена'); process.exit(1); }
const body = src.slice(a, b);

const OLD = { tag: 'прежние' };
function makeEnv(responses) {
  const calls = [];
  const els = { 'dev-mac': { textContent: 'прежний адрес' } };
  const env = {
    updateBusy: false, updateWants: false,
    data: OLD, system: OLD, stats: OLD, statsData: { assess: { verdict: 'прежнее' } }, haStatus: 'прежний', nmStatus: 'прежний',
    window: {},
    console: { warn() {}, error() {}, log() {} },
    document: { getElementById: id => els[id] || null, activeElement: null },
    fetch: async (url) => {
      const r = responses[url];
      if (r === 'network') throw new TypeError('Failed to fetch');
      if (typeof r === 'number') return { ok: false, status: r, json: async () => { throw new SyntaxError('Unexpected token'); } };
      return { ok: true, status: 200, json: async () => r };
    },
    renderNarodmonState: () => calls.push('narodmon'),
    applyAssess: (x) => calls.push('assess:' + x.verdict),
    updateDataDisplay: () => calls.push('data'),
    methodTick: () => calls.push('method'),
    updateSystemDisplay: () => { calls.push('system'); if (env.throwSystem) throw new Error('сбой отрисовки'); },
    updateCycleDisplay: async () => calls.push('cycle'),
    updateStatsDisplay: () => calls.push('stats'),
    updateScanDisplay: () => calls.push('scan'),
  };
  env.calls = calls;
  env.els = els;
  return env;
}
function run(env) {
  const f = new Function('env', 'with (env) { ' + body + '\n return updateAllData; }')(env);
  return f().then(() => env);
}
function all() {
  return {
    '/api/data': { radon_last: 42 }, '/api/system': { dev_mac: 'новый адрес' }, '/api/history': [],
    '/api/stats': { assess: { verdict: 'новое' }, periods: {} }, '/api/ha': { status: 'ok' },
    '/api/narodmon': { status: 'off' }, '/api/scan': { devices: [] },
  };
}

(async () => {
  const cases = [];
  const check = (name, ok) => cases.push([name, !!ok]);

  let e = await run(makeEnv(all()));
  check('все ответы есть: данные, система и статистика обновлены', e.data.radon_last === 42 && e.system.dev_mac === 'новый адрес' && e.statsData.assess.verdict === 'новое');
  check('все ответы есть: все отрисовки вызваны', ['data', 'method', 'system', 'cycle', 'stats', 'scan', 'narodmon', 'assess:новое'].every(c => e.calls.includes(c)));

  let r = all(); r['/api/stats'] = 500;
  e = await run(makeEnv(r));
  check('/api/stats ответил 500: показания обновлены', e.data.radon_last === 42 && e.calls.includes('data'));
  check('/api/stats ответил 500: система и сканирование обновлены', e.system.dev_mac === 'новый адрес' && e.calls.includes('scan'));
  check('/api/stats ответил 500: прежняя статистика не затёрта', e.stats === OLD && e.statsData.assess.verdict === 'прежнее');

  r = all(); r['/api/stats'] = { maintenance: true, hist_write: { maint: true } };
  e = await run(makeEnv(r));
  check('обслуживание раздела: статистика прежняя, признак выставлен', e.stats === OLD && e.window.__statsMaint === true);
  check('обслуживание раздела: показания обновлены', e.data.radon_last === 42 && e.calls.includes('stats'));

  /* (F11): признак обслуживания виден на странице и снимается после него */
  r = all(); r['/api/stats'] = { maintenance: true, hist_write: { maint: true } };
  const envM = makeEnv(r);
  envM.els['status-text'] = { parentNode: { appendChild(x) { envM.els[x.id] = x; } } };
  envM.document.createElement = () => ({});
  e = await run(envM);
  const mEl = e.els['stats-maint'];
  check('обслуживание раздела: на странице видна пометка', mEl && mEl.hidden === false && /обслуживан/.test(mEl.textContent));
  r['/api/stats'] = all()['/api/stats'];
  e = await run(envM);
  check('обслуживание закончилось: пометка скрыта', mEl && mEl.hidden === true);
  r = all(); r['/api/scan'] = 'network';
  e = await run(makeEnv(r));
  check('/api/scan недоступен: остальное обновлено, сканирование не рисуется', e.data.radon_last === 42 && e.calls.includes('stats') && !e.calls.includes('scan'));

  r = all(); r['/api/system'] = 503;
  e = await run(makeEnv(r));
  check('/api/system недоступен: адрес прибора не затёрт прочерком', e.els['dev-mac'].textContent === 'прежний адрес' && e.system === OLD);

  const env = makeEnv(all()); env.throwSystem = true;
  e = await run(env);
  check('сбой одной отрисовки не останавливает следующие', e.calls.includes('cycle') && e.calls.includes('stats') && e.calls.includes('scan'));

  let fail = 0;
  for (const [name, ok] of cases) { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); }
  console.log(`страница, частичный отказ: провалов ${fail}`);
  process.exit(fail);
})();
