const fs = require('fs'), path = require('path');
const src = fs.readFileSync(process.argv[2] || path.join(__dirname, '../../web/index.src.html'), 'utf8');
function grab(name) { let i = src.indexOf('function ' + name + '('); let k = src.indexOf('{', i), d = 0;
  for (; k < src.length; k++) { if (src[k] === '{') d++; else if (src[k] === '}' && --d === 0) break; } return src.slice(i, k + 1); }
let fails = 0;
function check(c, m) { console.log((c ? 'ok    ' : 'RED   ') + m); if (!c) fails++; }

const names = ['historyWeight','historyMeasurements','medianStepSec','measStepSec','formatStepShort','deviceSessionOf','mainStartOf','historyStepSec','resultsTableData'];
const mk = new Function('stats','history','document','annualRange','formatTestDuration','pageMeanValue', names.map(grab).join('\n') + '\nreturn {mainStartOf, measStepSec, formatStepShort, rows: resultsTableData};');

const OWN = 1792098000, DEV = 1790165820, FIRST = 1792098290;
const stOwn  = {assess:{choice:'own',choice_from:OWN}, test:{start:FIRST, source:'device', dev_start:DEV}};
const stSess = {assess:{choice:'session',choice_from:DEV}, test:{start:FIRST, source:'device', dev_start:DEV}};
const stNone = {assess:{choice:'none',verdict:'unset'}, test:{start:FIRST, source:'device', dev_start:DEV}};

const points = Array.from({length:300},(_,i)=>({t:FIRST+i*17400,r:80,c:25,h:40}));
const history = {points, total:8700, full:{w:8700, wc:8700, wh:8700, med:600, medc:600, medh:600, first:FIRST, last:FIRST+299*17400}};

function mkWith(st){ return mk(st, history, {getElementById:()=>({textContent:'1'})}, ()=>null, s=>String(s), null); }

const apiOwn = mkWith(stOwn);
const apiSess = mkWith(stSess);
const apiNone = mkWith(stNone);

// 1
var r1 = apiOwn.mainStartOf({from:DEV,label:'сеанс прибора'}, stOwn);
check(r1.from === OWN && r1.label === 'своя дата', 'mainStartOf own -> своя дата');

// 2
var r2 = apiSess.mainStartOf({from:DEV,label:'сеанс прибора'}, stSess);
check(r2.from === DEV && r2.label === 'сеанс прибора', 'mainStartOf session -> сеанс прибора');

// 3
var cs = {from:0, label:'x'};
check(apiNone.mainStartOf(cs, stNone) === cs && apiNone.mainStartOf(cs, null) === cs, 'mainStartOf none/null -> тот же объект');

// 4
var s8700 = apiOwn.measStepSec(points, 8700);
check(apiOwn.formatStepShort(s8700) === '10 мин', 'measStepSec(300,8700) -> 10 мин');
check(apiOwn.measStepSec(points, 300) === 17400, 'measStepSec(pts,300) === 17400');
check(apiOwn.measStepSec([], 0) === 0, 'measStepSec([],0) === 0');

function findRow(fn, label){ return fn().find(function(r){ return r[0] === label; }); }

// 5
var rows5 = apiOwn.rows;
check(!findRow(rows5,'Начало сеанса прибора') && !findRow(rows5,'Данные с') && !!findRow(rows5,'Начало теста'), 'rows own: нет сеанса/данных с, есть начало теста');

// 6
var last = points[points.length-1];
var rDur = findRow(apiOwn.rows,'Продолжительность теста');
var rCnt = findRow(apiOwn.rows,'Количество измерений');
var rInt = findRow(apiOwn.rows,'Интервал измерений');
check(
  rDur && rDur[1] === String(last.t - FIRST) &&
  rCnt && rCnt[1] === '8700' &&
  rInt && rInt[1] === '10 мин' && rInt[2] === '10 мин' && rInt[3] === '10 мин',
  'rows own: продолжительность/кол-во/интервал');

// 7
var rows7 = apiNone.rows;
var rSess = findRow(rows7,'Начало сеанса прибора');
var expDate = new Date(DEV*1000).toLocaleDateString('ru-RU');
check(
  rSess && rSess[1] === expDate &&
  !!findRow(rows7,'Данные с') &&
  !findRow(rows7,'Начало теста'),
  'rows none: сеанс прибора + данные с, нет начала теста');

// 8
(function(){
  var code = grab('updateChartNote');
  var note = {textContent:''};
  var doc = {getElementById:function(){ return note; }};
  var h = {points:[{t:FIRST}], total:5, from:OWN};

  var f1 = new Function('history','mainHistoryLabel','document','historyMeasurements','medianStepNote','testSpanNote','renderResultsTable',
    code + '\nupdateChartNote();')(
    h, 'своя дата', doc, function(){ return 5; }, function(){ return ''; }, function(){ return ''; }, function(){});

  check(
    note.textContent.indexOf('с ' + new Date(OWN*1000).toLocaleDateString('ru-RU')) === 0 &&
    note.textContent.indexOf('сеанса') === -1,
    'updateChartNote: своя дата');

  note.textContent = '';
  var f2 = new Function('history','mainHistoryLabel','document','historyMeasurements','medianStepNote','testSpanNote','renderResultsTable',
    code + '\nupdateChartNote();')(
    h, 'сеанс прибора', doc, function(){ return 5; }, function(){ return ''; }, function(){ return ''; }, function(){});

  check(
    note.textContent.indexOf('с начала сеанса прибора') === 0,
    'updateChartNote: сеанс прибора');
})();

// 9
(function(){
  var counter = {n:0};
  var code = grab('applyDeviceSession');
  var fn = new Function('counter',
    'let deviceSessionFrom=' + DEV + ', mainChoiceFrom=0, testsCacheLoaded=true, series=[];' +
    'const window={};' +
    'function deviceSessionOf(){return ' + DEV + ';}' +
    'function loadInitialHistory(){counter.n++;}' +
    'function showSessionPreset(){}' +
    'function renderTestsPanel(){}' +
    code + '\nreturn applyDeviceSession;')(counter);

  fn(stNone);
  check(counter.n === 0, 'applyDeviceSession stNone -> n=0');
  fn(stOwn);
  check(counter.n === 1, 'applyDeviceSession stOwn -> n=1');
  fn(stOwn);
  check(counter.n === 1, 'applyDeviceSession stOwn повтор -> n=1');
})();

// 10
var astartCode = grab('astartSave');
check(
  astartCode.indexOf("fetch('/api/stats'") !== -1 &&
  astartCode.indexOf('applyAssess(s.assess, false)') !== -1 &&
  astartCode.indexOf('updateAllData()') !== -1 &&
  astartCode.indexOf('Сохранено') === -1,
  'astartSave: fetch/applyAssess/updateAllData, без Сохранено');

// 11
var loadHist = grab('loadHistoryRange');
check(loadHist.indexOf('seq !== loadHistoryRange.seq') !== -1, 'loadHistoryRange: seq check');

process.exit(fails);
