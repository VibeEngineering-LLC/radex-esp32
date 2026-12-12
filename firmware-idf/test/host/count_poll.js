// opt-ui: счёт запросов главной страницы за 60 с по имитации часов — до и после правок W1/W3/W4.
// Запуск: node test/host/count_poll.js [путь к index.src.html]
// Исполняются настоящие updateAllData (и startMainPolling, fetchDataShared, если они есть в исходнике); проводка
// таймеров службы времени и «Диагностики» определяется по виду вызова setInterval в исходнике.

'use strict';

const fs = require('fs');
const path = require('path');

const srcPath = process.argv[2] || path.join(__dirname, '..', '..', 'web', 'index.src.html');
let src = fs.readFileSync(srcPath, 'utf8');
src = src.replace(/\r\n/g, '\n');

const a = src.indexOf('async function updateAllData() {');
if (a === -1) { console.log('функция updateAllData не найдена'); process.exit(1); }
const b = src.indexOf('function updateDataDisplay()', a);
const body = src.slice(a, b === -1 ? src.length : b);

const hasStart = body.includes('function startMainPolling()');
const hasShared = body.includes('function fetchDataShared()');
const ntpGated = src.includes('setInterval(visibleOnly(ntpRefresh), 30000)');
const ntpOnShow = /addEventListener\('visibilitychange',[^\n]*ntpRefresh\(\)/.test(src);
const diagGated = src.includes('setInterval(visibleOnly(diagTick), 3000)');

// фиксированные ответы API
const R = {
  '/api/data': { radon_last: 42 },
  '/api/stats': { assess: { verdict: 'x' }, periods: {} },
  '/api/cycle': { manual: true, minutes: 10 },
};

async function run(hidden, diag) {
  // окружение
  const docListeners = {};
  const winListeners = {};

  const env = {
    now: 0,
    log: [],
    timers: [],
    document: {
      hidden: false,
      listeners: docListeners,
      addEventListener: (evt, fn) => { (docListeners[evt] || (docListeners[evt] = [])).push(fn); },
      getElementById: () => null,
      activeElement: null,
      createElement: () => ({}),
    },
    window: {
      listeners: winListeners,
      addEventListener: (evt, fn) => { (winListeners[evt] || (winListeners[evt] = [])).push(fn); },
    },
    updateBusy: false,
    updateWants: false,
    diagTimer: null,
    data: {},
    system: {},
    stats: {},
    statsData: null,
    haStatus: '',
    nmStatus: '',
    console: { log: () => {}, warn: () => {}, error: () => {}, info: () => {} },
    renderNarodmonState: () => {},
    applyAssess: () => {},
    updateDataDisplay: () => {},
    methodTick: () => {},
    updateSystemDisplay: () => {},
    updateStatsDisplay: () => {},
    updateScanDisplay: () => {},
    journalTick: () => {},
    updateCycleDisplay: async () => { await env.fetch('/api/cycle'); },
    clearInterval: () => {},
  };

  env.fetch = (url) => {
    env.log.push({ url, t: env.now });
    return Promise.resolve({ ok: true, status: 200, json: async () => R[url] || {} });
  };

  env.setInterval = (fn, ms, phase) => {
    env.timers.push({ fn, ms, next: env.now + ms + (phase || 0) });
  };

  // загрузка настоящего кода
  const fns = new Function(
    'env',
    'with (env) { ' + body + '\n return { updateAllData, fetchDataShared: ' +
      (hasShared ? 'fetchDataShared' : 'null') + ', startMainPolling: ' +
      (hasStart ? 'startMainPolling' : 'null') + ' }; }'
  )(env);

  const gate = fn => () => { if (!env.document.hidden) fn(); };

  // 1. Общий круг
  if (fns.startMainPolling) {
    fns.startMainPolling();
  } else {
    fns.updateAllData();
    env.setInterval(fns.updateAllData, 30000);
    env.document.addEventListener('visibilitychange', () => {
      if (!env.document.hidden) fns.updateAllData();
    });
  }

  // 2. Служба времени
  const ntp = () => env.fetch('/api/ntp');
  ntp();
  env.setInterval(ntpGated ? gate(ntp) : ntp, 30000);
  if (ntpOnShow) {
    env.document.addEventListener('visibilitychange', () => {
      if (!env.document.hidden) ntp();
    });
  }

  // 3. Диагностика
  if (diag) {
    let n = 0;
    const tick = () => {
      if (hasShared) { fns.fetchDataShared(); } else { env.fetch('/api/data'); }
      n++;
      if (n % 10 === 1) env.fetch('/api/journal');
    };
    env.diagTimer = 1;
    tick();
    env.setInterval(diagGated ? gate(tick) : tick, 3000, 1500);
  }

  // 4. Промывка — стартовые запросы не считаем
  async function flush() {
    for (let i = 0; i < 20; i++) await new Promise(r => setImmediate(r));
  }
  await flush();
  env.log.length = 0;

  // 5. Перевод в скрытую вкладку
  if (hidden) {
    env.document.hidden = true;
    const vcs = docListeners['visibilitychange'] || [];
    for (const fn of vcs) fn();
  }

  // 6. Часы: 60 секунд по 1000 мс
  for (let step = 0; step < 60; step++) {
    env.now += 1000;
    for (const t of env.timers) {
      while (t.next <= env.now) {
        t.fn();
        t.next += t.ms;
      }
    }
    await flush();
  }

  // Подсчёт по адресам
  const counts = {};
  for (const entry of env.log) {
    counts[entry.url] = (counts[entry.url] || 0) + 1;
  }
  return counts;
}

(async () => {
  const da = v => v ? 'да' : 'нет';
  const sk = v => v ? 'пропуск' : 'опрос';

  console.log(
    'исходник: ' + srcPath +
    '; startMainPolling=' + da(hasStart) +
    ', fetchDataShared=' + da(hasShared) +
    ', ntp скрытой=' + sk(ntpGated) +
    ', диагностика скрытой=' + sk(diagGated)
  );

  const scenarios = [
    ['активная вкладка', false, false],
    ['скрытая вкладка', true, false],
    ['активная, открыта «Диагностика»', false, true],
    ['скрытая, открыта «Диагностика»', true, true],
  ];

  for (const [name, hid, dg] of scenarios) {
    const counts = await run(hid, dg);
    const total = Object.values(counts).reduce((s, v) => s + v, 0);
    const parts = Object.keys(counts).sort().map(k => k + '=' + counts[k]);
    console.log(name + ': ' + total + ' GET/мин (' + parts.join(', ') + ')');
  }

  process.exit(0);
})();
