// полная загрузка архива прибора по USB — чистая логика (см. radex_archive.h).
#include "radex_archive.h"
#include "journal_calib.h"   // RADON_TIME_MIN / RADON_TIME_MAX
#include <string.h>
#include <math.h>

// Ожидаемая следующая запись потока: сессия и номер внутри неё. Перечисленные в заголовке сессии проверяются строго
// (номер известен из count), неперечисленные (если сессий больше 26) — по цепочке: номер первой записи сессии не
// известен (idx == 0), дальше он убывает на 1, после номера 1 ожидается предыдущая сессия.
typedef struct {
    const radex_arch_hdr_t *h;
    uint8_t  si;      // индекс текущей перечисленной сессии
    uint16_t sess;    // ожидаемая сессия
    uint16_t idx;     // ожидаемый номер записи в сессии; 0 — не известен
    bool     loose;   // ушли за перечисленные сессии
    bool     done;    // ожидать больше нечего
} exp_t;

// Пропустить перечисленные сессии без записей.
static void exp_skip_empty(exp_t *e)
{
    while (!e->loose && !e->done && e->idx == 0) {
        if (e->si + 1 < e->h->n_sess) {
            e->sess = e->h->sess[e->si].prev_session;
            e->si++;
            e->idx = e->h->sess[e->si].count;
        } else if (e->h->chain_ok) {
            e->done = true;
        } else {
            e->loose = true;
            e->sess = e->h->sess[e->si].prev_session;
        }
    }
}

static void exp_init(exp_t *e, const radex_arch_hdr_t *h)
{
    e->h = h;
    e->si = 0;
    e->sess = h->cur_session;
    e->idx = h->sess[0].count;
    e->loose = false;
    e->done = false;
    exp_skip_empty(e);
}

static bool exp_match(const exp_t *e, const radex_arch_rec_t *r)
{
    if (e->done) return false;
    if (r->idx == 0 || r->raw0 != e->sess) return false;
    if (e->idx != 0 && r->idx != e->idx) return false;
    return true;
}

// Вызывается после принятой записи r.
static void exp_advance(exp_t *e, const radex_arch_rec_t *r)
{
    if (r->idx > 1) {
        e->idx = (uint16_t)(r->idx - 1);
        return;
    }
    // сессия исчерпана
    if (e->loose) {
        if (e->sess == 0) {
            e->done = true;
        } else {
            e->sess--;
            e->idx = 0;
        }
        return;
    }
    if (e->si + 1 < e->h->n_sess) {
        e->sess = e->h->sess[e->si].prev_session;
        e->si++;
        e->idx = e->h->sess[e->si].count;
        exp_skip_empty(e);
    } else if (e->h->chain_ok) {
        e->done = true;
    } else {
        e->loose = true;
        if (e->sess == 0) {
            e->done = true;
        } else {
            e->sess = e->h->sess[e->si].prev_session;
            e->idx = 0;
        }
    }
}

/* сводка архива из заголовка */
static int arch_info(const radex_arch_hdr_t *h, radex_arch_info_t *info)
{
    memset(info, 0, sizeof(*info));
    uint32_t sum = 0;
    for (uint8_t i = 0; i < h->n_sess; i++)
        sum += h->sess[i].count;
    info->last_gidx   = h->last_gidx;
    info->cur_session = h->cur_session;
    info->n_sess      = h->n_sess;
    info->chain_ok    = h->chain_ok;
    info->newest_t    = (h->n_sess > 0u) ? h->sess[0].end_s2000 : 0u;
    uint32_t total = (uint32_t)h->last_gidx + 1u;
    if (h->n_sess == 0u)
        return RADEX_ARCH_ERR_HEADER;
    if (h->chain_ok && sum == 0u)
        return RADEX_ARCH_ERR_EMPTY;
    if (h->chain_ok)
        info->ring = radex_arch_sum_wrapped(sum, h->last_gidx);
    else
        info->ring = (h->last_gidx < RADEX_ARCH_RING && sum > total && sum >= RADEX_ARCH_RING);
    if (!info->ring) {
        if ((h->chain_ok && sum != total) || (!h->chain_ok && sum > total))
            return RADEX_ARCH_ERR_HEADER;
        info->total = total;
    } else {
        info->total = (sum < RADEX_ARCH_RING) ? sum : RADEX_ARCH_RING;
    }
    return RADEX_ARCH_OK;
}

/* записью затёрла старейшую, а читается уже новее заголовка */
static bool exp_wrapped(const radex_arch_hdr_t *h, const radex_arch_info_t *info,
                        const radex_arch_rec_t *r, uint32_t newest_t)
{
    return info->ring
        && info->want == info->total
        && info->read + 22u >= info->want
        && r->raw0 == h->cur_session
        && r->idx > h->sess[0].count
        && r->time_s2000 > newest_t;
}

/* число ведущих строк, подлежащих отсечке при перезаписи кольца */
uint32_t radex_arch_ring_trim(const radon_arch_row_t *rows, uint32_t nn, int lag_s)
{
    if (nn == 0u || lag_s <= 0)
        return 0u;
    int64_t bound = rows[0].ts + (int64_t)lag_s;
    uint32_t n = 0u;
    while (n < nn && rows[n].ts < bound)
        n++;
    if (n >= nn)
        n = nn - 1u;
    return n;
}
static int arch_header(const radex_arch_io_t *io, void *ctx, radex_arch_hdr_t *h, radex_arch_info_t *info)
{
    memset(info, 0, sizeof(*info));
    if (!io->header(ctx, h)) return RADEX_ARCH_ERR_IO;
    return arch_info(h, info);
}

int radex_arch_header(const radex_arch_io_t *io, void *ctx, radex_arch_hdr_t *hdr, radex_arch_info_t *info)
{
    return arch_header(io, ctx, hdr, info);
}

int radex_arch_read_all(const radex_arch_io_t *io, void *ctx, radex_arch_hdr_t *hdr, radex_arch_pt_t *dst,
                        uint32_t dst_cap, uint32_t want_max, radex_arch_info_t *info)
{
    int rc = arch_header(io, ctx, hdr, info);
    if (rc != RADEX_ARCH_OK) return rc;
    return radex_arch_read_body(io, ctx, hdr, dst, dst_cap, want_max, info);
}

// Чтение по УЖЕ прочитанному заголовку (hdr и info — результат radex_arch_header): заголовок второй раз НЕ запрашивается.
// Заново прочитанный заголовок мог оказаться другим (на плате 19.09 replace прочитал 264 записи из 408, потому что
// info.total был перезаписан вторым заголовком), а объём, который увидел пользователь в предпросмотре, — из первого.
int radex_arch_read_body(const radex_arch_io_t *io, void *ctx, const radex_arch_hdr_t *hdr, radex_arch_pt_t *dst,
                         uint32_t dst_cap, uint32_t want_max, radex_arch_info_t *info)
{
    info->read = 0;
    info->pages = 0;
    info->reseeks = 0;
    uint32_t want = info->total;
    if (want_max != 0 && want_max < want) want = want_max;
    info->want = want;
    if (want > dst_cap) return RADEX_ARCH_ERR_CAP;
    if (io->cancel(ctx)) return RADEX_ARCH_ERR_CANCEL;
    exp_t e;
    exp_init(&e, hdr);
    if (!io->seek(ctx, info->last_gidx)) return RADEX_ARCH_ERR_IO;
    radex_arch_rec_t recs[RADEX_ARCH_PAGE_RECS];
    bool first = true, retried = false;
    while (info->read < want) {
        if (io->cancel(ctx)) return RADEX_ARCH_ERR_CANCEL;
        int k = io->page(ctx, recs, RADEX_ARCH_PAGE_RECS);
        if (k < 0) return RADEX_ARCH_ERR_IO;
        info->pages++;
        if (k == 0) return RADEX_ARCH_ERR_SHORT;
        if (first && !retried && !exp_match(&e, &recs[0])) {
            // первая страница пришла не с той позиции (прибор ещё не переставил указатель) — один повтор
            retried = true;
            info->reseeks++;
            if (!io->seek(ctx, info->last_gidx)) return RADEX_ARCH_ERR_IO;
            continue;
        }
        first = false;
        for (int i = 0; i < k && info->read < want; i++) {
            if (!exp_match(&e, &recs[i])) {
                // прибор дописал запись и затёр самую старую — конец архива, прочитанное годно
                if (exp_wrapped(hdr, info, &recs[i], info->newest_t)) return RADEX_ARCH_OK;
                return RADEX_ARCH_ERR_SEQ;
            }
            radex_arch_pt_t *p = &dst[info->read++];
            p->t = recs[i].time_s2000;
            p->oa = recs[i].oa;
            p->avg = recs[i].avg;
            p->t10 = (int16_t)(recs[i].t_x10 & 0xFFFFu);
            p->rh = recs[i].rh;
            p->skip = 0;
            p->idx = recs[i].idx;
            p->sess = (uint8_t)(recs[i].raw0 & 0xFFu);
            p->dflags = recs[i].flags;
            exp_advance(&e, &recs[i]);
        }
        if (io->progress) io->progress(ctx, info->read, want);
    }
    return RADEX_ARCH_OK;
}

static uint32_t lower_bound_ts(const hist_pt_t *a, uint32_t m, int64_t x)
{
    uint32_t lo = 0, hi = m;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (a[mid].ts < x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool val_close(float a, float b)
{
    float d = a - b;
    return d <= RADEX_ARCH_VAL_TOL && d >= -RADEX_ARCH_VAL_TOL;
}

// Живая строка истории привязана к времени ОПРОСА, запись архива — к концу цикла прибора: живая метка позже архивной на
// фазу 0..(период опроса) с. Одного окна ±window_s мало (при опросе раз в 600 с фазы 181..420 не находились совсем, и
// каждый цикл добавлялся заново; при 421..599 запись сопоставлялась с СОСЕДНИМ циклом). Правила:
//  1. строка истории в пределах ±window_s — дубль, кроме строки, чьё значение равно ОА соседней записи архива и не равно
//     ОА этой (она принадлежит соседу);
//  2. иначе — ближайшая по времени НЕ занятая строка истории с тем же значением (допуск на округление до 2 знаков) в
//     (t+window_s, t+lag_s]; занятая строка второй записи не достаётся (used).
void radex_arch_mark(radex_arch_pt_t *pts, uint32_t n, int64_t offset, int64_t now_unix, const hist_pt_t *existing,
                     uint8_t *used, uint32_t m, int window_s, int lag_s, radex_arch_mark_t *out)
{
    memset(out, 0, sizeof(*out));
    if (used && m > 0) memset(used, 0, m);
    int64_t last_kept = 0;
    bool have = false;
    for (uint32_t i = 0; i < n; i++) {
        int64_t abs_t = (int64_t)pts[i].t + offset;
        pts[i].skip = 0;
        if (!isfinite(pts[i].oa) || pts[i].oa < 0.0f || pts[i].oa > RADEX_ARCH_OA_MAX || !isfinite(pts[i].avg) ||
            pts[i].avg < 0.0f || pts[i].avg > RADEX_ARCH_OA_MAX) {
            pts[i].skip = 3;
            out->bad_val++;
            continue;
        }
        if (abs_t < RADON_TIME_MIN || abs_t > RADON_TIME_MAX || abs_t > now_unix + 600) {
            pts[i].skip = 3;
            out->bad_time++;
            continue;
        }
        if (have) {
            int64_t d = abs_t > last_kept ? abs_t - last_kept : last_kept - abs_t;
            if (d <= window_s) {
                pts[i].skip = 1;
                out->dup_self++;
                continue;
            }
        }
        if (m > 0) {
            float pv = i > 0 ? pts[i - 1].oa : NAN;
            float nv = i + 1 < n ? pts[i + 1].oa : NAN;
            bool dup = false;
            for (uint32_t k = lower_bound_ts(existing, m, abs_t - window_s); k < m && existing[k].ts <= abs_t + window_s; k++) {
                float ev = existing[k].v;
                bool mine = val_close(ev, pts[i].oa);
                if (!mine && (val_close(ev, pv) || val_close(ev, nv))) continue;
                if (used && mine) used[k] = 1;
                dup = true;
                break;
            }
            if (!dup && used && lag_s > window_s) {
                for (uint32_t k = lower_bound_ts(existing, m, abs_t + window_s + 1); k < m && existing[k].ts <= abs_t + lag_s; k++) {
                    if (used[k] || !val_close(existing[k].v, pts[i].oa)) continue;
                    used[k] = 1;
                    dup = true;
                    break;
                }
            }
            if (dup) {
                pts[i].skip = 2;
                out->dup_existing++;
                continue;
            }
        }
        last_kept = abs_t;
        have = true;
        out->novel++;
    }
}

// Верхняя граница сдвига живой метки относительно записи архива: период цикла прибора (медиана интервалов между записями,
// pts — от новых к старым) или период опроса платы, что больше, плюс 60 с запаса.
int radex_arch_lag_s(const radex_arch_pt_t *pts, uint32_t n, int poll_s)
{
    int d[63];
    int k = 0;
    for (uint32_t i = 0; i + 1 < n && k < 63; i++) {
        int64_t dt = (int64_t)pts[i].t - (int64_t)pts[i + 1].t;
        if (dt > 0 && dt <= 86400) d[k++] = (int)dt;
    }
    int cycle = 600;
    if (k > 0) {
        for (int a = 1; a < k; a++) {
            int x = d[a];
            int b = a - 1;
            while (b >= 0 && d[b] > x) {
                d[b + 1] = d[b];
                b--;
            }
            d[b + 1] = x;
        }
        cycle = d[k / 2];
    }
    if (cycle < 60) cycle = 60;
    if (cycle > 7200) cycle = 7200;
    int lag = (cycle > poll_s ? cycle : poll_s) + 60;
    return lag > 7260 ? 7260 : lag;
}

// Строка истории из записи журнала (BLE или USB): radon — сырая ОА цикла (поле unk_f10, USB @8), radon_avg — скользящее
// среднее (поле oa, USB @12). Если сырая не годна (не число, отрицательная, больше предела), radon = oa. false — запись негодна.
bool radex_arch_journal_row(const radex_journal_record_t *r, int64_t ts, radon_arch_row_t *out)
{
    float oa = r->oa;
    if (!isfinite(oa) || oa < 0.0f || oa > RADEX_ARCH_OA_MAX) return false;
    float raw = r->unk_f10;
    out->ts = ts;
    out->radon = (isfinite(raw) && raw >= 0.0f && raw <= RADEX_ARCH_OA_MAX) ? raw : oa;
    out->radon_avg = oa;
    float t = (float)r->temp_x10 / 10.0f;
    float h = (float)r->humidity;
    out->temp = (t >= -60.0f && t <= 90.0f) ? t : NAN;
    out->hum = (h >= 0.0f && h <= 100.0f) ? h : NAN;
    return true;
}

// Условия безопасности режима «заменить участок архивом»: в границах участка из истории удаляются ВСЕ строки не из архива, в том
// числе законные живые точки, которых в архиве нет — поэтому замена допустима только если архив прочитан ЦЕЛИКОМ и без дыр:
//  - список сессий полный (chain_ok), иначе неперечисленные сессии не сверены с заголовком;
//  - прочитано ровно столько записей, сколько в приборе (не «последние N»);
//  - есть хотя бы одна годная запись (mark уже выполнен БЕЗ строк истории: skip 0 — годная, 1 — повтор внутри архива,
//    3 — негодная по времени или значению);
//  - между первой и последней годной записью нет негодных: на их месте в истории остались бы живые точки, а замены нет.
// Дыры в нумерации записей и сессий, число записей не по заголовку read_all/header отклоняют сами (SEQ, SHORT, HEADER).
int radex_arch_replace_check(const radex_arch_pt_t *pts, uint32_t n, const radex_arch_info_t *info, uint32_t expect_total)
{
    if (!info->chain_ok) return RADEX_ARCH_ERR_CHAIN;
    if (info->total != expect_total || info->read != info->total || n != info->read) return RADEX_ARCH_ERR_PARTIAL;
    uint32_t first = n, last = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (pts[i].skip == 0) {
            if (first == n) first = i;
            last = i;
        }
    }
    if (first == n) return RADEX_ARCH_ERR_EMPTY;
    for (uint32_t i = first; i <= last; i++) {
        if (pts[i].skip == 3) return RADEX_ARCH_ERR_HOLE;
    }
    return RADEX_ARCH_OK;
}

void radex_arch_pt_to_row(const radex_arch_pt_t *p, int64_t offset, radon_arch_row_t *r)
{
    r->ts = (int64_t)p->t + offset;
    r->radon = p->oa;
    r->radon_avg = p->avg;
    float t = (float)p->t10 / 10.0f;
    float h = (float)p->rh;
    r->temp = (t >= -60.0f && t <= 90.0f) ? t : NAN;   // вне допустимого — «нет данных», как у живых точек
    r->hum = (h >= 0.0f && h <= 100.0f) ? h : NAN;
}

int radex_arch_plan_write(const hist_an_t *an, int64_t first_new_ts, uint32_t nn)
{
    if (nn == 0) return an->sorted ? RADEX_ARCH_PLAN_NONE : RADEX_ARCH_PLAN_MERGE;
    if (!an->sorted || first_new_ts < an->max_ts) return RADEX_ARCH_PLAN_MERGE;
    return RADEX_ARCH_PLAN_APPEND;
}

int radex_arch_parse_query(const char *q, uint32_t *max)
{
    int has_max = 0, has_mode = 0, has_dry = 0;
    *max = 0;
    while (q != NULL && *q != 0) {
        size_t kl = strcspn(q, "=&");
        size_t vl = q[kl] == '=' ? strcspn(q + kl + 1, "&") : 0;
        bool is_max = kl == 3 && memcmp(q, "max", 3) == 0;
        char v[24];
        if (q[kl] != '=' || vl >= sizeof(v)) return is_max ? RADEX_ARCH_Q_BAD_MAX : RADEX_ARCH_Q_BAD_MODE;
        memcpy(v, q + kl + 1, vl);
        v[vl] = 0;
        if (is_max && !has_max) {
            has_max = 1;
            if (!radex_arch_parse_max(v, max)) return RADEX_ARCH_Q_BAD_MAX;
        } else if (kl == 4 && memcmp(q, "mode", 4) == 0 && !has_mode && strcmp(v, "replace") == 0) {
            has_mode = 1;
        } else if (kl == 3 && memcmp(q, "dry", 3) == 0 && !has_dry && strcmp(v, "1") == 0) {
            has_dry = 1;
        } else {
            return is_max ? RADEX_ARCH_Q_BAD_MAX : RADEX_ARCH_Q_BAD_MODE;
        }
        q += kl + 1 + vl;
        if (*q == '&') q++;
    }
    if ((has_max && has_mode) || (has_dry && !has_mode)) return RADEX_ARCH_Q_BAD_MODE;
    return has_mode ? (has_dry ? RADEX_ARCH_Q_REPLACE_DRY : RADEX_ARCH_Q_REPLACE) : RADEX_ARCH_Q_LOAD;
}

bool radex_arch_parse_max(const char *s, uint32_t *out)
{
    if (!s || !*s) return false;
    uint32_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > RADEX_ARCH_MAX_RECORDS) return false;
    }
    if (v == 0) return false;
    *out = v;
    return true;
}

int radex_arch_fit(uint32_t novel, uint32_t cap_rows)
{
    return novel > cap_rows ? RADEX_ARCH_ERR_FULL : RADEX_ARCH_OK;
}

uint32_t radex_arch_eta_s(uint32_t pages_done, uint32_t elapsed_ms, uint32_t pages_total)
{
    if (pages_done == 0 || pages_total <= pages_done) return 0;
    return (uint32_t)(((uint64_t)elapsed_ms * (pages_total - pages_done)) / pages_done / 1000u);
}
