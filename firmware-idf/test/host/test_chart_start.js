process.env.TZ = 'Europe/Moscow';
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
function grab(name) { let i = src.indexOf('function ' + name + '('); if (src.slice(i - 6, i) === 'async ') i -= 6; let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) { if (src[k] === '{') d++; else if (src[k] === '}' && --d === 0) break; } return src.slice(i, k + 1); }
let fails = 0;
function check(c, m) { console.log((c ? 'ok    ' : 'RED   ') + m); if (!c) fails++; }
const OWN = 1792098000, DEV = 1790165820;
const stOwn = {assess:{choice:'own',choice_from:OWN}}, stSess = {assess:{choice:'session',choice_from:DEV}}, stNone = {assess:{choice:'none'}};
const cs = {from: DEV, label: 'сеанс прибора'};

(async () => {

{
const bs = (st, whole) => new Function('statsData','multiWholeHistory', grab('ownStartOf') + grab('boardSeriesFrom') + '\nreturn boardSeriesFrom;')(st, whole)(cs);
check(bs(stOwn, false) === OWN, 'boardSeriesFrom: своя дата');
check(bs(stSess, false) === DEV, 'boardSeriesFrom: сессия');
check(bs(stNone, false) === DEV, 'boardSeriesFrom: none');
check(bs(null, false) === DEV, 'boardSeriesFrom: null stats');
check(bs(stOwn, true) === 0, 'boardSeriesFrom: whole');
}

{
const bl = (st, whole) => new Function('statsData','multiWholeHistory', grab('ownStartOf') + grab('boardSeriesFrom') + grab('boardLabelOf') + '\nreturn boardLabelOf;')(st, whole)(cs);
check(bl(stOwn, false) === 'своя дата', 'boardLabelOf: своя дата');
check(bl(stSess, false) === 'сеанс прибора', 'boardLabelOf: сессия');
check(bl(stOwn, true) === 'вся история платы', 'boardLabelOf: whole');
}

{
const mkBtn = () => ({textContent:'', hidden:true, getAttribute(){return 'false';}, setAttribute(){}});
const showPreset = (st, from) => { const btn = mkBtn(); const document = {querySelector(){return btn;}, querySelectorAll(){return [btn];}}; new Function('statsData','multiWholeHistory','document', grab('ownStartOf') + grab('showSessionPreset') + '\nreturn showSessionPreset;')(st, false, document)(from); return btn; };
const b1 = showPreset(stOwn, 0);
check(b1.textContent === 'С 16.10' && b1.hidden === false, 'showSessionPreset: своя дата');
const b2 = showPreset(stSess, DEV);
check(b2.textContent === 'Сеанс прибора', 'showSessionPreset: сессия');
const b3 = showPreset(stNone, DEV);
check(b3.textContent === 'Сеанс прибора', 'showSessionPreset: none');
}

{
const calls = {n: 0};
const f = new Function('statsData','calls', 'let deviceSessionFrom=' + DEV + ', mainChoiceFrom=0, multiWholeHistory=false, testsCacheLoaded=true, testsCache=[], boardSessionFrom=' + DEV + '; const series=[{name:"текущая сессия"}]; const window={multiAddBoardHistory(){calls.n++; boardSessionFrom = boardSeriesFrom(cs0);}}; const cs0={from:' + DEV + ',label:"сеанс прибора"}; function currentSessionFrom(){return cs0;} function deviceSessionOf(){return ' + DEV + ';} function loadInitialHistory(){} function showSessionPreset(){} function renderTestsPanel(){}' + grab('ownStartOf') + grab('boardSeriesFrom') + grab('applyDeviceSession') + '\nreturn applyDeviceSession;')(stOwn, calls);
f(stOwn);
check(calls.n === 1, 'выбор своей даты перечитывает ряд');
f(stOwn);
check(calls.n === 1, 'повторный опрос не перечитывает');
}

{
const puts = [], resolvers = [];
const fetch = () => new Promise(r => resolvers.push(r));
const add = new Function('fetch','multiPutSeries','multiUpdateLegend','multiUpdateStats','multiRedraw', grab('historyFullStats') + '\n' + grab('multiAddFromBoard') + '\nreturn multiAddFromBoard;')(fetch, e => puts.push(e), ()=>{}, ()=>{}, ()=>{});
const p1 = add('x', DEV, 0);
const p2 = add('x', OWN, 0);
const resp = (t, total) => ({ok: true, json: async () => ({total, points: [{t, r: 5}]})});
resolvers[1](resp(OWN + 600, 8700));
await p2;
resolvers[0](resp(DEV + 600, 10417));
await p1;
check(puts.length === 1 && puts[0].points[0].t === OWN + 600, 'поздний старый ответ отброшен');
check(puts[0].total === 8700 && puts[0].from === OWN, 'total и from сохранены');
}

{
const urls = []; let redraws = 0;
const fetch = async u => { urls.push(u); return {ok: true, json: async () => ({total: 1008})}; };
const cnt = new Function('fetch','multiRedraw', grab('historyFullStats') + '\n' + grab('multiPeriodCount') + '\nreturn multiPeriodCount;')(fetch, () => {redraws++;});
const s = {points: Array.from({length: 100}, (_, i) => ({t: OWN + i * 6000})), total: 8700, from: OWN, to: 0};
check(cnt([s], null, false) === 8700, 'multiPeriodCount: весь период');
check(cnt([s], {min: OWN, max: OWN + 999999}, true) === 8700, 'multiPeriodCount: окно покрывает');
check(cnt([{points: [{t: 1}, {t: 2}, {t: 3}]}], null, false) === 3, 'multiPeriodCount: без total');
const win = {min: OWN + 60000, max: OWN + 120000};
check(cnt([s], win, true) === null, 'multiPeriodCount: вне окна -> null');
await new Promise(r => setTimeout(r, 700));
check(urls.length === 1 && urls[0].includes('from=' + (OWN + 60000) + '&to=' + (OWN + 120000)), 'multiPeriodCount: fetch с окном');
check(cnt([s], win, true) === 1008, 'multiPeriodCount: кэш после fetch');
check(redraws === 1, 'multiPeriodCount: один redraw');
}

{
check(src.includes('relTot, nPeriod,') && !src.includes('relTot, wtot,'), 'плашка получает число измерений за период');
}

{
const f = new Function(grab('multiTimeLabel') + '\nreturn multiTimeLabel;')();
for (const span of [70 * 86400, 170 * 86400]) {
  const labels = Array.from({length: 6}, (_, i) => f(new Date((OWN + span * i / 5) * 1000), span));
  check(labels.every(l => /^\d\d\.\d\d$/.test(l)) && new Set(labels).size === 6, 'multiTimeLabel: span=' + span + 's, 6 уникальных DD.MM');
}
check(f(new Date(OWN * 1000), 400 * 86400) === '10.2026', 'multiTimeLabel: длинный span -> MM.YYYY');
}

process.exit(fails);
})();
