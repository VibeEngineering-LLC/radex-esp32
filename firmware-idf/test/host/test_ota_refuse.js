// Ответ 503 окна проверки образа после OTA (web_ota_refuse) страница показывает
// человеку во всех вызовах, которые прошивка в окне отклоняет, и сама запрос не повторяет. Обработчики берутся из
// web/index.src.html как есть (вырезаются по тексту до парной скобки), fetch/alert/document подменяются; тело 503
// собирается из строки формата web_ota_refuse в main/web_server.c — то, что шлёт плата.
// Запуск: node test/host/test_ota_refuse.js [index.src.html] [web_server.c] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const rd = (p, d) => fs.readFileSync(p || path.join(__dirname, d), 'utf8').replace(/\r\n/g, '\n');
const src = rd(process.argv[2], '../../web/index.src.html');
const ws = rd(process.argv[3], '../../main/web_server.c');
let fail = 0;
const check = (name, ok) => { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); };

const a = src.indexOf('/* v1.14.0: полная загрузка архива прибора по USB');
const b = src.indexOf('/* v1.14.0: конец чистых функций архива */');
if (a < 0 || b < a) { console.log('RED   блок чистых функций архива не найден'); process.exit(1); }
const P = new Function(src.slice(a, b) + '; return { otaVerifyRefused, otaVerifyText, archiveReasonText };')();

// тело 503 — строка формата web_ota_refuse: литералы C склеиваются, %s — имя операции
function body503(what) {
  const f = ws.indexOf('static bool web_ota_refuse(');
  const s = f < 0 ? -1 : ws.indexOf('snprintf(b, sizeof(b), ', f);
  const e = s < 0 ? -1 : ws.indexOf(', what);', s);
  if (e < 0) return null;
  const lits = ws.slice(s, e).match(/"((?:[^"\\]|\\.)*)"/g) || [];
  const fmt = lits.map(x => x.slice(1, -1).replace(/\\"/g, '"')).join('');
  try { return JSON.parse(fmt.replace('%s', what)); } catch (err) { return null; }
}
const fr = ws.slice(Math.max(0, ws.indexOf('static bool web_ota_refuse(')));
const fbm = fr.match(/httpd_resp_sendstr\(req, "((?:[^"\\]|\\.)*)"\)/);
const fb = fbm ? JSON.parse(fbm[1].replace(/\\"/g, '"')) : null;
const j503 = body503('загрузка архива');

// вырезать функцию от начала до парной закрывающей скобки
function cut(start) {
  if (start < 0) return null;
  const o = src.indexOf('{', start);
  let d = 0;
  for (let i = o; i < src.length; i++) {
    if (src[i] === '{') d++;
    else if (src[i] === '}' && --d === 0) return src.slice(start, i + 1);
  }
  return null;
}
const arrowAround = needle => { const i = src.indexOf(needle); return i < 0 ? null : cut(src.lastIndexOf('async () => {', i)); };

// подмены: fetch отвечает заданным статусом и телом; счёт вызовов fetch, опроса, отрисовки, таймеров
function env(status, json) {
  const E = { fetches: 0, alerts: [], polls: 0, renders: 0, ticks: 0, timers: 0, note: { textContent: '' } };
  E.fetch = async () => { E.fetches++; return { status, ok: status >= 200 && status < 300, json: async () => json }; };
  E.alert = t => { E.alerts.push(String(t)); };
  E.document = { getElementById: () => E.note };
  return E;
}
const said = t => /ещё проверяется/.test(String(t));

async function tStart(E) {
  const fn = cut(src.indexOf('async function archiveConfirmAndStart('));
  if (!fn) return false;
  const h = new Function('fetch', 'alert', 'confirm', 'document', 'archiveConfirmText', 'archiveReasonText', 'archiveRender', 'archivePoll',
    'otaVerifyRefused', 'otaVerifyText', 'return (' + fn + ');')(E.fetch, E.alert, () => true, E.document, () => 'q', P.archiveReasonText,
    () => { E.renders++; }, () => { E.polls++; }, P.otaVerifyRefused, P.otaVerifyText);
  await h({ total: 10, cap: 100 });
  return true;
}
async function tReplace(E) {
  const fn = cut(src.indexOf('async function archiveReplaceConfirmAndStart('));
  if (!fn) return false;
  const h = new Function('fetch', 'alert', 'confirm', 'document', 'archiveReplaceNothing', 'archiveReplaceConfirmText', 'archiveReasonText',
    'archiveRender', 'archivePoll', 'otaVerifyRefused', 'otaVerifyText', 'return (' + fn + ');')(E.fetch, E.alert, () => true, E.document,
    () => false, () => 'q', P.archiveReasonText, () => { E.renders++; }, () => { E.polls++; }, P.otaVerifyRefused, P.otaVerifyText);
  await h({ total: 10 });
  return true;
}
async function tDry(E) {
  const fn = arrowAround("'/api/archive/start?mode=replace&dry=1'");
  if (!fn) return null;
  const o = new Function('fetch', 'alert', 'archiveReasonText', 'archiveRender', 'archivePoll', 'otaVerifyRefused', 'otaVerifyText',
    'let archiveAwaitReplace = false; const h = ' + fn + '; return { h, aw: () => archiveAwaitReplace };')(E.fetch, E.alert,
    P.archiveReasonText, () => { E.renders++; }, () => { E.polls++; }, P.otaVerifyRefused, P.otaVerifyText);
  await o.h();
  return { aw: o.aw() };
}
async function tJournal(E) {
  const fn = arrowAround("'/api/journal/save'");
  if (!fn) return false;
  const h = new Function('fetch', 'confirm', 'document', 'btnJournalSave', 'ruCount', 'journalTick', 'otaVerifyRefused', 'otaVerifyText',
    'let journalLastFinishedS = 1; return (' + fn + ');')(E.fetch, () => true, E.document, { textContent: 'Сохранить' }, () => 'точек',
    () => { E.ticks++; }, P.otaVerifyRefused, P.otaVerifyText);
  await h();
  return true;
}
async function tReboot(E) {
  const fn = arrowAround("'/api/reboot'");
  if (!fn) return null;
  const btn = { disabled: false };
  const h = new Function('fetch', 'confirm', 'btn', 'say', 'setTimeout', 'otaVerifyRefused', 'otaVerifyText', 'return (' + fn + ');')(
    E.fetch, () => true, btn, t => { E.alerts.push(String(t)); }, () => { E.timers++; }, P.otaVerifyRefused, P.otaVerifyText);
  await h();
  return btn;
}
async function tImport(E) {
  const fn = arrowAround("'/api/tests/import'");
  if (!fn) return null;
  const button = { disabled: false };
  const input = { files: [{ name: 'Прибор (11).csv', size: 40, text: async () => 'Время;ОА\n2026-12-06 10:00;12\n' }], value: 'x' };
  const h = new Function('fetch', 'button', 'input', 'note', 'multiLoadTestsList', 'otaVerifyRefused', 'otaVerifyText', 'return (' + fn + ');')(
    E.fetch, button, input, E.note, async () => {}, P.otaVerifyRefused, P.otaVerifyText);
  await h();
  return button;
}
// кнопка прошивки по сети — POST /api/ota без пароля через XMLHttpRequest (ход передачи), тело — выбранный файл.
// Чистые функции индикатора вырезаются по меткам; сам обработчик берётся ЦЕЛИКОМ (IIFE страницы) и запускается на
// поддельных элементах страницы, XMLHttpRequest, окне и часах: проверяется настоящий код страницы, а не его копия.
const qa = src.indexOf('/* v1.14.3: чистые функции индикатора прошивки по сети */');
const qb = src.indexOf('/* v1.14.3: конец чистых функций индикатора */');
if (qa < 0 || qb < qa) { console.log('RED   блок чистых функций индикатора прошивки не найден'); process.exit(1); }
const Q = new Function(src.slice(qa, qb) + '; return { otaProgressInfo, otaWaitText, otaNetFailText };')();
const iiK = src.indexOf("document.getElementById('ota-btn')");
const OTA_IIFE = iiK < 0 ? null : cut(src.lastIndexOf('(function () {', iiK));

function otaRig(files, answer, sendThrows) {
  const S = { clock: 1000, asked: 0, added: 0, removed: 0, timers: [], cleared: [], xhrs: [] };
  const rec = (o) => { o.hist = []; Object.defineProperty(o, 'textContent', { get() { return this._t || ''; }, set(v) { this._t = v; this.hist.push(v); } }); return o; };
  const el = () => rec({ style: {}, attrs: {}, disabled: false, value: 0, listeners: {},
    setAttribute(k, v) { this.attrs[k] = v; }, addEventListener(n, h) { this.listeners[n] = h; } });
  S.btn = el(); S.input = Object.assign(el(), { files }); S.st = el(); S.box = el(); S.bar = el(); S.ptxt = el();
  S.box.style.display = 'none';
  const byId = { 'ota-btn': S.btn, 'ota-file': S.input, 'ota-status': S.st, 'ota-progress-box': S.box, 'ota-progress': S.bar, 'ota-progress-text': S.ptxt };
  const document = { getElementById: (id) => byId[id] || null };
  function XHR() {
    const x = { upload: {}, headers: {}, status: 0, responseText: '' };
    x.open = (m, u) => { x.method = m; x.url = u; };
    x.setRequestHeader = (k, v) => { x.headers[k] = v; };
    x.send = (b) => { x.body = b; if (sendThrows) throw new Error('send'); };
    S.xhrs.push(x);
    return x;
  }
  const window = { addEventListener: (n) => { if (n === 'beforeunload') S.added++; }, removeEventListener: (n) => { if (n === 'beforeunload') S.removed++; } };
  const setInterval = (cb) => { S.timers.push(cb); return S.timers.length; };
  const clearInterval = (id) => { S.cleared.push(id); };
  const D = { now: () => S.clock };
  const confirm = () => { S.asked++; return answer; };
  new Function('document', 'XMLHttpRequest', 'confirm', 'window', 'setInterval', 'clearInterval', 'Date', 'otaProgressInfo', 'otaWaitText', 'otaNetFailText',
    OTA_IIFE + ')();')(document, XHR, confirm, window, setInterval, clearInterval, D, Q.otaProgressInfo, Q.otaWaitText, Q.otaNetFailText);
  S.click = () => S.btn.listeners.click();
  S.tick = (ms) => { S.clock += ms; S.timers.forEach((cb, i) => { if (S.cleared.indexOf(i + 1) < 0) cb(); }); };
  S.prog = (loaded, total, computable) => S.xhrs[0].upload.onprogress({ lengthComputable: computable !== false, loaded, total });
  S.sent = () => S.xhrs[0].upload.onload();
  S.reply = (status, body) => {
    const x = S.xhrs[0]; x.status = status;
    x.responseText = body === undefined ? '' : (typeof body === 'string' ? body : JSON.stringify(body));
    x.onload();
  };
  S.fail = () => S.xhrs[0].onerror();
  S.abort = () => { const x = S.xhrs[0]; if (typeof x.onabort === 'function') x.onabort(); else { S.abortMissing = true; x.onerror(); } };
  return S;
}
// клик → сценарий событий XHR → ожидание конца обработчика; исключение обработчика не теряется
async function otaRun(files, answer, drive, sendThrows) {
  const S = otaRig(files, answer, sendThrows);
  const p = S.click();
  await drive(S);
  try { await p; } catch (e) { S.err = e; }
  return S;
}

async function main() {
  check('тело 503 собрано из web_server.c и несёт ota_pending', !!j503 && j503.ota_pending === true && j503.ok === false);
  check('запасное тело 503 тоже несёт ota_pending', !!fb && fb.ota_pending === true);
  check('признак окна: 503 и ota_pending', P.otaVerifyRefused({ status: 503 }, j503) === true);
  check('не окно: 409 с accepted:false, 503 без ota_pending, нет тела',
    P.otaVerifyRefused({ status: 409 }, { accepted: false, reason: 'busy' }) === false
    && P.otaVerifyRefused({ status: 503 }, { ok: false }) === false && P.otaVerifyRefused({ status: 503 }, null) === false);
  check('текст: образ ещё проверяется, повторить через минуту', said(P.otaVerifyText()) && /через минуту/.test(P.otaVerifyText()));
  const W = () => env(503, body503('операция'));
  let E = W();
  check('загрузка архива: 503 окна — сообщение, без опроса и повторов',
    await tStart(E) && E.alerts.length === 1 && said(E.alerts[0]) && E.fetches === 1 && E.polls === 0 && E.renders === 0);
  E = env(409, { accepted: false, reason: 'busy' });
  check('загрузка архива: отказ 409 — прежняя причина', await tStart(E) && E.alerts.length === 1 && E.alerts[0] === P.archiveReasonText('busy'));
  E = W();
  check('замена участка: 503 окна — сообщение, без опроса и повторов',
    await tReplace(E) && E.alerts.length === 1 && said(E.alerts[0]) && E.fetches === 1 && E.polls === 0 && E.renders === 0);
  E = W();
  const dry = await tDry(E);
  check('подсчёт замены (?dry=1): 503 окна — сообщение, ожидание подсчёта снято, без опроса',
    !!dry && dry.aw === false && E.alerts.length === 1 && said(E.alerts[0]) && E.fetches === 1 && E.polls === 0 && E.renders === 0);
  E = W();
  check('сохранение журнала: 503 окна — причина в строке, без пересчёта журнала',
    await tJournal(E) && said(E.note.textContent) && E.fetches === 1 && E.ticks === 0);
  E = W();
  const rb = await tReboot(E);
  check('перезагрузка: 503 окна — причина в строке, кнопка снова доступна, ожидания подъёма нет',
    !!rb && rb.disabled === false && E.alerts.length === 1 && said(E.alerts[0]) && E.fetches === 1 && E.timers === 0);
  E = W();
  const im = await tImport(E);
  check('импорт замера: 503 окна — причина в строке, без повторов', !!im && im.disabled === false && said(E.note.textContent) && E.fetches === 1);
  const BIN = { name: 'radex-gw-idf.bin', size: 2097152 };
  check('OTA: код обработчика кнопки найден на странице', !!OTA_IIFE);
  // принятый образ: полный ход событий XHR — начало, ход, 100 %, ожидание, ответ 200
  const S = await otaRun([BIN], true, async (s) => {
    const x = s.xhrs[0];
    s.s0 = { dBtn: s.btn.disabled, dIn: s.input.disabled, said: s.st.textContent, bar: s.ptxt.textContent, box: s.box.style.display, added: s.added };
    s.clock = 1500; s.prog(100000, BIN.size); s.sEarly = s.ptxt.textContent;
    s.clock = 3000; s.prog(524288, BIN.size);
    s.sMid = { t: s.ptxt.textContent, v: s.bar.value, n: s.bar.attrs['aria-valuenow'], vt: s.bar.attrs['aria-valuetext'] };
    s.prog(0, 0, false); s.sNoLen = s.ptxt.textContent;
    s.sent(); s.sSent = { t: s.ptxt.textContent, said: s.st.textContent, v: s.bar.value, timers: s.timers.length };
    s.tick(3000); s.sW3 = s.ptxt.textContent;
    s.tick(56000); s.sW59 = s.ptxt.textContent;
    s.tick(2000); s.sW61 = s.ptxt.textContent;
    s.reply(200, { ok: true, message: 'образ принят, перезагрузка через 2 с' });
    s.x = x;
  });
  const x0 = S.x || {};
  check('OTA: один POST /api/ota, тело — файл, без Authorization, с подтверждением; на время передачи кнопка и выбор файла отключены, полоса показана',
    S.xhrs.length === 1 && x0.method === 'POST' && x0.url === '/api/ota' && x0.body === BIN && !JSON.stringify(x0.headers).includes('Authorization')
    && S.asked === 1 && S.s0.dBtn === true && S.s0.dIn === true && S.s0.box === '');
  check('OTA: запрос с заголовком Content-Type: application/octet-stream (без него плата отвечает 415)', x0.headers && x0.headers['Content-Type'] === 'application/octet-stream');
  check('OTA: на время передачи — предупреждение «не закрывайте вкладку» и защита от закрытия (beforeunload)',
    /Не закрывайте/.test(S.s0.said) && S.s0.added === 1 && S.added === 1);
  check('OTA: ход передачи — «NN % · X из Y МБ · V КБ/с · осталось ~N с»', S.sMid.t === '25 % · 0,5 из 2,0 МБ · 256 КБ/с · осталось ~6 с');
  check('OTA: полоса — значение, aria-valuenow и aria-valuetext совпадают с процентом и строкой хода',
    S.sMid.v === 25 && S.sMid.n === '25' && S.sMid.vt === S.sMid.t);
  check('OTA: до начала передачи полоса на нуле, в первую секунду скорость не оценивается (проценты — вниз)',
    /^0 % · 0,0 из 2,0 МБ/.test(S.s0.bar) && /^4 % · 0,1 из 2,0 МБ/.test(S.sEarly) && /считаю скорость/.test(S.sEarly) && !/КБ\/с/.test(S.sEarly));
  check('OTA: событие без известной длины полосу не меняет', S.sNoLen === S.sMid.t);
  check('OTA: после 100 % — «плата проверяет и пишет образ», запущен таймер ожидания ответа, через 3 с в строке «жду ответ платы 3 с»',
    S.sSent.v === 100 && /^100 %/.test(S.sSent.t) && /проверяет и пишет образ/.test(S.sSent.said) && S.sSent.timers === 1 && /жду ответ платы 3 с/.test(S.sW3));
  check('OTA: подсказка «дольше минуты» — не на 59 с ожидания, а на 61 с', !/дольше минуты/.test(S.sW59) && /жду ответ платы 59 с/.test(S.sW59) && /дольше минуты/.test(S.sW61));
  check('OTA: ответ 200 — текст платы, кнопка не возвращается, таймер ожидания и защита от закрытия сняты',
    /образ принят, перезагрузка через 2 с/.test(S.st.textContent) && S.st.style.color === 'var(--ok)' && S.btn.disabled === true
    && S.cleared.length === 1 && S.removed === 1 && S.ptxt.textContent === '100 % · образ принят');
  // отказы платы — её текст; коды 415/400/409/503 (часть отказов приходит до конца передачи, часть после)
  const refusals = [[415, 'тело запроса не application/octet-stream'], [400, 'это не образ прошивки'],
    [409, 'прошивка по сети — только когда плата подключена к домашней сети'], [503, 'новый образ ещё проверяется']];
  const badR = [];
  for (let i = 0; i < refusals.length; i++) {
    const [code, text] = refusals[i];
    const R = await otaRun([BIN], true, async (s) => { s.prog(16384, BIN.size); if (i % 2) s.sent(); s.reply(code, { ok: false, error: text }); });
    const good = R.st.textContent === 'Прошивка не выполнена: ' + text && R.st.style.color === 'var(--err)' && R.btn.disabled === false && R.input.disabled === false
      && R.box.style.display === 'none' && R.removed === 1 && R.xhrs.length === 1 && R.cleared.length === (i % 2) && !/Ответа платы нет/.test(R.st.textContent);
    if (!good) badR.push(code);
  }
  check('OTA: отказ платы 415/400/409/503 — её текст без пояснения «ответа платы нет», кнопка и выбор файла возвращаются, полоса скрыта, защита и таймер сняты' + (badR.length ? ' [не прошли: ' + badR.join(',') + ']' : ''), badR.length === 0);
  let R = await otaRun([BIN], true, async (s) => { s.reply(415, ''); });
  let R2 = await otaRun([BIN], true, async (s) => { s.reply(200, '<html>не JSON</html>'); });
  check('OTA: ответ без разбираемого JSON — «HTTP <код>», кнопка возвращается (и при коде 200)',
    R.st.textContent === 'Прошивка не выполнена: HTTP 415' && R.btn.disabled === false && R2.st.textContent === 'Прошивка не выполнена: HTTP 200' && R2.btn.disabled === false);
  // сетевая ошибка: отказ до приёма образа при теле больше 16 КиБ (плата закрывает соединение) — браузер может не отдать ответ (не проверено в браузере)
  R = await otaRun([BIN], true, async (s) => { s.prog(1048576, BIN.size); s.fail(); });
  const rt = R.st.textContent;
  check('OTA: сетевая ошибка при передаче — называет процент, «ответа платы нет», причины (не тот файл; проверка нового образа; «подождите 5 минут» — только после недавней прошивки; связь и сигнал Wi-Fi), отметку «в браузере не проверено»',
    /сетевая ошибка на 50 % передачи/.test(rt) && /Ответа платы нет/.test(rt) && /проверка нового образа/.test(rt)
    && rt.includes('не тот файл (нужен radex-gw-idf.bin, не firmware.factory.bin)')
    && rt.includes('если плата уже прошивалась по Wi-Fi меньше 5 минут назад — подождите 5 минут')
    && /уровень сигнала Wi-Fi/.test(rt) && /в браузере не проверено/.test(rt) && !/\/api\/system/.test(rt));
  check('OTA: сетевая ошибка — кнопка и выбор файла возвращаются, полоса скрыта, защита снята',
    R.btn.disabled === false && R.input.disabled === false && R.box.style.display === 'none' && R.removed === 1 && R.st.style.color === 'var(--err)');
  R = await otaRun([BIN], true, async (s) => { s.prog(BIN.size, BIN.size); s.sent(); s.tick(5000); s.fail(); });
  check('OTA: обрыв после передачи — «после передачи образа», образ мог быть принят: версию проверить в /api/system, таймер ожидания снят',
    /сетевая ошибка после передачи образа/.test(R.st.textContent) && /перезагрузится сама/.test(R.st.textContent) && /\/api\/system/.test(R.st.textContent)
    && R.cleared.length === 1 && R.btn.disabled === false);
  R = await otaRun([BIN], true, async (s) => { s.prog(262144, BIN.size); s.abort(); });
  check('OTA: прерванный запрос (abort) — как сетевая ошибка', !R.abortMissing && /сетевая ошибка на 12 % передачи/.test(R.st.textContent) && R.btn.disabled === false);
  R = await otaRun([BIN], true, async () => {}, true);
  check('OTA: send() бросил исключение — сетевая ошибка на 0 %, обработчик не падает, кнопка возвращается',
    !R.err && /сетевая ошибка на 0 % передачи/.test(R.st.textContent) && R.btn.disabled === false && R.removed === 1);
  R = await otaRun([BIN], false, async () => {});
  check('OTA: без подтверждения — запроса нет, кнопка не отключена', R.xhrs.length === 0 && R.asked === 1 && R.btn.disabled === false && R.added === 0);
  R = await otaRun([], true, async () => {});
  check('OTA: файл не выбран — запроса и вопроса нет, просьба выбрать файл', R.xhrs.length === 0 && R.asked === 0 && /Выберите файл/.test(R.st.textContent));
  // чистые функции
  const u1 = Q.otaProgressInfo(2097152, 2097152, 9000), u2 = Q.otaProgressInfo(5, 0, 5000), u3 = Q.otaProgressInfo(3000000, 2097152, 5000);
  check('OTA: строка хода на 100 % без скорости; общий размер 0 — 0 %, без деления; переданное больше общего — не больше 100 %',
    u1.pct === 100 && u1.text === '100 % · 2,0 из 2,0 МБ' && u2.pct === 0 && u3.pct === 100);
  // разметка: доступность, подсказка и ссылка на GitHub, прежний метод — fetch для /api/ota не вернулся
  const hint = (src.match(/<div class="sub" id="ota-hint"[\s\S]*?<\/div>/) || [''])[0];
  const link = (hint.match(/<a [^>]*>/) || [''])[0];
  check('OTA: разметка — полоса с role=progressbar и aria-valuemin/max/now, текст состояния в role=status aria-live=polite',
    /<progress id="ota-progress"[^>]*role="progressbar"[^>]*aria-valuemin="0"[^>]*aria-valuemax="100"[^>]*aria-valuenow="0"/.test(src)
    && /id="ota-status" role="status" aria-live="polite"/.test(src));
  check('OTA: подсказка у кнопки — нужен radex-gw-idf.bin (не firmware.factory.bin), плата сама не скачивает',
    /radex-gw-idf\.bin/.test(hint) && /не <code>firmware\.factory\.bin<\/code>/.test(hint) && /Плата сама ничего не скачивает/.test(hint));
  check('OTA: ссылка «Скачать прошивку (radex-gw-idf.bin) с GitHub» — на релизы radex-esp32, target=_blank, rel=noopener noreferrer',
    link.includes('href="https://github.com/VibeEngineering-LLC/radex-esp32/releases"') && link.includes('target="_blank"') && link.includes('rel="noopener noreferrer"')
    && /Скачать прошивку \(radex-gw-idf\.bin\) с GitHub<\/a>/.test(hint));
  check('OTA: на странице нет запроса fetch к /api/ota (ход передачи — только через XMLHttpRequest) и нет поля пароля прошивки, файл — .bin',
    !/fetch\(\s*'\/api\/ota'/.test(src) && !/id="ota-pass/.test(src) && /id="ota-file"[^>]*accept="\.bin"/.test(src));
  console.log(`окно проверки образа: провалов ${fail}`);
  process.exit(fail);
}
main().catch(e => { console.log('RED   исключение: ' + e.message); process.exit(fail + 1); });
