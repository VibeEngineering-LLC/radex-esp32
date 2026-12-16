const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');

function grab(name, isAsync) {
  let i = src.indexOf('function ' + name + '(');
  if (i < 0) return 'function ' + name + '() { return \'\'; }';   // функции нет на странице: заглушка, проверки краснеют, а не роняют тест
  let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) {
    if (src[k] === '{') d++;
    else if (src[k] === '}' && --d === 0) break;
  }
  return (isAsync ? 'async ' : '') + src.slice(i, k + 1);
}

let fails = 0;
function check(c, m) {
  console.log((c ? 'ok    ' : 'RED   ') + m);
  if (!c) fails++;
}

(async () => {
  // А. Среднее по истории: среднее от платы имеет приоритет, иначе запасной расчёт.
  const meanApi = new Function(
    grab('historyWeight') + '\n' +
    grab('historyWeightedMean') + '\n' +
    grab('historyMeanOf') + '\n' +
    'return { historyMeanOf };'
  )();

  const pts = Array.from({ length: 600 }, (_, i) => ({ r: i % 2 ? 300 : 100, w: 1 }));
  const ev = pts.filter((p, i) => !(i % 2));

  check(meanApi.historyMeanOf(ev, 200) === 200, 'А1: среднее по всем строкам приходит от платы');
  check(meanApi.historyMeanOf(ev, undefined) === null, 'А2: без среднего от платы числа по точкам не считаются (undefined)');
  check(meanApi.historyMeanOf(ev, NaN) === null, 'А3: без среднего от платы числа по точкам не считаются (NaN)');
  check(meanApi.historyMeanOf(ev, null) === null, 'А4: без среднего от платы числа по точкам не считаются (null)');

  // Б. Начало просмотра оценки без запроса даты у BLE-платы.
  const astartApi = new Function(
    grab('astartViewFrom') + '\n' +
    'return { astartViewFrom };'
  )();

  const srcView = { seriesName: 'текущая сессия', fromMin: 123 };

  check(
    astartApi.astartViewFrom({ verdict: 'complete' }, srcView, 'сеанс прибора') === 123,
    'Б1: BLE без поля choice оценивается от начала серии'
  );
  check(
    astartApi.astartViewFrom({ verdict: 'unset', choice: 'none' }, srcView, 'сеанс прибора') === -1,
    'Б2: USB без выбранной даты возвращает -1'
  );
  check(
    astartApi.astartViewFrom(null, srcView, 'сеанс прибора') === -1,
    'Б3: отсутствие оценки возвращает -1'
  );
  check(
    astartApi.astartViewFrom({ choice: 'own', choice_from: 500 }, srcView, 'сеанс прибора') === 500,
    'Б4: своя дата позже начала серии сохраняется'
  );
  check(
    astartApi.astartViewFrom({ choice: 'own', choice_from: 50 }, srcView, 'сеанс прибора') === 123,
    'Б5: своя дата раньше начала серии ограничивается началом серии'
  );

  // В. Текст результата импорта.
  const importApi = new Function(
    grab('importResultText') + '\n' +
    'return { importResultText };'
  )();

  const t1 = importApi.importResultText({
    ok: true, partial: false, expected: 0, rejected_w: 0,
    start: 1700100000, rows: 5, label: 'x'
  });
  check(
    t1.includes('импортировано строк: 5') && t1.includes('имя «x»') && !t1.includes('прерван'),
    'В1: успешный импорт сообщает число строк и имя'
  );

  const t2 = importApi.importResultText({
    ok: false, partial: true, expected: 3, rejected_w: 0,
    start: 1700100000, rows: 1, label: ''
  });
  check(
    t2.includes('импорт прерван') && t2.includes('1 из 3'),
    'В2: прерванный импорт сообщает прогресс'
  );

  const t3 = importApi.importResultText({
    ok: true, partial: false, expected: 0, rejected_w: 2,
    start: 1700100000, rows: 5, label: ''
  });
  check(
    t3.includes('не принято строк') && t3.includes(': 2'),
    'В3: отклонённые уплотнённые строки отображаются в тексте'
  );

  const u1 = importApi.importResultText({});
  const u2 = importApi.importResultText(null);
  check(
    u1.includes('ответила неожиданно') && u2.includes('ответила неожиданно'),
    'В4: неожиданный ответ сервера обрабатывается'
  );

  // Г. Гонка ответов при быстром изменении окна.
  const rendered = [];
  const wait = [];

  const assessFactory = new Function(
    'document',
    'assessViewSource',
    'astartViewFrom',
    'currentSessionFrom',
    'testsCache',
    'statsData',
    'fetch',
    'renderArchAssess',
    'multiRedraw',
    'getRange',
    'setRange',
    grab('assessFromView', true) + '\n' +
    "let assessViewKey = '', assessViewData = null, visibleRange = {min:1,max:10};\n" +
    'getRange = () => visibleRange;\n' +
    'setRange = r => { visibleRange = r; };\n' +
    'return { run: assessFromView, key: () => assessViewKey, data: () => assessViewData, setRange: r => { visibleRange = r; } };'
  );

  const api = assessFactory(
    { getElementById: () => ({ textContent: '' }) },
    () => ({ start: 0, name: 'x' }),
    () => 0,
    () => ({}),
    [],
    {},
    () => new Promise(r => wait.push(r)),
    data => rendered.push(data.c),
    () => {},
    () => ({ min: 1, max: 10 }),
    () => {}
  );

  const p = api.run();
  api.setRange({ min: 2, max: 20 });
  const q = api.run();

  wait[1]({ ok: true, json: async () => ({ c: 200 }) });
  await q;

  wait[0]({ ok: true, json: async () => ({ c: 100 }) });
  await p;

  check(JSON.stringify(rendered) === '[200]', 'Г1: поздний ответ старого окна не рисуется');
  check(api.data() && api.data().c === 200, 'Г2: сохранены данные нового окна');
  check(api.key() === '0:2:20', 'Г3: ключ оценки соответствует новому окну');
  check(wait.length === 2, 'Г4: выполнено ровно два запроса');

  await api.run();
  check(wait.length === 2, 'Г5: повторный запуск для того же окна не делает новый запрос');

  // Д. Негодное окно сбрасывает ключ и данные прежнего окна.
  api.setRange({ min: 30, max: 20 });
  await api.run();
  check(api.key() === '' && api.data() === null, 'Д1: негодное окно сбрасывает ключ и данные прежнего');
  const n0 = wait.length;
  api.setRange({ min: 2, max: 20 });
  const q2 = api.run();
  check(wait.length === n0 + 1, 'Д2: возврат к прежнему окну после негодного запрашивает плату заново');
  wait[n0]({ ok: true, json: async () => ({ c: 250 }) });
  await q2;
  check(api.data() && api.data().c === 250, 'Д3: данные нового запроса приняты');

  // Е. Каждая из двух проверок ключа нужна сама по себе.
  const n1 = wait.length;
  api.setRange({ min: 3, max: 30 });
  const s1 = api.run();                       // запрос окна A (ключ 0:3:30)
  api.setRange({ min: 4, max: 40 });
  const s2 = api.run();                       // окно B (ключ 0:4:40) — окно A устарело
  let jsonCalled = false;
  wait[n1]({ ok: true, json: async () => { jsonCalled = true; return { c: 1 }; } });
  await s1;
  check(!jsonCalled, 'Е1: ответ устаревшего окна после fetch даже не читается (первая проверка ключа)');
  let finishJson;
  wait[n1 + 1]({ ok: true, json: () => new Promise(r => { finishJson = r; }) });
  await Promise.resolve(); await Promise.resolve();
  api.setRange({ min: 5, max: 50 });
  const s3 = api.run();                       // окно C, пока json окна B ещё читается
  const before = rendered.length;
  finishJson({ c: 777 });
  await s2;
  check(rendered.length === before && !(api.data() && api.data().c === 777), 'Е2: json устаревшего окна не рисуется (вторая проверка ключа)');
  wait[n1 + 2]({ ok: true, json: async () => ({ c: 300 }) });
  await s3;
  check(api.data() && api.data().c === 300, 'Е3: данные последнего окна приняты');

  console.log('test_rc15_page: ' + fails + ' fail(s)');
  process.exit(fails ? 1 : 0);
})().catch(e => {
  console.error(e);
  process.exit(2);
});