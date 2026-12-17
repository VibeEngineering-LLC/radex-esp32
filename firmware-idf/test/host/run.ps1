# host tests of the NUS journal (gcc from espressif/idf:v6.1 image).
# Usage: pwsh -File test/host/run.ps1   -> exit code = number of failed test binaries (0 = all green)
$fw = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path))
# core.autocrlf=true gives this file CRLF, and the here-string then carries CR into bash inside docker
# ("-Imain<CR>": no test binary compiles, exit code 2 looks like "2 failed"). CR is stripped before docker.
$body = @'
set -u; f=0; n=0; W="-std=c99 -Wall -Wextra -Werror -Imain"
t() { o=$1; a=$2; shift 2; if gcc $W -o /tmp/$o "$@" -lm; then n=$((n+1)); /tmp/$o $a || f=$((f+1)); else echo "COMPILE FAILED: $o"; f=$((f+1)); fi; }
t tp "" test/host/test_journal_parse.c main/radex_journal_parse.c
t tt "" test/host/test_journal_track.c main/radex_journal_track.c main/radex_journal_parse.c
t tl "" test/host/test_target_label.c main/target_label.c
t tm "" test/host/test_radon_method.c
t tu "" test/host/test_label_utf8.c main/label_utf8.c
t tg "" test/host/test_radon_test_guard.c
t tjc "" test/host/test_journal_calib.c
t thc "" test/host/test_http_cache.c
t tgh "" test/host/test_ota_gh.c
t tcc "" test/host/test_cnt_cache.c
if [ -f test/host/radex_usb_vectors.txt ]; then t tue test/host/radex_usb_vectors.txt test/host/test_radex_ekosf.c main/radex_ekosf.c; else echo "SKIP: tue (radex_usb_vectors.txt нет в репозитории)"; fi
if [ -f test/host/radex_usb_vectors.txt ]; then t tus test/host/radex_usb_vectors.txt test/host/test_radex_sessions.c main/radex_ekosf.c main/radex_journal_parse.c; else echo "SKIP: tus (radex_usb_vectors.txt нет в репозитории)"; fi
t tar "" test/host/test_radex_archive.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t thm "" test/host/test_hist_merge.c main/hist_merge.c
t thr "" test/host/test_hist_reconcile.c main/hist_merge.c
t tsw "" test/host/test_hist_swap.c main/hist_swap.c
t trp "" test/host/test_hist_replace.c main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c
t tlm "" test/host/test_live_match.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t thb "" test/host/test_radex_hdr_b3.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t trg "" test/host/test_radex_ring.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t txl "" test/host/test_xlog_part.c
t txr "" test/host/test_xlog_rec.c
t txg "" test/host/test_xlog_ring.c
t txs "" test/host/test_xlog_sync.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t txh "" test/host/test_xh_stream.c main/hist_merge.c
t txi "" test/host/test_xh_import.c main/hist_merge.c
t txw "" test/host/test_xh_wrap.c main/hist_merge.c
t thw "" test/host/test_hist_wr.c
t thy "" test/host/test_hist_wr_retry.c
t tfg "" test/host/test_fs_guard.c -Wl,--wrap=fflush -Wl,--wrap=fsync -Wl,--wrap=fclose
t tvg "" test/host/test_v145_gate.c
t tha "" test/host/test_hist_agg.c
t tds "" test/host/test_dev_session.c
t tot "" test/host/test_ota_check.c
t txf "" test/host/test_xh_fast.c main/hist_merge.c -O2
t trb "" test/host/test_hist_rebase.c main/hist_merge.c
t tsp "" test/host/test_hist_spiffs.c main/hist_merge.c
t trw "" test/host/test_hist_row.c main/hist_merge.c
t tsg "" test/host/test_src_gate.c
t tho "" test/host/test_hist_out.c
# v1.14.5: main/radon_stats.c whole (unity build) on ESP-IDF stubs test/host/stubs; firmware-only warnings relaxed (IDF flags differ)
t trs "" test/host/test_rs_behav.c main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c main/label_utf8.c -std=gnu99 -Wno-unused-variable -Wno-unused-parameter -Wno-sign-compare -Itest/host/stubs -Wl,--wrap=fopen -Wl,--wrap=fsync
# rc9: USB branch of radon_stats.c (review B1: it was not compiled by host tests) + review B2-B6 regressions
t tru "" test/host/test_rs_usb.c main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c main/label_utf8.c -std=gnu99 -DCONFIG_RADEX_VARIANT_USB=1 -Wno-unused-variable -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Itest/host/stubs
t tes "" test/host/test_e2_sync.c main/radex_archive.c main/hist_merge.c main/radex_ekosf.c main/radex_journal_parse.c
t tex "" test/host/test_e2_xh.c main/hist_merge.c
# rc15: storage findings 1-6 of the external audit - ring on a flash model, main/xlog.c whole (USB) on stubs
t txo "" test/host/test_xlog_store.c -O2 -Wno-unused-function
t txu "" test/host/test_xlog_usb.c main/hist_merge.c -O2 -std=gnu99 -DCONFIG_RADEX_VARIANT_USB=1 -Wno-unused-variable -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Itest/host/stubs
# opt2 (review of opt1, P-3): handler bodies cut verbatim from main/web_server.c and main/radon_stats.c, httpd/NVS/heap stubs
if sh test/host/ws_extract.sh . /tmp/wsx; then t two "" test/host/test_ws_out.c main/hist_merge.c -I/tmp/wsx -Wl,--wrap=fopen -Wl,--wrap=fclose; else f=$((f+1)); fi
# rc13: USB history readers — cursor against the CSV path, same handler/assess/agg source compiled twice
if sh test/host/xit_extract.sh . /tmp/xit; then t txit "" test/host/test_xh_it.c main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c main/label_utf8.c -std=gnu99 -DCONFIG_RADEX_VARIANT_USB=1 -Wno-unused-variable -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Itest/host/stubs -I/tmp/xit; else f=$((f+1)); fi
# rc15 (находки 7-12): расчёт, импорт, прореживание и выбор даты на фикстуре test_xh_it.c с отказом записи (rc15_fix.c) и заглушкой NVS (rc15_fixb.c)
RC15F='-std=gnu99 -DCONFIG_RADEX_VARIANT_USB=1 -Wno-unused-variable -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Wno-error -Itest/host/stubs -I/tmp -I/tmp/xit'
if sh test/host/xit_extract.sh . /tmp/xit; then sed 's/int xlog_append_rec(const uint8_t rec\[32\]) { (void)rec; return 0; }/static int calls, fail_at; int xlog_append_rec(const uint8_t rec[32]) { (void)rec; return ++calls==fail_at?-1:0; }/' test/host/test_xh_it.c > /tmp/rc15_fix.c; sed -n '/^static char t_ast_blob/,/^#define nvs_set_blob/p' test/host/test_rs_behav.c > /tmp/blob.inc; sed '/^#include "radon_stats.c"/i #include "blob.inc"' /tmp/rc15_fix.c > /tmp/rc15_fixb.c; RS='main/hist_merge.c main/hist_swap.c main/radex_archive.c main/radex_ekosf.c main/radex_journal_parse.c main/label_utf8.c'; t trc "" test/host/test_rc15_calc.c $RS $RC15F; t tru2 "" test/host/test_rc15_usb.c $RS $RC15F; t trcl "" test/host/test_rc15_clear.c $RS $RC15F; t tra "" test/host/test_rc15_all.c $RS $RC15F; t trmd "" test/host/test_rc15_median.c $RS $RC15F; if sh test/host/imp_extract.sh; then t trim "" test/host/test_rc15_impcode.c $RS $RC15F; else f=$((f+1)); fi; else f=$((f+1)); fi
echo "C-TESTS: built=$n failed=$f"
[ $n -gt 0 ] || { echo "FATAL: no C test binary was built (CRLF in the script? gcc missing?)"; exit 99; }
exit $f
'@ -replace "`r", ""
# боевой вход теста замены (резервные копии платы, только чтение) монтируется, если папка есть; иначе тест печатает SKIP
$bk = Join-Path (Split-Path -Parent (Split-Path -Parent $fw)) 'backups'
if (Test-Path $bk) {
    docker run --rm --entrypoint bash -v "${fw}:/p" -v "${bk}:/backups:ro" -w /p espressif/idf:v6.1 -c $body
} else {
    docker run --rm --entrypoint bash -v "${fw}:/p" -w /p espressif/idf:v6.1 -c $body
}
$f = $LASTEXITCODE
if ($f -eq 99) { Write-Host "FATAL: host C tests did not build at all - see message above"; exit 99 }
# R7: JS host tests (page-source tests) run on the host node, not in the docker image.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
node "$here/test_current_session.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_journal_poll.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_archive_ui.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_page_partial.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_page_csv.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_results_table.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_chosen_start.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_chart_start.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_ota_refuse.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_page_poll.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_chart_raf.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_page_storage.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_variant_ui.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_rc15_page.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_rc15_all.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
node "$here/test_rc15_median.js" | Out-Host; if ($LASTEXITCODE -ne 0) { $f += $LASTEXITCODE }
exit $f
