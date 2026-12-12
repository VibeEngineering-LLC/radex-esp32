// opt-ui (W1–W4): общий круг опроса главной страницы — без /api/history (W1), показания до конца круга (W2),
// общий незавершённый /api/data (W4), опрос на скрытой вкладке не идёт и возобновляется сразу при возврате (W3).
// Запуск: node test/host/test_page_poll.js [путь к index.src.html] -> exit code = число провалов.

const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
const a = src.indexOf('async function updateAllData() {');
const b = src.indexOf('function updateDataDisplay()', a);
if (a < 0 || b < 0) { console.log('RED   функция updateAllData не найдена'); process.exit(1); }
const body = src.slice(a, b);

const OLD = { tag: 'прежние' };

/* Тело ответа читается один раз, как в браузере: второе чтение — TypeError. */
function bodyOnce(obj) { let used = false; return async () => { if (used) throw new TypeError('body used already'); used = true; return obj; }; }

function makeEnv(responses) {
  const env = {
    now: 0,
    log: [],
    calls: [],
    pending: {},
    timers: [],
    updateBusy: false,
    updateWants: false,
    diagTimer: null,
    data: OLD,
    drawn: [],      /* значение data на момент каждой отрисовки показаний */
    timeouts: [],
    aborted: 0,
    hung: false,
    system: OLD,
    stats: OLD,
    statsData: null,
    haStatus: '',
    nmStatus: '',
    console: { warn() {}, error() {}, log() {} },
    document: {
      hidden: false,
      activeElement: null,
      listeners: {},
      getElementById: () => null,
      createElement: () => ({}),
      addEventListener(type, fn) { (this.listeners[type] = this.listeners[type] || []).push(fn); }
    },
    window: {
      listeners: {},
      addEventListener(type, fn) { (this.listeners[type] = this.listeners[type] || []).push(fn); }
    }
  };

  env.fetch = function (url, opts) {
    env.log.push({ url, t: env.now, opts });
    const r = responses[url];
    if (r === 'hang1' && !env.hung) {   /* первый запрос не отвечает никогда; оборвать его может только сигнал abort */
      env.hung = true;
      return new Promise((res, rej) => {
        if (opts && opts.signal) opts.signal.addEventListener('abort', () => { env.aborted++; rej(new Error('AbortError')); });
      });
    }
    if (r === 'hangall') {   /* каждый запрос не отвечает никогда; оборвать может только сигнал abort */
      return new Promise((res, rej) => {
        if (opts && opts.signal) opts.signal.addEventListener('abort', () => { env.aborted++; rej(new Error('AbortError')); });
      });
    }
    if (r === 'hang1') { env.calls.push('resp:' + url); return Promise.resolve({ ok: true, status: 200, json: bodyOnce({ radon_last: 42 }) }); }
    if (r === 'manual') {
      env.pending[url] = env.pending[url] || [];
      return new Promise((res, rej) => {
        env.pending[url].push({
          resolve: () => { env.calls.push('resp:' + url); res({ ok: true, status: 200, json: bodyOnce({ radon_last: 42 }) }); },
          reject: () => { env.calls.push('resp:' + url); rej(new TypeError('Failed to fetch')); }
        });
      });
    }
    env.calls.push('resp:' + url);
    if (r === 'network') {
      return Promise.reject(new TypeError('Failed to fetch'));
    }
    if (typeof r === 'number') {
      return Promise.resolve({ ok: false, status: r, json: async () => { throw new SyntaxError('x'); } });
    }
    return Promise.resolve({ ok: true, status: 200, json: bodyOnce(r) });
  };

  env.setInterval = function (fn, ms) {
    env.timers.push({ fn, ms, next: env.now + ms });
    return env.timers.length;
  };
  env.setTimeout = function (fn, ms) { env.timeouts.push({ fn, at: env.now + ms }); return env.timeouts.length; };
  env.clearTimeout = function (id) { const t = env.timeouts[id - 1]; if (t) t.fn = null; };

  env.renderNarodmonState = () => { env.calls.push('narodmon'); };
  env.applyAssess = () => { env.calls.push('assess'); };
  env.updateDataDisplay = () => { env.calls.push('data'); env.drawn.push(env.data); };
  env.methodTick = () => { env.calls.push('method'); };
  env.updateSystemDisplay = () => { env.calls.push('system'); };
  env.updateStatsDisplay = () => { env.calls.push('stats'); };
  env.updateScanDisplay = () => { env.calls.push('scan'); };
  env.journalTick = (f) => { env.calls.push('journal:' + f); };
  env.updateCycleDisplay = async () => { env.calls.push('cycle'); await env.fetch('/api/cycle'); };

  return env;
}

function load(env) {
  return new Function('env', 'with (env) { ' + body + '\n return { updateAllData, fetchDataShared, visibleOnly, startMainPolling }; }')(env);
}

async function flush() { for (let i = 0; i < 20; i++) await new Promise(r => setImmediate(r)); }

async function advance(env, ms) {
  const end = env.now + ms;
  while (env.now < end) {
    env.now += 1000;
    for (const t of env.timers) while (t.next <= env.now) { t.fn(); t.next += t.ms; }
    for (const t of env.timeouts) if (t.fn && t.at <= env.now) { const fn = t.fn; t.fn = null; fn(); }
    await flush();
  }
}

function fire(target, type, ev) { for (const fn of (target.listeners[type] || [])) fn(ev || {}); }

const urls = env => env.log.map(x => x.url);
const count = (env, url) => env.log.filter(x => x.url === url).length;

function all() {
  return {
    '/api/data': { radon_last: 42 },
    '/api/system': { dev_mac: 'x' },
    '/api/stats': { assess: { verdict: 'новое' }, periods: {} },
    '/api/ha': { status: 'ok' },
    '/api/narodmon': { status: 'off' },
    '/api/scan': { devices: [] },
    '/api/cycle': { manual: true, minutes: 10 }
  };
}

const cases = [];
function check(name, ok) { cases.push([name, !!ok]); }

/* Зависший Promise (лишний запрос, на который никто не ответил) остановил бы сценарий молча: node выходит с кодом 0
   без единой строки. Такой исход — провал, а не зелёный прогон. */
process.on('beforeExit', () => { console.log('RED   тест не дошёл до конца (зависший Promise)'); process.exit(1); });
(async () => {
  // W1: круг не запрашивает /api/history
  try {
    const env = makeEnv(all());
    const f = load(env);
    await f.updateAllData();
    await flush();
    check('W1: круг не запрашивает /api/history', !urls(env).includes('/api/history'));
  } catch (e) { check('W1: круг не запрашивает /api/history', false); }

  // W1: остальные адреса круга — в прежнем порядке
  try {
    const env = makeEnv(all());
    const f = load(env);
    await f.updateAllData();
    await flush();
    const filtered = urls(env).filter(u => u !== '/api/history' && u !== '/api/cycle');
    check('W1: остальные адреса круга — в прежнем порядке', JSON.stringify(filtered) === JSON.stringify(['/api/data', '/api/system', '/api/stats', '/api/ha', '/api/narodmon', '/api/scan']));
  } catch (e) { check('W1: остальные адреса круга — в прежнем порядке', false); }

  // W2: показания нарисованы до ответа /api/system + W2: перерисованы после /api/stats
  try {
    const r = all(); r['/api/system'] = 'manual';
    const env = makeEnv(r);
    const f = load(env);
    const p = f.updateAllData();
    await flush();
    const ok3 = env.calls.includes('data') && env.data.radon_last === 42 && !env.calls.includes('resp:/api/system');
    const early = env.drawn.slice();   /* что было на экране при ранней отрисовке */
    env.pending['/api/system'][0].resolve();
    await p;
    await flush();
    const ok4 = env.calls.lastIndexOf('data') > env.calls.indexOf('resp:/api/stats') && env.calls.indexOf('resp:/api/stats') >= 0;
    check('W2: показания нарисованы до ответа /api/system', ok3);
    check('W2: в конце круга показания перерисованы после ответа /api/stats', ok4);
    check('W2: ранняя отрисовка — уже по свежим показаниям', early.every(d => d !== OLD && d.radon_last === 42));
  } catch (e) {
    check('W2: показания нарисованы до ответа /api/system', false);
    check('W2: в конце круга показания перерисованы после ответа /api/stats', false);
    check('W2: ранняя отрисовка — уже по свежим показаниям', false);
  }

  // W2: отказ /api/data — ранней отрисовки нет, прежние показания
  try {
    const r = all(); r['/api/data'] = 503;
    const env = makeEnv(r);
    const f = load(env);
    await f.updateAllData();
    await flush();
    const respSystem = env.calls.indexOf('resp:/api/system');
    /* ранняя отрисовка = 'data' до ответа /api/system; поздняя (в конце круга) этой проверкой не судится */
    check('W2: отказ /api/data — ранней отрисовки нет, прежние показания', env.data === OLD && respSystem >= 0 && !env.calls.slice(0, respSystem).includes('data'));
  } catch (e) { check('W2: отказ /api/data — ранней отрисовки нет, прежние показания', false); }

  // W4: два перекрывающихся вызова — один запрос к плате
  try {
    const r = all(); r['/api/data'] = 'manual';
    const env = makeEnv(r);
    const f = load(env);
    const p1 = f.fetchDataShared(), p2 = f.fetchDataShared();
    const cnt = count(env, '/api/data');
    env.pending['/api/data'].forEach(x => x.resolve());   /* все: лишний запрос не должен подвесить тест */
    const [x1, x2] = await Promise.all([p1, p2]);
    const j1 = await x1.json(), j2 = await x2.json();
    check('W4: два перекрывающихся вызова — один запрос к плате', cnt === 1 && j1.radon_last === 42 && j2.radon_last === 42);
  } catch (e) { check('W4: два перекрывающихся вызова — один запрос к плате', false); }

  // W4: после ответа следующий вызов идёт к плате заново
  try {
    const env = makeEnv(all());
    const f = load(env);
    await f.fetchDataShared();
    await flush();
    await f.fetchDataShared();
    await flush();
    check('W4: после ответа следующий вызов идёт к плате заново', count(env, '/api/data') === 2);
  } catch (e) { check('W4: после ответа следующий вызов идёт к плате заново', false); }

  // W4: отказ сети — оба вызова получают отказ одним запросом
  try {
    const r = all(); r['/api/data'] = 'manual';
    const env = makeEnv(r);
    const f = load(env);
    const p1 = f.fetchDataShared(), p2 = f.fetchDataShared();
    env.pending['/api/data'].forEach(x => x.reject());
    const results = await Promise.allSettled([p1, p2]);
    const one = count(env, '/api/data') === 1;
    await flush();
    f.fetchDataShared().catch(() => {});   /* после отказа ссылка сброшена: новый вызов — новый запрос, не прежний отказ */
    check('W4: отказ сети — оба вызова получают отказ одним запросом, следующий идёт заново', results.every(x => x.status === 'rejected') && one && count(env, '/api/data') === 2);
  } catch (e) { check('W4: отказ сети — оба вызова получают отказ одним запросом, следующий идёт заново', false); }

  // W4: круг берёт /api/data из уже идущего запроса
  try {
    const r = all(); r['/api/data'] = 'manual';
    const env = makeEnv(r);
    const f = load(env);
    const p0 = f.fetchDataShared();
    const p = f.updateAllData();
    await flush();
    env.pending['/api/data'].forEach(x => x.resolve());   /* все: лишний запрос не должен подвесить тест */
    await p0;
    await p;
    await flush();
    check('W4: круг берёт /api/data из уже идущего запроса', count(env, '/api/data') === 1 && env.data.radon_last === 42);
  } catch (e) { check('W4: круг берёт /api/data из уже идущего запроса', false); }

  // W4: «Диагностика» берёт /api/data через общий запрос
  try {
    check('W4: «Диагностика» берёт /api/data через общий запрос', /async function diagTick\([^)]*\)\s*\{[\s\S]{0,200}?await fetchDataShared\(\)/.test(src));
  } catch (e) { check('W4: «Диагностика» берёт /api/data через общий запрос', false); }

  // W3: на скрытой вкладке за 60 с — ни одного запроса
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.log.length = 0;
    env.document.hidden = true;
    fire(env.document, 'visibilitychange');
    await advance(env, 60000);
    check('W3: на скрытой вкладке за 60 с — ни одного запроса', env.log.length === 0);
  } catch (e) { check('W3: на скрытой вкладке за 60 с — ни одного запроса', false); }

  // W3: на активной вкладке за 60 с — два плановых круга
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.log.length = 0;
    await advance(env, 60000);
    check('W3: на активной вкладке за 60 с — два плановых круга', count(env, '/api/data') === 2);
  } catch (e) { check('W3: на активной вкладке за 60 с — два плановых круга', false); }

  // W3: возврат на вкладку — круг сразу, без ожидания таймера
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.log.length = 0;
    env.document.hidden = true;
    fire(env.document, 'visibilitychange');
    await advance(env, 60000);
    env.log.length = 0;
    const t0 = env.now;
    env.document.hidden = false;
    fire(env.document, 'visibilitychange');
    await flush();
    check('W3: возврат на вкладку — круг сразу, без ожидания таймера', count(env, '/api/data') === 1 && env.log.every(x => x.t === t0));
  } catch (e) { check('W3: возврат на вкладку — круг сразу, без ожидания таймера', false); }

  // W3: возврат на вкладку с открытой «Диагностикой» — журнал сразу
  try {
    const env = makeEnv(all());
    env.diagTimer = 1;
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.document.hidden = true;
    fire(env.document, 'visibilitychange');
    env.document.hidden = false;
    fire(env.document, 'visibilitychange');
    await flush();
    check('W3: возврат на вкладку с открытой «Диагностикой» — журнал сразу', env.calls.includes('journal:true'));
  } catch (e) { check('W3: возврат на вкладку с открытой «Диагностикой» — журнал сразу', false); }

  // W3: восстановление из bfcache — круг сразу
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.log.length = 0;
    fire(env.window, 'pageshow', { persisted: true });
    await flush();
    check('W3: восстановление из bfcache — круг сразу', count(env, '/api/data') === 1);
  } catch (e) { check('W3: восстановление из bfcache — круг сразу', false); }

  // W3: таймер «Диагностики» пропускает тики скрытой вкладки
  try {
    check('W3: таймер «Диагностики» пропускает тики скрытой вкладки', src.includes('setInterval(visibleOnly(diagTick), 3000)'));
  } catch (e) { check('W3: таймер «Диагностики» пропускает тики скрытой вкладки', false); }

  // W3: таймер службы времени пропускает тики скрытой вкладки
  try {
    check('W3: таймер службы времени пропускает тики скрытой вкладки', src.includes('setInterval(visibleOnly(ntpRefresh), 30000)'));
  } catch (e) { check('W3: таймер службы времени пропускает тики скрытой вкладки', false); }

  // W3: служба времени обновляется при возврате на вкладку
  try {
    /* строка исполняется — при уходе со вкладки служба времени не опрашивается, при возврате — сразу */
    const line = src.match(/^.*addEventListener\('visibilitychange',[^\n]*ntpRefresh\(\)[^\n]*$/m)[0];
    let n = 0; const doc = { hidden: true, l: [], addEventListener(t, fn) { if (t === 'visibilitychange') this.l.push(fn); } };
    new Function('document', 'ntpRefresh', line)(doc, () => { n++; });
    doc.l.forEach(fn => fn()); const atHide = n; doc.hidden = false; doc.l.forEach(fn => fn());
    check('W3: служба времени обновляется при возврате на вкладку', doc.l.length === 1 && atHide === 0 && n === 1);
  } catch (e) { check('W3: служба времени обновляется при возврате на вкладку', false); }

  // W3: страница запускает опрос через startMainPolling
  try {
    check('W3: страница запускает опрос через startMainPolling', src.includes('startMainPolling();'));
  } catch (e) { check('W3: страница запускает опрос через startMainPolling', false); }

  // первый /api/data повис, следующие отвечают — через 10 с отказ, круг завершается, следующий идёт заново
  try {
    const r = all(); r['/api/data'] = 'hang1';
    const env = makeEnv(r);
    const f = load(env);
    let first = 'pending', done = false;
    f.fetchDataShared().then(() => { first = 'ok'; }, () => { first = 'rejected'; });
    f.updateAllData().then(() => { done = true; });
    await advance(env, 9000);
    const early = first === 'pending';   /* до 10 с отказа нет; общий ли запрос у круга — судят проверки W4 */
    await advance(env, 1000);
    const late = first === 'rejected' && done && count(env, '/api/system') === 1 && env.aborted === 1;
    /* сброс ссылки после отказа (следующий вызов — новый запрос) судит проверка W4 «отказ сети» — тот же путь done */
    check('П-1: повисший /api/data обрывается через 10 с (abort), круг завершается', early && late);
  } catch (e) { check('П-1: повисший /api/data обрывается через 10 с (abort), круг завершается', false); }

  // W2: момент ответа /api/data отмечен в круге
  try {
    const env = makeEnv(all());
    const f = load(env);
    await f.updateAllData();
    await flush();
    check('W2: момент ответа /api/data отмечен в круге', typeof env.window.__dataFetchedAt === 'number');
  } catch (e) { check('W2: момент ответа /api/data отмечен в круге', false); }

  // W4: общий запрос /api/data идёт мимо кэша браузера
  try {
    const env = makeEnv(all());
    const f = load(env);
    await f.updateAllData();
    await flush();
    const d = env.log.filter(x => x.url === '/api/data');
    check('W4: общий запрос /api/data — cache: no-store', d.length >= 1 && d.every(x => x.opts && x.opts.cache === 'no-store'));
  } catch (e) { check('W4: общий запрос /api/data — cache: no-store', false); }

  // W3: обычный показ страницы (не из bfcache) — без лишнего круга
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.log.length = 0;
    fire(env.window, 'pageshow', { persisted: false });
    await flush();
    check('W3: обычный показ страницы (не из bfcache) — без лишнего круга', count(env, '/api/data') === 0);
  } catch (e) { check('W3: обычный показ страницы (не из bfcache) — без лишнего круга', false); }

  // W3: возврат на вкладку без открытой «Диагностики» — журнал не запрашивается
  try {
    const env = makeEnv(all());
    const f = load(env);
    f.startMainPolling();
    await flush();
    env.document.hidden = true;
    fire(env.document, 'visibilitychange');
    env.document.hidden = false;
    fire(env.document, 'visibilitychange');
    await flush();
    check('W3: возврат на вкладку без «Диагностики» — журнал не запрашивается', !env.calls.some(c => c.startsWith('journal:')));
  } catch (e) { check('W3: возврат на вкладку без «Диагностики» — журнал не запрашивается', false); }
  // П-1: после отказа по таймауту ссылка сброшена — следующий вызов идёт к плате и получает ответ
  try {
    const r = all(); r['/api/data'] = 'hang1'; const env = makeEnv(r); const f = load(env);
    let first = 'pending'; f.fetchDataShared().then(() => { first = 'ok'; }, () => { first = 'rejected'; });
    await advance(env, 10000);
    const j = await (await f.fetchDataShared()).json();
    check('П-1: после отказа по таймауту ссылка сброшена — следующий вызов идёт к плате и получает ответ', first === 'rejected' && count(env, '/api/data') === 2 && j.radon_last === 42);
  } catch (e) { check('П-1: после отказа по таймауту ссылка сброшена — следующий вызов идёт к плате и получает ответ', false); }

  // П-1: браузер без AbortController — отказ через 10 с, без исключения, следующий вызов идёт заново
  try {
    const r = all(); r['/api/data'] = 'hang1'; const env = makeEnv(r); env.AbortController = undefined; const f = load(env);
    // собственное свойство окружения: with находит его раньше глобального AbortController node
    let first = 'pending'; f.fetchDataShared().then(() => { first = 'ok'; }, () => { first = 'rejected'; });
    await advance(env, 9000); const early = first === 'pending';
    await advance(env, 1000); const late = first === 'rejected';
    const noSignal = env.log.every(x => !(x.opts && x.opts.signal));
    const j = await (await f.fetchDataShared()).json();
    check('П-1: браузер без AbortController — отказ через 10 с, без исключения, следующий вызов идёт заново', early && late && noSignal && env.aborted === 0 && count(env, '/api/data') === 2 && j.radon_last === 42);
  } catch (e) { check('П-1: браузер без AbortController — отказ через 10 с, без исключения, следующий вызов идёт заново', false); }

  // после ответа таймер снят — через 10 с ответивший запрос не обрывается
  try {
    const env = makeEnv(all()); const sigs = []; const of = env.fetch;
    env.fetch = (u, o) => { if (o && o.signal) sigs.push(o.signal); return of(u, o); };
    const f = load(env); await f.fetchDataShared(); await flush(); await advance(env, 11000);
    check('П-1: после ответа таймер снят — через 10 с ответивший запрос не обрывается', sigs.length === 1 && !sigs[0].aborted);
  } catch (e) { check('П-1: после ответа таймер снят — через 10 с ответивший запрос не обрывается', false); }

  // Н-2: повисший запрос старше 2,5 с — следующий вызов идёт заново, прежний обрывается, его ожидающие получают новый ответ
  try {
    const r = all(); r['/api/data'] = 'hang1'; const env = makeEnv(r); const f = load(env);
    let first = null; f.fetchDataShared().then(async x => { first = (await x.json()).radon_last; }, () => { first = 'rejected'; });
    await advance(env, 3000);
    let j1 = null; f.fetchDataShared().then(async x => { j1 = await x.json(); }, () => { j1 = 'rejected'; }); await flush();   /* без await: при порче тест не виснет */
    check('Н-2: повисший запрос старше 2,5 с — следующий вызов идёт заново, прежний обрывается, его ожидающие получают новый ответ', count(env, '/api/data') === 2 && env.aborted === 1 && j1 && j1.radon_last === 42 && first === 42 && env.now === 3000);
  } catch (e) { check('Н-2: повисший запрос старше 2,5 с — следующий вызов идёт заново, прежний обрывается, его ожидающие получают новый ответ', false); }

  // Н-2: браузер без AbortController — ожидающие повисшего запроса тоже получают ответ нового
  try {
    const r = all(); r['/api/data'] = 'hang1'; const env = makeEnv(r); env.AbortController = undefined; const f = load(env);
    let first = null; f.fetchDataShared().then(async x => { first = (await x.json()).radon_last; }, () => { first = 'rejected'; });
    await advance(env, 3000);
    let j1 = null; f.fetchDataShared().then(async x => { j1 = await x.json(); }, () => { j1 = 'rejected'; }); await flush();   /* без await: при порче тест не виснет */
    check('Н-2: браузер без AbortController — ожидающие повисшего запроса тоже получают ответ нового', count(env, '/api/data') === 2 && env.aborted === 0 && j1 && j1.radon_last === 42 && first === 42 && env.now === 3000);
  } catch (e) { check('Н-2: браузер без AbortController — ожидающие повисшего запроса тоже получают ответ нового', false); }

  // Н-2: вызов через 2 с после начала идущего запроса — тот же запрос, двойных нет
  try {
    const r = all(); r['/api/data'] = 'manual'; const env = makeEnv(r); const f = load(env);
    const p0 = f.fetchDataShared(); await advance(env, 2000); const p1 = f.fetchDataShared();
    const one = count(env, '/api/data') === 1;
    env.pending['/api/data'].forEach(x => x.resolve()); // все: лишний запрос не должен подвесить тест
    const [a, b] = await Promise.all([p0, p1]);
    check('Н-2: вызов через 2 с после начала идущего запроса — тот же запрос, двойных нет', one && p0 === p1 && (await a.json()).radon_last === 42);
  } catch (e) { check('Н-2: вызов через 2 с после начала идущего запроса — тот же запрос, двойных нет', false); }

  // Н-2: все запросы виснут — ожидающий получает отказ не позже 10 с от своего вызова, в полёте не больше одного
  try {
    const r = all(); r['/api/data'] = 'hangall'; const env = makeEnv(r); const f = load(env);
    let first = 'pending'; let at = -1;
    f.fetchDataShared().then(() => { first = 'ok'; }, () => { first = 'rejected'; at = env.now; });
    for (let i = 0; i < 3; i++) { await advance(env, 3000); f.fetchDataShared().catch(() => {}); await flush(); }
    const live = count(env, '/api/data') - env.aborted;
    await advance(env, 1000);
    await advance(env, 20000); // довести остальные до таймаута, чтобы тест не завис
    check('Н-2: все запросы виснут — ожидающий получает отказ не позже 10 с от своего вызова, в полёте не больше одного', first === 'rejected' && at === 10000 && live === 1 && count(env, '/api/data') === 4);
  } catch (e) { check('Н-2: все запросы виснут — ожидающий получает отказ не позже 10 с от своего вызова, в полёте не больше одного', false); }
  // Вывод результатов и код выхода
  let fail = 0;
  for (const [name, ok] of cases) { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); }
  console.log(`страница, опрос: провалов ${fail}`);
  process.exit(fail);
})();
