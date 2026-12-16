const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
function grab(name, isAsync) {
  let i = src.indexOf('function ' + name + '(');
  if (i < 0) return 'function ' + name + '() { return \'\'; }';
  let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) {
    if (src[k] === '{') d++;
    else if (src[k] === '}' && --d === 0) break;
  }
  return (isAsync ? 'async ' : '') + src.slice(i, k + 1);
}
let fails = 0;
function check(c, m) { console.log((c ? 'ok    ' : 'RED   ') + m); if (!c) fails++; }

const T0 = 1700100000;
const SIZES = [1000, 129540];
const KINDS = ['alt', 'spike', 'trend'];
const BAD = {};
function badFn() { return BAD; }

function call(fn) {
  const args = Array.prototype.slice.call(arguments, 1);
  try { return { ok: true, val: fn.apply(null, args) }; }
  catch (e) { return { ok: false, val: null }; }
}
function isNum(x) { return typeof x === 'number' && isFinite(x); }
function relDiff(a, b) {
  if (a === b) return 0;
  if (b === 0) return Infinity;
  return Math.abs(a - b) / Math.abs(b);
}
function relClose(a, b, tol) {
  return isNum(a) && isNum(b) && relDiff(a, b) <= tol;
}

function makeRows(kind, n) {
  const a = new Array(n);
  for (let i = 0; i < n; i++) {
    if (kind === 'alt') {
      a[i] = (i % 2 === 0) ? 100 : 300;
    } else if (kind === 'spike') {
      a[i] = 100;
      if (i === n / 2) a[i] = 5000;
      if (i === Math.floor(n / 3)) a[i] = 7;
    } else {
      a[i] = 50 + Math.floor((i % 4000) / 4);
    }
  }
  return a;
}

function ref(rows) {
  const n = rows.length;
  if (!n) return { rows: 0, w: 0, mean: null, ssq: null, min: null, max: null };
  let sum = 0, min = Infinity, max = -Infinity;
  for (let i = 0; i < n; i++) {
    const x = rows[i];
    sum += x;
    if (x < min) min = x;
    if (x > max) max = x;
  }
  const mean = sum / n;
  let ssq = 0;
  for (let i = 0; i < n; i++) {
    const d = rows[i] - mean;
    ssq += d * d;
  }
  return { rows: n, w: n, mean: mean, ssq: ssq, min: min, max: max };
}

function makeStat(r, first, last) {
  return {
    rows: r.rows, w: r.w, mean: r.mean, ssq: r.ssq,
    min: r.min, max: r.max, first: first, last: last
  };
}

function pointsOf(vals, withW) {
  const out = new Array(vals.length);
  for (let i = 0; i < vals.length; i++) {
    out[i] = withW
      ? { t: T0 + 600 * i, r: vals[i], w: 1 }
      : { t: T0 + 600 * i, r: vals[i] };
  }
  return out;
}

function sameStatExact(a, b) {
  return !!a && !!b && typeof a === 'object' && typeof b === 'object' &&
    a.rows === b.rows && a.w === b.w && a.mean === b.mean &&
    a.ssq === b.ssq && a.min === b.min && a.max === b.max &&
    a.first === b.first && a.last === b.last;
}

const rowsMap = {};
const refsMap = {};
for (const n of SIZES) {
  for (const kind of KINDS) {
    const key = kind + ':' + n;
    rowsMap[key] = makeRows(kind, n);
    refsMap[key] = ref(rowsMap[key]);
  }
}

let pure;
try {
  pure = new Function([
    grab('historyWeight'),
    grab('historyFullStats'),
    grab('historyStatErr'),
    grab('historyStepSec'),
    grab('historyStatsOfPoints'),
    grab('historyStatCombine'),
    grab('historyMeanOf'),
    'return {historyWeight: historyWeight, historyFullStats: historyFullStats, historyStatErr: historyStatErr, historyStepSec: historyStepSec, historyStatsOfPoints: historyStatsOfPoints, historyStatCombine: historyStatCombine, historyMeanOf: historyMeanOf};'
  ].join('\n'))();
} catch (e) {
  pure = {
    historyWeight: badFn,
    historyFullStats: badFn,
    historyStatErr: badFn,
    historyStepSec: badFn,
    historyStatsOfPoints: badFn,
    historyStatCombine: badFn,
    historyMeanOf: badFn
  };
}

for (const n of SIZES) {
  for (const kind of KINDS) {
    const key = kind + ':' + n;
    const r = refsMap[key];
    const wc = 321, wh = 654.5;
    const raw = {
      vn: r.rows, ww: r.w, mean: r.mean, ssq: r.ssq,
      vmin: r.min, vmax: r.max,
      tfirst: T0, tlast: T0 + 600 * (n - 1),
      wc: wc, wh: wh
    };
    const res = call(pure.historyFullStats, raw);
    const v = res.val;
    const ok = res.ok && v && typeof v === 'object' &&
      v.rows === r.rows && v.w === r.w && v.mean === r.mean &&
      v.ssq === r.ssq && v.min === r.min && v.max === r.max &&
      v.first === T0 && v.last === T0 + 600 * (n - 1) &&
      v.wc === wc && v.wh === wh;
    check(ok, 'historyFullStats: поля совпадают для ряда ' + kind + ', n=' + n);
  }
}

{
  const r0 = refsMap['alt:1000'];
  const raw0 = {
    vn: r0.rows, ww: r0.w, mean: r0.mean, ssq: r0.ssq,
    vmin: r0.min, vmax: r0.max,
    tfirst: T0, tlast: T0 + 600 * 999,
    wc: 321, wh: 654.5
  };
  const noSsq = {
    vn: raw0.vn, ww: raw0.ww, mean: raw0.mean,
    vmin: raw0.vmin, vmax: raw0.vmax,
    tfirst: raw0.tfirst, tlast: raw0.tlast,
    wc: raw0.wc, wh: raw0.wh
  };
  let res = call(pure.historyFullStats, noSsq);
  check(res.ok && res.val === null, 'historyFullStats: без поля ssq возвращает null');
  res = call(pure.historyFullStats, null);
  check(res.ok && res.val === null, 'historyFullStats: null на входе возвращает null');
  const zeroW = Object.assign({}, raw0, { ww: 0 });
  res = call(pure.historyFullStats, zeroW);
  check(res.ok && res.val === null, 'historyFullStats: ww=0 возвращает null');
}

for (const n of SIZES) {
  for (const kind of KINDS) {
    const key = kind + ':' + n;
    const r = refsMap[key];
    const full = makeStat(r, T0, T0 + 600 * (n - 1));
    const expected = Math.sqrt(r.ssq / ((n - 1) * n)) / r.mean;
    const res = call(pure.historyStatErr, full);
    check(res.ok && relClose(res.val, expected, 1e-12),
      'historyStatErr: относительная ошибка совпадает для ряда ' + kind + ', n=' + n);
  }
}

{
  const one = {
    rows: 1, w: 1, mean: 100, ssq: 0,
    min: 100, max: 100, first: T0, last: T0
  };
  let res = call(pure.historyStatErr, one);
  check(res.ok && res.val === 0, 'historyStatErr: для rows=1 возвращает 0');
  res = call(pure.historyStatErr, null);
  check(res.ok && res.val === 0, 'historyStatErr: для null возвращает 0');
}

{
  const n = 1000;
  const fullVals = rowsMap['alt:1000'];
  const fullRef = refsMap['alt:1000'];
  const thinIdx = [];
  for (let i = 0; i < n; i += 11) thinIdx.push(i);
  if (thinIdx[thinIdx.length - 1] !== n - 1) thinIdx.push(n - 1);
  const thinVals = thinIdx.map(function(i) { return fullVals[i]; });
  const thinRef = ref(thinVals);
  const fullErr = Math.sqrt(fullRef.ssq / ((fullRef.rows - 1) * fullRef.rows)) / fullRef.mean;
  const thinErr = Math.sqrt(thinRef.ssq / ((thinRef.rows - 1) * thinRef.rows)) / thinRef.mean;
  const dist = Math.abs(thinErr - fullErr) / Math.abs(fullErr);
  check(dist > 0.05, 'Прореживание ряда alt заметно искажает оценку ошибки (более 5%)');
}

for (const n of SIZES) {
  for (const kind of KINDS) {
    const key = kind + ':' + n;
    const r = refsMap[key];
    const pts = pointsOf(rowsMap[key], false);
    const res = call(pure.historyStatsOfPoints, pts);
    const v = res.val;
    const ok = res.ok && v && typeof v === 'object' &&
      v.rows === r.rows &&
      v.first === T0 &&
      v.last === T0 + 600 * (n - 1) &&
      relClose(v.mean, r.mean, 1e-9) &&
      relClose(v.min, r.min, 1e-9) &&
      relClose(v.max, r.max, 1e-9) &&
      relClose(v.ssq, r.ssq, 1e-9);
    check(ok, 'historyStatsOfPoints: совпадает с эталоном для ряда ' + kind + ', n=' + n);
  }
}

{
  let res = call(pure.historyStatsOfPoints, []);
  check(res.ok && res.val === null, 'historyStatsOfPoints: пустой массив возвращает null');
  res = call(pure.historyStatsOfPoints, [{ t: T0, r: null }]);
  check(res.ok && res.val === null, 'historyStatsOfPoints: точка с r=null возвращает null');
}

{
  const vals = rowsMap['trend:1000'];
  const pts = pointsOf(vals, false);
  const aRes = call(pure.historyStatsOfPoints, pts.slice(0, 500));
  const bRes = call(pure.historyStatsOfPoints, pts.slice(500));
  let combRes = { ok: false, val: null };
  if (aRes.ok && bRes.ok && aRes.val && bRes.val) {
    combRes = call(pure.historyStatCombine, [aRes.val, bRes.val]);
  }
  const r = ref(vals);
  const v = combRes.val;
  const ok = combRes.ok && v && typeof v === 'object' &&
    v.rows === r.rows &&
    v.min === r.min && v.max === r.max &&
    v.first === T0 && v.last === T0 + 600 * 999 &&
    relClose(v.mean, r.mean, 1e-9) &&
    relClose(v.ssq, r.ssq, 1e-9);
  check(ok, 'historyStatCombine: объединение половин trend совпадает с полным эталоном');
  let res = call(pure.historyStatCombine, []);
  check(res.ok && res.val === null, 'historyStatCombine: пустой список возвращает null');
  res = call(pure.historyStatCombine, [aRes.val, null]);
  check(res.ok && res.val === null, 'historyStatCombine: список с null возвращает null');
}

{
  const r = refsMap['alt:1000'];
  const full = makeStat(r, T0, T0 + 600 * 999);
  let res = call(pure.historyStepSec, { med: 600 }, 'med');
  check(res.ok && res.val === 600, 'historyStepSec: медиана платы возвращается как есть');
  res = call(pure.historyStepSec, null, 'med');
  check(res.ok && res.val === 0, 'historyStepSec: для null возвращает 0');
  res = call(pure.historyStepSec, full, 'medc');
  check(res.ok && res.val === 0, 'historyStepSec: без медианы платы — 0');
}

{
  const pts = pointsOf(rowsMap['alt:1000'], false);
  let res = call(pure.historyMeanOf, pts, undefined);
  check(res.ok && res.val === null, 'historyMeanOf: undefined возвращает null');
  res = call(pure.historyMeanOf, pts, NaN);
  check(res.ok && res.val === null, 'historyMeanOf: NaN возвращает null');
  res = call(pure.historyMeanOf, pts, null);
  check(res.ok && res.val === null, 'historyMeanOf: null возвращает null');
  res = call(pure.historyMeanOf, pts, 200);
  check(res.ok && res.val === 200, 'historyMeanOf: число 200 возвращает 200');
}

{
  const altVals = rowsMap['alt:1000'];
  const allPoints = pointsOf(altVals, false);
  const fullRes = call(pure.historyStatsOfPoints, allPoints);
  const full = fullRes.ok ? fullRes.val : null;

  const thinIdx = [];
  for (let i = 0; i < 1000; i += 11) thinIdx.push(i);
  if (thinIdx[thinIdx.length - 1] !== 999) thinIdx.push(999);
  const thinPoints = thinIdx.map(function(i) {
    return { t: T0 + 600 * i, r: altVals[i], w: 1 };
  });

  const geom = {
    leftMargin: 10, rightMargin: 10, topMargin: 10, bottomMargin: 10,
    width: 500, height: 300, minVal: 0, maxVal: 400, scale: 0.5
  };
  const colors = { mean: '#000', band: '#000' };
  function noop() {}
  const ctx = {
    beginPath: noop, moveTo: noop, lineTo: noop, stroke: noop,
    setLineDash: noop, fillRect: noop, fillText: noop,
    save: noop, restore: noop,
    canvas: { width: 500, height: 300 },
    strokeStyle: '', fillStyle: '', lineWidth: 1,
    font: '', textAlign: '', textBaseline: '', globalAlpha: 1
  };
  const documentStub = {
    getElementById: function() { return { value: '20' }; }
  };

  let calls = [];
  function showMeanCard() {
    calls.push(Array.prototype.slice.call(arguments));
  }
  const historyWeight = pure.historyWeight;
  const historyMeasurements = function(points) {
    return points.reduce(function(s, p) { return s + historyWeight(p); }, 0);
  };

  let drawFn;
  try {
    const factory = new Function(
      'showMeanCard', 'historyWeight', 'historyMeasurements',
      'historyMeanOf', 'historyStatErr', 'document',
      grab('drawMeanLine') + '\nreturn drawMeanLine;'
    );
    drawFn = factory(
      showMeanCard, historyWeight, historyMeasurements,
      pure.historyMeanOf, pure.historyStatErr, documentStub
    );
  } catch (e) {
    drawFn = badFn;
  }

  const drawRes = call(drawFn, ctx, thinPoints, geom, colors, { full: full });
  const firstCall = calls.length ? calls[0] : null;

  check(drawRes.ok && Array.isArray(firstCall) && isNum(firstCall[0]) &&
    Math.abs(firstCall[0] - 200) <= 1e-9,
    'drawMeanLine: среднее в карточке равно 200');

  const seRes = call(pure.historyStatErr, full);
  const se = seRes.ok ? seRes.val : null;
  const expectedAbs = isNum(se) ? 200 * Math.sqrt(se * se + 0.2 * 0.2) : NaN;
  check(drawRes.ok && Array.isArray(firstCall) && isNum(firstCall[1]) &&
    isNum(expectedAbs) && Math.abs(firstCall[1] - expectedAbs) <= 1e-9,
    'drawMeanLine: абсолютная ошибка совпадает с ожидаемой');

  calls = [];
  const drawNoFull = call(drawFn, ctx, thinPoints, geom, colors, {});
  const noFullCall = calls.length ? calls[0] : null;
  check(drawNoFull.ok && Array.isArray(noFullCall) && noFullCall.length === 3 &&
    noFullCall[0] === null && noFullCall[1] === null && noFullCall[2] === null,
    'drawMeanLine: без поля full карточка получает [null, null, null]');
}

let mpfFn;
try {
  mpfFn = new Function([
    grab('multiPeriodFull'),
    grab('historyStatCombine'),
    grab('historyStatsOfPoints'),
    grab('historyWeight'),
    'return multiPeriodFull;'
  ].join('\n'))();
} catch (e) {
  mpfFn = badFn;
}

{
  const vals = rowsMap['trend:1000'];
  const pts = pointsOf(vals, false);
  const fullRef = refsMap['trend:1000'];
  const fullStat = makeStat(fullRef, T0, T0 + 600 * 999);

  const base = {
    points: pts,
    total: 1000,
    full: fullStat,
    from: 0,
    to: 0
  };

  let res = call(mpfFn, [Object.assign({}, base)], null, false);
  check(res.ok && res.val && typeof res.val === 'object' &&
    res.val.mean === fullStat.mean,
    'multiPeriodFull: без окна среднее равно полному среднему');

  const range = {
    min: T0 + 600 * 100,
    max: T0 + 600 * 500
  };
  res = call(mpfFn, [Object.assign({}, base)], range, true);
  check(res.ok && res.val === null,
    'multiPeriodFull: серия с платы без cntKey/cntFull возвращает null');

  const winPts = pts.filter(function(p) {
    return p.t >= range.min && p.t <= range.max;
  });
  const winVals = winPts.map(function(p) { return p.r; });
  const winRef = ref(winVals);
  const winStat = makeStat(winRef, winPts[0].t, winPts[winPts.length - 1].t);
  const key = Math.floor(range.min) + ':' + Math.ceil(range.max);

  const sCached = Object.assign({}, base);
  sCached.cntKey = key;
  sCached.cntFull = winStat;
  res = call(mpfFn, [sCached], range, true);
  check(res.ok && sameStatExact(res.val, winStat),
    'multiPeriodFull: серия с платы возвращает cntFull по совпадающему ключу');

  const fileSeries = {
    points: pts,
    full: fullStat,
    from: 0,
    to: 0
  };
  res = call(mpfFn, [fileSeries], range, true);
  const fv = res.val;
  const fileOk = res.ok && fv && typeof fv === 'object' &&
    fv.rows === winRef.rows &&
    fv.first === winPts[0].t &&
    fv.last === winPts[winPts.length - 1].t &&
    relClose(fv.mean, winRef.mean, 1e-9) &&
    relClose(fv.ssq, winRef.ssq, 1e-9) &&
    relClose(fv.min, winRef.min, 1e-9) &&
    relClose(fv.max, winRef.max, 1e-9);
  check(fileOk, 'multiPeriodFull: серия из файла считается точно по точкам окна');
}

console.log('test_rc15_all: ' + fails + ' fail(s)'); process.exit(fails ? 1 : 0);