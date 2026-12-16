// from ряда «текущая сессия». Функция берётся из web/index.src.html как есть.
// Запуск: node test/host/test_current_session.js  -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(path.join(__dirname, '../../web/index.src.html'), 'utf8');
const m = src.match(/function currentSessionFrom\([\s\S]*?\n}/);
if (!m) { console.log('RED   функция currentSessionFrom не найдена'); process.exit(1); }
const currentSessionFrom = new Function(m[0] + '; return currentSessionFrom;')();
const now = 1789600000;   // «сейчас» для всех случаев
const cases = [
  ['активный замер есть', [{start: 1788000000, active: false}, {start: 1789590000, active: true}], {from: 1789590000, label: 'текущий замер'}],
  ['активного нет',       [{start: 1788000000, active: false}],                                    {from: 0, label: 'вся история платы'}],
  ['start в будущем',     [{start: now + 3600, active: true}],                                     {from: 0, label: 'вся история платы'}],
];
let fail = 0;
for (const [name, tests, want] of cases) {
  const got = currentSessionFrom(tests, now);
  const ok = got.from === want.from && got.label === want.label;
  if (!ok) fail++;
  console.log(`${ok ? 'GREEN' : 'RED  '} ${name}: from=${got.from} label="${got.label}"`);
}
// история содержит точки ДО start — среднее и число измерений только по точкам после start
const hb = src.match(/function historyPointsSince\([\s\S]*?function historyWeightedMean\([\s\S]*?\n}/);
const H = hb ? new Function(hb[0] + '; return {historyPointsSince, historyMeasurements, historyWeightedMean};')() : null;
const hist = [{t: 1788000000, r: 300, w: 60}, {t: 1789589000, r: 200}, {t: 1789590000, r: 100}, {t: 1789590600, r: 120, w: 3}];
const since = H ? H.historyPointsSince(hist, 1789590000) : [];
const hOk = !!H && since.length === 2 && H.historyMeasurements(since) === 4 && H.historyWeightedMean(since) === 115;
if (!hOk) fail++;
console.log(`${hOk ? 'GREEN' : 'RED  '} история с точками до start: точек=${since.length} измерений=${H ? H.historyMeasurements(since) : '-'} среднее=${H ? H.historyWeightedMean(since) : '-'}`);
const fn = name => new Function(src.match(new RegExp('function ' + name + '\\([\\s\\S]*?\\n}'))[0] + '; return ' + name + ';')();
const annualRange = fn('annualRange'), concl = fn('methodConclusionLines');
const rg = annualRange({verdict: 'exceeds', c: 326, crit1: 425});
const t = [
  ['диапазон 326 ± 99, границы 227…425', rg && rg.half === 99 && rg.lower === 227 && rg.upper === 425],
  ['нижняя граница не менее 0', annualRange({verdict: 'uncertain', c: 50, crit1: 130}).lower === 0],
  ['итог п.5 при 341 сут (дословно)', JSON.stringify(concl({verdict: 'exceeds', days: 341, kp: 1.05, crit2: 250, c_rl: 200, restricted: false}, 300).lines)
     === JSON.stringify(['1. Критерий (1) не выполнен при продолжительности теста более 10* месяцев,', '2. Критерий (2) выполнен,', 'Поэтому помещение не соответствует нормативу, согласно §7.1.2.'])],
  ['297 сут (9,9 мес) — без «более 10 месяцев» и сноски', (c => !c.lines[0].includes('10*') && c.note === '')(concl({verdict: 'uncertain', days: 297, kp: 1.1, crit2: 150, c_rl: 200}, 300))],
  // Плата решает crit2 > c_rl по точному 200.04, в JSON округлено до 200.0
  ['D1: критерий (2) по флагу платы crit2_met, не по округлённому числу', concl({verdict: 'exceeds', days: 150, kp: 1.2, crit2: 200.0, crit2_met: true, c_rl: 200, restricted: false}, 300).lines[1] === '2. Критерий (2) выполнен,'],
  // D2: ограниченный режим — Kp не задан (-1)
  ['D2: ограниченный режим — критерий (2) не определён', concl({verdict: 'uncertain', days: 20, kp: -1, crit2: 0, crit2_met: false, c_rl: 200, restricted: true}, 300).lines[1] === '2. Критерий (2) не определён,'],
  ['300 сут (10,0 мес) — со сноской', concl({verdict: 'exceeds', days: 300, kp: 1.09, crit2: 150, c_rl: 200}, 300).note.startsWith('*целесообразно')],
];
// боевой образец — старый прибор/режим 12 промежутков по 3600 с, после start нового замера 5 по 600 с
const cycleFromPoints = new Function(src.match(/function cycleFromPoints\([\s\S]*?\n    }/)[0] + '; return cycleFromPoints;')();
const cycPts = [], cycStart = 1789600000;
for (let k = 12; k >= 0; k--) cycPts.push({t: cycStart - k * 3600, r: 100});
for (let k = 1; k <= 5; k++) cycPts.push({t: cycStart + k * 600, r: 100 + k});
const cyc = cycleFromPoints(cycPts, cycStart);
t.push(['#287: цикл с start замера — 10 мин, а не 60 из прежних промежутков', cyc.minutes === 10 && cyc.samples === 5 && cyc.stable]);
// продолжительность теста на границах суток
const fmtDur = new Function(fn('formatSpanMDH').toString() + src.match(/function formatTestDuration\([\s\S]*?\n}/)[0] + '; return formatTestDuration;')();
t.push(['#290: 16,5 ч → «16 ч»', fmtDur(16.5 * 3600) === '16 ч']);
t.push(['#290: 23 ч 59 мин → «23 ч»', fmtDur(23 * 3600 + 59 * 60) === '23 ч']);
t.push(['#290: ровно 24 ч → «1 сут (1 сут 0 ч)»', fmtDur(86400) === '1 сут (1 сут 0 ч)']);
t.push(['#290: 341 сут 16 ч → «341 сут (11 мес 11 сут 16 ч)»', fmtDur(341 * 86400 + 16 * 3600) === '341 сут (11 мес 11 сут 16 ч)']);
// текст подтверждения «Начало теста» называет, что тест уже идёт
const startConfirmMessage = new Function(src.match(/function startConfirmMessage\([\s\S]*?\n}/)[0] + '; return startConfirmMessage;')();
t.push(['#291: замер по умолчанию — сообщает, что уже идёт', startConfirmMessage({started: true, finished: false, explicit: false, start: 1789577734}).startsWith('Тест уже идёт')]);
t.push(['#291: замер не начат — обычный текст без «уже идёт»', !startConfirmMessage({started: false}).includes('уже идёт')]);
t.push(['#291: тест завершён — обычный текст (новый тест это не рестарт)', !startConfirmMessage({started: true, finished: true}).includes('уже идёт')]);
// Журнал прибора: №3 time_raw=0x323da9a9, ОА=125.21, T×10=263; №2 time_raw=0x323da751, ОА=148.49, T×10=264; RH обеих 42.
const journalFns = new Function(fn('journalStatusText').toString() + fn('journalRecordRows').toString()
  + '; return {journalStatusText, journalRecordRows};')();
const jRecs = [{number: 3, time_raw: 0x323da9a9, oa: 125.21, t_x10: 263, humidity: 42},
               {number: 2, time_raw: 0x323da751, oa: 148.49, t_x10: 264, humidity: 42}];
const jRows = journalFns.journalRecordRows(jRecs);
t.push(['#292: время — секунды от самой ранней записи (не дата)', jRows[0].t === 600 && jRows[1].t === 0]);
t.push(['#292: ОА округлена, T с одним знаком, RH как есть', jRows[0].oa === 125 && jRows[0].temp === '26.3' && jRows[0].rh === 42]);
t.push(['#292: ok без truncated — «прочитан полностью»', journalFns.journalStatusText({valid: true, ok: true}) === 'прочитан полностью']);
t.push(['#292: ok truncated — упоминает 64 записи', journalFns.journalStatusText({valid: true, ok: true, truncated: true}).indexOf('64') >= 0]);
t.push(['#292: sequence mismatch — не выдумывает «ok»', journalFns.journalStatusText({valid: true, ok: false, seq_mismatch: true, status: 'sequence mismatch'}).indexOf('последовательности') >= 0]);
t.push(['#292: mtu N < 27 — «MTU слишком мал»', journalFns.journalStatusText({valid: true, ok: false, status: 'mtu 23 < 27'}).indexOf('MTU') >= 0]);
t.push(['#292: busy — сеанс идёт, не путается со старым результатом', journalFns.journalStatusText({busy: true, valid: true, ok: true}) === 'сеанс идёт…']);
t.push(['#292: нет записей — таблица не рисуется', journalFns.journalRecordRows([]).length === 0 && journalFns.journalRecordRows(null).length === 0]);
// кнопка «Сохранить N точек» — русское склонение (1/2-4/5-20/21…)
const jSave = new Function(fn('ruCount').toString() + fn('journalSaveButtonText').toString()
  + '; return {ruCount, journalSaveButtonText};')();
t.push(['#293: 0 точек', jSave.journalSaveButtonText(0) === 'Сохранить 0 точек в историю']);
t.push(['#293: 1 точка → "точку"', jSave.journalSaveButtonText(1) === 'Сохранить 1 точку в историю']);
t.push(['#293: 2 точки → "точки"', jSave.journalSaveButtonText(2) === 'Сохранить 2 точки в историю']);
t.push(['#293: 5 точек → "точек"', jSave.journalSaveButtonText(5) === 'Сохранить 5 точек в историю']);
t.push(['#293: 21 точка → "точку" (не "точек")', jSave.journalSaveButtonText(21) === 'Сохранить 21 точку в историю']);
t.push(['#293: 11 точек → "точек" (искл. 11-14)', jSave.journalSaveButtonText(11) === 'Сохранить 11 точек в историю']);
{
  // Сценарий 1: сеанс прибора, активного замера нет
  t.push(['сеанс прибора, нет активного замера', (() => {
    const r = currentSessionFrom([{start: 1788000000, active: false}], now, 1789000000);
    return r.from === 1789000000 && r.label === 'сеанс прибора';
  })()]);

  // Сценарий 2: сведений нет (devFrom = 0)
  t.push(['сведений нет', (() => {
    const r = currentSessionFrom([{start: 1788000000, active: false}], now, 0);
    return r.from === 0 && r.label === 'вся история платы';
  })()]);

  // Сценарий 3: сброс на приборе — devFrom стал новее
  t.push(['сброс на приборе', (() => {
    const r = currentSessionFrom([{start: 1788000000, active: false}], now, 1789500000);
    return r.from === 1789500000 && r.label === 'сеанс прибора';
  })()]);

  // Сценарий 4: замер не подменяет умолчание прибора
  t.push(['замер не подменяет умолчание прибора', (() => {
    const r = currentSessionFrom([{start: 1789590000, active: true}], now, 1789000000);
    return r.from === 1789000000 && r.label === 'сеанс прибора';
  })()]);
  // Сценарий 4а: замер при отсутствии умолчания
  t.push(['замер при отсутствии умолчания', (() => {
    const r = currentSessionFrom([{start: 1789590000, active: true}], now, 0);
    return r.from === 1789590000 && r.label === 'текущий замер';
  })()]);
  // Сценарий 5: devFrom в будущем (now + 3600) — невалидно
  t.push(['devFrom в будущем', (() => {
    const r = currentSessionFrom([{start: 1788000000, active: false}], now, now + 3600);
    return r.from === 0 && r.label === 'вся история платы';
  })()]);

  // Сценарий 6: deviceSessionOf
  const deviceSessionOf = fn('deviceSessionOf');
  t.push(['deviceSessionOf source=device', deviceSessionOf({test: {source: 'device', dev_start: 1789000000}}) === 1789000000]);
  t.push(['deviceSessionOf source=user', deviceSessionOf({test: {source: 'user', dev_start: 1789000000}}) === 0]);
  t.push(['deviceSessionOf source=history', deviceSessionOf({test: {source: 'history', dev_start: 1789000000}}) === 0]);
  t.push(['deviceSessionOf пустой объект', deviceSessionOf({}) === 0]);
  t.push(['deviceSessionOf null', deviceSessionOf(null) === 0]);

  // Сценарий 7: boardSeriesFrom
  const bsSrc = src.match(/function boardSeriesFrom\([\s\S]*?\n}/)[0];
  const bs = whole => new Function('multiWholeHistory', 'ownStartOf', bsSrc + '; return boardSeriesFrom;')(whole, () => 0);
  const csSession = {from: 1789000000, label: 'сеанс прибора'};
  t.push(['boardSeriesFrom сеанс, whole=false', bs(false)(csSession) === 1789000000]);
  t.push(['boardSeriesFrom сеанс, whole=true', bs(true)(csSession) === 0]);
  const csCurrent = {from: 1789590000, label: 'текущий замер'};
  t.push(['boardSeriesFrom текущий, whole=true', bs(true)(csCurrent) === csCurrent.from]);

  // Сценарий 8: в HTML есть кнопка data-span="session"
  t.push(['кнопка data-span="session"', src.includes('data-span="session"')]);
}
// начало оценки выбирает пользователь
const avf = fn('astartViewFrom'), apd = fn('astartParseDate');
const brd = {seriesName: 'текущая сессия', fromMin: 1789000000};
t.push(['оценка вида: выбора нет — не считается', avf({verdict: 'unset', choice: 'none'}, brd, 'сеанс прибора') === -1 && avf(null, brd, 'вся история платы') === -1]);
t.push(['оценка вида: выбран сеанс', avf({choice: 'session', choice_from: 1789000000}, brd, 'сеанс прибора') === 1789000000]);
t.push(['оценка вида: своя дата позже сеанса', avf({choice: 'own', choice_from: 1789500000}, brd, 'сеанс прибора') === 1789500000]);
t.push(['оценка вида: идущий замер без выбора — как раньше', avf(null, brd, 'текущий замер') === 1789000000 && avf(null, {seriesName: 'идущий замер x', fromMin: 7}, 'сеанс прибора') === 7]);
t.push(['своя дата: разбор и запрет будущего', apd('2026-09-01', now + 1e8) === Math.floor(new Date('2026-09-01T00:00').getTime() / 1000) && apd('2999-01-01', now) === 0 && apd('', now) === 0]);
t.push(['страница: блок вопроса и поле даты', src.includes('id="astart-date"') && src.includes('onclick="astartSave()"')]);
t.push(['страница: applyAssess прячет оценку без выбора', /if \(a\.verdict === 'unset'\) \{ updateAnnualCard\(a\);/.test(src)]);
for (const [name, ok] of t) { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); }
console.log(`итого (js): красных ${fail} из ${cases.length + 1 + t.length}`);
process.exit(fail);
