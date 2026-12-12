// opt-ui W5: перерисовка «Графиков» от колеса, перетаскивания и смены размера — не чаще одного раза за кадр.
// Функция multiRedrawSoon берётся из исходника страницы и исполняется с поддельным requestAnimationFrame.
// Запуск: node test/host/test_chart_raf.js [путь к index.src.html] -> exit code = число провалов.

const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8').replace(/\r\n/g, '\n');
const a = src.indexOf('let multiRedrawPending = false;');
const b = src.indexOf('let multiPresetsBound = false;', a);
if (a < 0 || b < 0) { console.log('RED   функция multiRedrawSoon не найдена'); process.exit(1); }
const body = src.slice(a, b);

function load(withRaf) {
  const env = { redraws: 0, frames: [] };
  env.multiRedraw = () => { env.redraws++; };
  if (withRaf) env.requestAnimationFrame = (fn) => { env.frames.push(fn); return env.frames.length; };
  else env.requestAnimationFrame = undefined;
  env.soon = new Function('env', 'with (env) { ' + body + '\n return multiRedrawSoon; }')(env);
  env.frame = () => { const q = env.frames.splice(0); q.forEach(fn => fn(0)); };
  return env;
}

const cases = [];

// Проверка 1
try {
  const e = load(true);
  e.soon(); e.soon(); e.soon(); e.soon(); e.soon();
  const before = e.redraws === 0;
  e.frame();
  const after = e.redraws === 1;
  cases.push(['W5: пять событий до кадра — одна перерисовка', before && after]);
} catch (_) { cases.push(['W5: пять событий до кадра — одна перерисовка', false]); }

// Проверка 2
try {
  const e = load(true);
  e.soon(); e.frame(); e.soon(); e.frame();
  cases.push(['W5: следующее событие после кадра снова рисует', e.redraws === 2]);
} catch (_) { cases.push(['W5: следующее событие после кадра снова рисует', false]); }

// Проверка 3
try {
  const e = load(false);
  e.soon();
  cases.push(['W5: без requestAnimationFrame — перерисовка сразу', e.redraws === 1]);
} catch (_) { cases.push(['W5: без requestAnimationFrame — перерисовка сразу', false]); }

// Проверка 4
try {
  cases.push(['W5: колесо перерисовывает через кадр', /addEventListener\('wheel'[\s\S]{0,2500}?viewLocked = true;[^\n]*\n\s*multiRedrawSoon\(\);/.test(src)]);
} catch (_) { cases.push(['W5: колесо перерисовывает через кадр', false]); }

// Проверка 5
try {
  cases.push(['W5: перетаскивание перерисовывает через кадр', /lastX = e\.clientX;\n\s*multiRedrawSoon\(\);/.test(src)]);
} catch (_) { cases.push(['W5: перетаскивание перерисовывает через кадр', false]); }

// Проверка 6: смена размера проверяется поведением — блок наблюдателя исполняется
// с поддельным ResizeObserver: наблюдатель один, следит за холстом, зовёт multiRedraw сразу (не через кадр)
function runResizeBlock(canvasAlready) {
  const s = src.indexOf('  if (window.ResizeObserver');
  const e = src.indexOf('\n  }\n', s);
  if (s < 0 || e < 0) throw new Error('блок ResizeObserver не найден');
  const block = src.slice(s, e + 4);
  const cv = { id: 'multi-chart' };
  const env = { made: 0, observed: [], redraws: 0, soon: 0, cb: null };
  function FakeRO(cb) { env.made++; env.cb = cb; this.observe = (el) => { env.observed.push(el); }; }
  const scope = { window: { ResizeObserver: FakeRO }, ResizeObserver: FakeRO, multiCanvas: canvasAlready ? cv : null,
    document: { getElementById: (id) => (id === 'multi-chart' ? cv : null) },
    multiRedraw: () => { env.redraws++; }, multiRedrawSoon: () => { env.soon++; },
    requestAnimationFrame: () => { env.soon++; return 1; } };
  new Function('scope', 'with (scope) { ' + block + ' }')(scope);
  if (env.cb) env.cb([]); // смена размера: наблюдатель вызван один раз
  env.cv = cv;
  return env;
}
try {
  const a = runResizeBlock(false);
  const b = runResizeBlock(true);
  const ok = a.made === 1 && a.observed.length === 1 && a.observed[0] === a.cv && a.redraws === 1 && a.soon === 0
    && b.made === 0 && b.observed.length === 0;
  cases.push(['W5: смена размера холста — один наблюдатель на холсте, перерисовка сразу, в том же кадре', ok]);
} catch (_) { cases.push(['W5: смена размера холста — один наблюдатель на холсте, перерисовка сразу, в том же кадре', false]); }

// Проверка 7: исключение в отрисовке не запирает следующие перерисовки
try {
  const e = load(true);
  let n = 0;
  e.multiRedraw = () => { n++; if (n === 1) throw new Error('сбой отрисовки'); };
  e.soon(); try { e.frame(); } catch (_) { /* исключение кадра — как в браузере, уходит в консоль */ }
  e.soon(); e.frame();
  cases.push(['W5: исключение в отрисовке не запирает следующие перерисовки', n === 2]);
} catch (_) { cases.push(['W5: исключение в отрисовке не запирает следующие перерисовки', false]); }

let fail = 0;
for (const [name, ok] of cases) { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); }
console.log(`графики, перерисовка по кадру: провалов ${fail}`);
process.exit(fail);
