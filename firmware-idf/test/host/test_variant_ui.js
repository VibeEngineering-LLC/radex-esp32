// v1.14.6: вариант страницы — USB без разделов Bluetooth, universal как раньше.

const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8').replace(/\r\n/g, '\n');
let fail = 0; const check = (name, ok) => { if (!ok) fail++; console.log(`${ok ? 'GREEN' : 'RED  '} ${name}`); };

const startMarker = '/* v1.14.6: чистые функции варианта сборки */';
const endMarker = '/* v1.14.6: конец чистых функций варианта сборки */';
const si = src.indexOf(startMarker);
const ei = src.indexOf(endMarker);
if (si === -1 || ei === -1 || ei <= si) { console.log('RED  блок чистых функций не найден'); process.exit(1); }
const block = src.substring(si + startMarker.length, ei);
const P = new Function(block + '; return { otaFileName, otaCrossgrade, otaCrossText, applyVariant };')();

const scriptIdx = src.indexOf('<script>');
const htmlPart = scriptIdx !== -1 ? src.substring(0, scriptIdx) : src;

const btTags = htmlPart.match(/<[a-z0-9]+[^<>]*\sdata-bt(?=[\s>])[^<>]*>/g) || [];
const titleTags = htmlPart.match(/<[a-z0-9]+[^<>]*\sdata-bt-title(?=[\s>])[^<>]*>/g) || [];

let hintInit = '';
const hintPos = src.indexOf('id="ota-hint"');
if (hintPos !== -1) {
  const closeDiv = src.indexOf('</div>', hintPos);
  hintInit = src.substring(hintPos, closeDiv !== -1 ? closeDiv : hintPos);
}

function fakeDoc() {
  const bt = btTags.map(() => ({ style: { display: '' }, textContent: 'x' }));
  const titles = titleTags.map(() => ({ style: { display: '' }, textContent: 'x' }));
  const hint = { innerHTML: hintInit };
  return {
    querySelectorAll(sel) {
      if (sel === '[data-bt]') return bt;
      if (sel === '[data-bt-title]') return titles;
      return [];
    },
    getElementById(id) {
      if (id === 'ota-hint') return hint;
      return null;
    }
  };
}

// 1. USB: bt скрыты
let d1 = fakeDoc();
P.applyVariant('usb', d1);
const bt1 = d1.querySelectorAll('[data-bt]');
check('USB: все data-bt скрыты, bt.length >= 2', bt1.length >= 2 && bt1.every(el => el.style.display === 'none'));

// 2. USB: titles
const titles1 = d1.querySelectorAll('[data-bt-title]');
check('USB: titles = «Журнал прибора», titles.length === 2', titles1.length === 2 && titles1.every(el => el.textContent === 'Журнал прибора'));

// 3. USB: hint
const hint1 = d1.getElementById('ota-hint').innerHTML;
check('USB: hint содержит radex-gw-idf-usb.bin и не содержит radex-gw-idf.bin', hint1.includes('radex-gw-idf-usb.bin') && !hint1.includes('radex-gw-idf.bin'));
P.applyVariant('usb', d1);
check('USB: повторный applyVariant не меняет hint', d1.getElementById('ota-hint').innerHTML === hint1);

// 4. universal / undefined: ничего не меняется
let d2 = fakeDoc();
const h2before = d2.getElementById('ota-hint').innerHTML;
P.applyVariant('universal', d2);
check('universal: ничего не меняется',
  d2.querySelectorAll('[data-bt]').every(el => el.style.display === '' && el.textContent === 'x') &&
  d2.querySelectorAll('[data-bt-title]').every(el => el.textContent === 'x') &&
  d2.getElementById('ota-hint').innerHTML === h2before);

let d3 = fakeDoc();
const h3before = d3.getElementById('ota-hint').innerHTML;
P.applyVariant(undefined, d3);
check('undefined: ничего не меняется',
  d3.querySelectorAll('[data-bt]').every(el => el.style.display === '' && el.textContent === 'x') &&
  d3.querySelectorAll('[data-bt-title]').every(el => el.textContent === 'x') &&
  d3.getElementById('ota-hint').innerHTML === h3before);

// 5. Разметка: Прибор (MAC), bt-enabled, scan-content
let macTagIdx = -1;
for (const tag of btTags) {
  const i = htmlPart.indexOf(tag);
  if (i === -1) continue;
  const after = htmlPart.substring(i + tag.length, i + tag.length + 200);
  if (after.includes('Прибор (MAC)')) { macTagIdx = i; break; }
}
check('разметка: data-bt + «Прибор (MAC)» в пределах 200 символов', macTagIdx !== -1);

let hasBtEnabled = false;
if (macTagIdx !== -1) {
  const tagLen = btTags.reduce((mx, t) => Math.max(mx, t.length), 0);
  const nextCard = htmlPart.indexOf('<div class="card">', macTagIdx + tagLen);
  const between = htmlPart.substring(macTagIdx + tagLen, nextCard !== -1 ? nextCard : htmlPart.length);
  hasBtEnabled = between.includes('id="bt-enabled"');
}
check('разметка: id="bt-enabled" между data-bt и следующим card', hasBtEnabled);

check('разметка: data-bt с id="scan-content" существует', btTags.some(t => t.includes('id="scan-content"')));

// 6. Разметка: (BLE) только в data-bt-title
const noComments = htmlPart.replace(/<!--[\s\S]*?-->/g, '');
const bleRe = /\(BLE\)/g;
let allBleOk = true;
let m;
while ((m = bleRe.exec(noComments)) !== null) {
  const before = noComments.substring(0, m.index);
  const lastOpen = before.lastIndexOf('<');
  const curTag = before.substring(lastOpen);
  if (!curTag.includes('data-bt-title')) { allBleOk = false; break; }
}
check('разметка: каждое (BLE) в элементе data-bt-title', allBleOk);

// 7-8. Страница: строки
check('страница: guard getJson /api/scan', src.includes("window.__variant === 'usb' ? null : await getJson('/api/scan')"));
check('страница: вызов applyVariant(window.__variant, document)', src.includes("applyVariant(window.__variant, document)"));

// 9. otaFileName
check('otaFileName usb → radex-gw-idf-usb.bin', P.otaFileName('usb') === 'radex-gw-idf-usb.bin');
check('otaFileName universal → radex-gw-idf.bin', P.otaFileName('universal') === 'radex-gw-idf.bin');
check('otaFileName undefined → radex-gw-idf.bin', P.otaFileName(undefined) === 'radex-gw-idf.bin');

// 10. otaCrossgrade
check('otaCrossgrade (universal, usb.bin) → usb', P.otaCrossgrade('universal', 'radex-gw-idf-usb.bin') === 'usb');
check('otaCrossgrade (universal, usb (1).bin) → usb', P.otaCrossgrade('universal', 'radex-gw-idf-usb (1).bin') === 'usb');
check('otaCrossgrade (universal, idf.bin) → ""', P.otaCrossgrade('universal', 'radex-gw-idf.bin') === '');
check('otaCrossgrade (usb, idf.bin) → ble', P.otaCrossgrade('usb', 'radex-gw-idf.bin') === 'ble');
check('otaCrossgrade (usb, idf (1).bin) → ble', P.otaCrossgrade('usb', 'radex-gw-idf (1).bin') === 'ble');
check('otaCrossgrade (usb, usb.bin) → ""', P.otaCrossgrade('usb', 'radex-gw-idf-usb.bin') === '');
check('otaCrossgrade (usb, factory.bin) → ""', P.otaCrossgrade('usb', 'firmware.factory.bin') === '');
check('otaCrossgrade (undefined, usb.bin) → ""', P.otaCrossgrade(undefined, 'radex-gw-idf-usb.bin') === '');

// 11. otaCrossText
check('otaCrossText usb содержит «по USB»', P.otaCrossText('usb').includes('по USB'));
check('otaCrossText ble содержит «Bluetooth»', P.otaCrossText('ble').includes('Bluetooth'));
check('otaCrossText usb ≠ ble', P.otaCrossText('usb') !== P.otaCrossText('ble'));

// 12. Обработчик кнопки
check('обработчик: /api/ota?crossgrade= + xg', src.includes("'/api/ota?crossgrade=' + xg"));
check('обработчик: confirm оtaCrossText', src.includes("if (!confirm(xg ? otaCrossText(xg) :"));

console.log(`test_variant_ui: ${fail} fail(s)`);
process.exit(fail);
