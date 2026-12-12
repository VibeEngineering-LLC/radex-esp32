// тексты и состояния блока «Загрузить весь архив (USB)» на странице. Чистые функции берутся из
// web/index.src.html как есть (между маркерами), проводка — проверкой наличия в исходнике.
// Запуск: node test/host/test_archive_ui.js [путь к index.src.html] -> exit code = число провалов.
const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
const a = src.indexOf('/* v1.14.0: полная загрузка архива прибора по USB');
const b = src.indexOf('/* v1.14.0: конец чистых функций архива */');
if (a < 0 || b < a) { console.log('RED   блок чистых функций архива не найден'); process.exit(1); }
const f = new Function(src.slice(a, b) + '; return { archiveActive, archiveErrText, archiveEta, archiveMinutes, archiveReasonText, archiveStatusText, archiveConfirmText, archiveReplaceConfirmText, archiveReplaceDoneText, archiveReplaceNothing };')();
const fits = { total: 278, cap: 28345, sessions: 2, chain_ok: true, newest: 0 };
const big = { total: 52560, cap: 28345, sessions: 40, chain_ok: false, newest: 1789000000 };
const rep = { rlo: 1789500000, rhi: 1789800000, novel: 401, hdel: 73, hadd: 401, hsame: 5, tdel: 2, tnew: 3, tsame: 7 };
const cases = [
  ['активны preview/read/dedup/write', ['preview', 'read', 'dedup', 'write'].every(x => f.archiveActive({ state: x }) === true)],
  ['неактивны idle/preview_ok/done/err/cancelled и null', ['idle', 'preview_ok', 'done', 'err', 'cancelled'].every(x => f.archiveActive({ state: x }) === false) && f.archiveActive(null) === false],
  ['чтение: прочитано/всего и остаток', f.archiveStatusText({ state: 'read', read: 440, want: 52560, eta_s: 1500 }) === 'Чтение архива: 440 из 52560, осталось около 25 мин. Опрос прибора на это время приостановлен.'],
  ['чтение без оценки времени', !f.archiveStatusText({ state: 'read', read: 0, want: 278, eta_s: 0 }).includes('осталось')],
  ['остаток меньше 90 с — в секундах', f.archiveEta(45) === '45 с' && f.archiveEta(90) === '2 мин' && f.archiveEta(1500) === '25 мин'],
  ['запись: добавлено из новых', f.archiveStatusText({ state: 'write', added: 640, new: 40000 }) === 'Запись в историю: 640 из 40000'],
  ['готово: добавлено, дубли, плохое время', f.archiveStatusText({ state: 'done', added: 100, new: 100, dup: 178, bad: 2 }) === 'Готово: добавлено 100, уже было в истории 178, с недопустимым временем 2.'],
  ['готово без новых записей', f.archiveStatusText({ state: 'done', added: 0, new: 0, dup: 278, bad: 0 }) === 'Готово: новых записей нет (в истории уже есть 278).'],
  ['отмена до записи — ничего не записано', f.archiveStatusText({ state: 'cancelled', added: 0 }) === 'Отменено, в историю ничего не записано.'],
  ['отмена посреди записи — сказано, что записано и что делать', f.archiveStatusText({ state: 'cancelled', added: 640 }).includes('записано 640') && f.archiveStatusText({ state: 'cancelled', added: 640 }).includes('дубли')],
  ['ошибка чтения — «ничего не записано»', f.archiveStatusText({ state: 'err', err: 'seq', added: 0 }).endsWith('В историю ничего не записано.') && f.archiveStatusText({ state: 'err', err: 'seq' }).includes('порядок')],
  ['ошибка записи — сколько записано, без «ничего»', f.archiveStatusText({ state: 'err', err: 'write', added: 320 }) === 'Ошибка записи в историю платы (записано 320).'],
  ['неизвестный код ошибки не теряется', f.archiveErrText('zzz') === 'сбой (zzz)' && f.archiveErrText('full').includes('не поместятся')],
  ['предпросмотр: помещается — «весь архив», без «не поместится»', f.archiveConfirmText(fits).includes('Загрузить весь архив') && !f.archiveConfirmText(fits).includes('не поместится') && f.archiveConfirmText(fits).includes('278')],
  ['предпросмотр: не помещается — предлагает последние cap', f.archiveConfirmText(big).includes('Целиком не поместится') && f.archiveConfirmText(big).includes('последние 28345 записей') && f.archiveConfirmText(big).includes('список сессий неполный')],
  ['оценка времени: 52560 записей ~ 6 мин, 278 — 1 мин', f.archiveMinutes(52560) === 6 && f.archiveMinutes(278) === 1],
  ['предупреждает о необратимости и о паузе опроса', f.archiveConfirmText(fits).includes('необратимо') && f.archiveConfirmText(fits).includes('приостанавливается')],
  ['причины отказа читаемы, неизвестная — с кодом', f.archiveReasonText('usb only').includes('USB') && f.archiveReasonText('clock not synced').includes('Часы') && f.archiveReasonText('clock not synced').includes('подождите 2–3 минуты') && f.archiveReasonText('x') === 'Запрос отклонён: x'],
  // r2: слияние по времени, восстановленный порядок, новые коды ошибок
  ['слияние: подпись во время записи', f.archiveStatusText({ state: 'write', mode: 'merge', added: 0, new: 300 }) === 'Слияние 300 новых записей с историей по времени…'],
  ['дописывание: подпись прежняя', f.archiveStatusText({ state: 'write', mode: 'append', added: 64, new: 300 }) === 'Запись в историю: 64 из 300'],
  ['восстановленный порядок назван', f.archiveStatusText({ state: 'done', added: 10, new: 10, dup: 0, bad: 0, fixed: true }).endsWith('Порядок записей в истории был нарушен — восстановлен.')],
  ['восстановление без новых записей', f.archiveStatusText({ state: 'done', added: 0, new: 0, dup: 278, fixed: true }).includes('новых записей нет') && f.archiveStatusText({ state: 'done', added: 0, new: 0, dup: 278, fixed: true }).includes('восстановлен')],
  ['замер: добавлено и убрано сглаженных дублей названы', f.archiveStatusText({ state: 'done', added: 0, new: 0, dup: 278, tadd: 8, tfix: 106 }).endsWith('Файл идущего замера: добавлено 8, убрано сглаженных дублей 106.') && !f.archiveStatusText({ state: 'done', added: 0, new: 0, dup: 278, tadd: 0, tfix: 0 }).includes('замера')],
  ['плохие значения названы', f.archiveStatusText({ state: 'done', added: 5, new: 5, dup: 0, bad: 0, badv: 3 }).includes('с недопустимым значением 3')],
  ['ошибка замера: история обновлена, записано N', f.archiveStatusText({ state: 'err', err: 'test', added: 40 }).includes('Записано в историю: 40') && !f.archiveStatusText({ state: 'err', err: 'test', added: 40 }).includes('ничего')],
  ['новые коды ошибок читаемы', ['merge', 'changed', 'timeout', 'noclock', 'busy'].every(x => !f.archiveErrText(x).startsWith('сбой')) && f.archiveReasonText('bad max').includes('1 до 65536')],
  ['noclock: без часов прибора загрузка отклонена, ничего не записано', f.archiveStatusText({ state: 'err', err: 'noclock', added: 0 }).includes('часы прибора не прочитаны') && f.archiveStatusText({ state: 'err', err: 'noclock', added: 0 }).endsWith('В историю ничего не записано.')],
  // замена участка архивом
  ['замена: подтверждение называет границы, сколько удалится и добавится, необратимость', (() => {
    const t = f.archiveReplaceConfirmText(rep);
    return t.includes('Границы: с') && t.includes('удалено строк: 73') && t.includes('добавлено: 401') && t.includes('без изменений: 5') && t.includes('УДАЛЯЮТСЯ все строки') && t.includes('необратимо') && t.includes('/api/export.csv') && t.includes('идущего замера: удалено 2') && t.includes('записей архива в них: 401');
  })()],
  ['замена: нечего менять — без вопроса «Заменить»', f.archiveReplaceNothing({ hdel: 0, hadd: 0, tdel: 0, tnew: 0 }) && !f.archiveReplaceConfirmText({ rlo: 1789000000, rhi: 1789100000, hdel: 0, hadd: 0, tdel: 0, tnew: 0 }).includes('Заменить участок?')],
  ['замена: итог «Готово»', f.archiveStatusText({ state: 'done', kind: 'replace', hdel: 73, hadd: 2, hsame: 399, tdel: 2, tnew: 0, tsame: 300 }) === 'Готово: участок заменён. История: удалено 73, добавлено 2, без изменений 399. Файл идущего замера: удалено 2, добавлено 0, без изменений 300.'],
  ['замена: повторный запуск — «менять было нечего»', f.archiveStatusText({ state: 'done', kind: 'replace', hdel: 0, hadd: 0, hsame: 401, tdel: 0, tnew: 0, tsame: 300 }).includes('менять было нечего')],
  ['замена: отмена и сбои названы, «ничего не записано»', f.archiveStatusText({ state: 'cancelled', kind: 'replace', err: '' }).includes('не изменены') && f.archiveStatusText({ state: 'cancelled', kind: 'replace', err: 'partial' }).includes('файл идущего замера не заменён') && f.archiveStatusText({ state: 'err', kind: 'replace', err: 'hole' }).endsWith('Ничего не записано.') && f.archiveStatusText({ state: 'err', kind: 'replace', err: 'test' }).includes('история заменена, а файл идущего замера — нет')],
  ['замена: отказы chain/partial/hole/noclock читаемы', ['chain', 'partial', 'hole', 'noclock'].every(x => !f.archiveErrText(x).startsWith('сбой'))],
  ['замена: страница — отдельная кнопка, dry-подсчёт, затем подтверждение и старт', src.includes('id="btn-archive-replace"') && src.includes("'/api/archive/start?mode=replace&dry=1'") && src.includes("'/api/archive/start?mode=replace'") && src.includes('confirm(archiveReplaceConfirmText(s))')],
  // проводка на странице
  ['блок скрыт по умолчанию и не виден без USB', src.includes('id="archive-box" hidden') && src.includes("box.hidden = !usb;") && src.includes("data.transport === 'usb'")],
  ['кнопка стоит рядом с журналом, отмена скрыта', src.indexOf('id="btn-archive"') > src.indexOf('id="btn-journal-refresh"') && src.includes('id="btn-archive-cancel" hidden')],
  ['diagTick обновляет видимость блока', src.includes('archiveUpdateVisibility();')],
  ['подтверждение перед стартом, start с max при нехватке места', src.includes('confirm(archiveConfirmText(s))') && src.includes("'/api/archive/start' + (max ? '?max=' + max : '')")],
  ['предпросмотр и отмена идут на свои маршруты', src.includes("'/api/archive/preview'") && src.includes("'/api/archive/cancel'")],
];
let fail = 0;
for (const [name, ok] of cases) { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); }
console.log(`архив (страница): красных ${fail} из ${cases.length}`);
process.exit(fail);
