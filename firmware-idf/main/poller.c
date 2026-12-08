// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 AIDlink contributors
//
// Position poller + emulator. apply_fix() and sim_step() write the shared pos
// state; poll_once() fetches and parses the configured source. Track and GS are
// derived from successive fixes when the source doesn't provide them.
#include "poller.h"
#include "pos.h"
#include "geo.h"
#include "derive.h"
#include "perfdb.h"
#include "gps.h"
#include "possrc.h"
#include "log.h"
#include "netcore.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "poller_heal.h"
#include "fixgate.h"
#include "supervisor.h"
#include "usb_ncm.h"
#include "memwatch.h"

static const char *TAG = "poll";
static aidlink_cfg_t *CFG;

// producer-side GS/track derivation from successive fixes (see derive.c: the
// live feed repeats its position between ~10 s avionics updates, so naive
// per-poll differencing flapped GS between 0 and the clamp)
static derive_state_t s_derive;
static derive_align_t s_align;   // per-axis epochs of the feed (derive.h)

// Last fix from the Wi-Fi feed. The feed no longer writes pos_state_t directly:
// it lands here, and arbitrate() below decides each second whether this or the
// GNSS receiver actually feeds the EFB. Keeping one writer preserves pos.c's
// "never tear a read" invariant.
typedef struct {
    bool     valid;
    double   lat, lon, alt_ft, gs_kt, track_deg;
    bool     have_track, alt_unknown;
    uint64_t utc_ms;
    uint32_t at_ms;
    char     flight[16], tail[12], orig[8], dest[8];
} feedfix_t;
static feedfix_t s_feed;
static possrc_t  s_live_src;

// live poll status (surfaced on the web /status page later)
static bool s_poll_ok;
static uint32_t s_poll_at_ms;
static char s_poll_msg[64] = "no poll yet";
static uint32_t s_last_heap;   // free heap sampled at the last poll (diagnostics)

// Internal SRAM, sampled at every poll. mbedTLS' buffers come from here (or
// did: see MBEDTLS_DEFAULT_MEM_ALLOC in sdkconfig.defaults.esp32s3), and the
// 2026-09-19 lockup could not be attributed because nothing exposed it: the
// total heap counts 8 MB of PSRAM and hides an internal starvation entirely.
// s_win_iblk_min is the smallest "largest free block" seen in the window --
// that, not the free total, is what a failed TLS record read looks like.
static uint32_t s_last_iheap, s_last_iblk, s_win_iblk_min;
static uint32_t s_win_conn0;   // memwatch_connects() at the start of the 60 s window

// Self-heal restarts since the last recovery, kept across a software reset so
// the wait escalates (poller_heal.h). RTC memory is garbage after power-on:
// trust it only behind a magic AND a software reset reason.
#define HEAL_MAGIC 0x48454131u
static RTC_NOINIT_ATTR uint32_t s_heal_magic, s_heal_n;

// Poll diagnostics for the persistent log (spec 2026-08-13): per-minute
// summary counters plus failure-streak edges, so a post-flight /flog shows
// when and why the feed went away — not just that it did.
static uint32_t s_win_ok, s_win_fail, s_win_maxms;
static char     s_win_lasterr[40];
static uint32_t s_fail_streak, s_fail_start_ms;
static heal_episode_t s_episode;   // degraded-episode clock for the self-heal
static fixgate_t      s_gate;      // bad / glitch / frozen-feed gate (fixgate.h)
static fg_verdict_t   s_gate_prev;
// Last transport-level failure (or the self-heal boot itself). The restart
// counter resets only once success has held HEAL_RECOVER_MS past this —
// resetting on any single success let an intermittent link restart the unit
// every 10 min for a whole flight without ever reaching HEAL_MAX_RESTARTS.
static uint32_t s_last_tfail_ms;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// Apply a live fix. gs<0 or track unknown -> derive from the previous fix.
static void apply_fix(double lat, double lon, double alt, double gs, double track,
                      bool have_track, uint64_t utc_ms, bool sim,
                      const char *flight, const char *tail, const char *orig, const char *dest,
                      const char *actype) {
    uint32_t t = now_ms();

    // Lat and lon change at different instants: publish both axes at the time
    // of the newer one (velocity from the previous fix). derive keeps the raw
    // values: its quantization estimate needs them.
    double alat, alon;
    bool moved = derive_align(&s_align, lat, lon, t, s_feed.gs_kt, s_feed.track_deg,
                              s_feed.valid && s_feed.have_track, &alat, &alon);

    double dgs, dtrk; bool dhave;
    derive_update(&s_derive, lat, lon, t, gs, track, have_track, &dgs, &dtrk, &dhave);
    if (dgs > 1500) dgs = 1500;

    // The feed serves each position until its next avionics update (every
    // ~2-5 s). In flight a repeat is not a new fix: restamping it dates an old
    // position "now", and the ADBP dead reckoning snapped back by up to 0.6 NM
    // on every repeat. Stamp when the position changes; when slow or parked,
    // a repeat is the truth and keeps the fix fresh.
    if (moved || dgs < FG_RESID_MIN_GS) s_feed.at_ms = t;

    s_feed.valid = true;
    s_feed.lat = alat; s_feed.lon = alon;
    s_feed.alt_unknown = !isfinite(alt);
    s_feed.alt_ft = s_feed.alt_unknown ? 0 : alt;
    s_feed.gs_kt = dgs; s_feed.track_deg = dtrk; s_feed.have_track = dhave;
    if (utc_ms) s_feed.utc_ms = utc_ms;
    if (flight) strlcpy(s_feed.flight, flight, sizeof s_feed.flight);
    if (tail) strlcpy(s_feed.tail, tail, sizeof s_feed.tail);
    if (orig) strlcpy(s_feed.orig, orig, sizeof s_feed.orig);
    if (dest) strlcpy(s_feed.dest, dest, sizeof s_feed.dest);

    // The live feed is the single source of truth for aircraft identity (the
    // portal has no identity card). RAM-only, deliberately NOT persisted:
    // every boot starts with an empty identity (the display shows its splash
    // row) until the feed provides one.
    if (!sim && tail && tail[0] && strcmp(tail, CFG->ac_tail) != 0) {
        ESP_LOGI(TAG, "aircraft tail: %s -> %s (from live data)", CFG->ac_tail, tail);
        strlcpy(CFG->ac_tail, tail, sizeof CFG->ac_tail);
    }
    if (!sim && actype && actype[0] && strcmp(actype, CFG->ac_type) != 0) {
        ESP_LOGI(TAG, "aircraft type: %s -> %s (from live data)", CFG->ac_type, actype);
        strlcpy(CFG->ac_type, actype, sizeof CFG->ac_type);
    }
    // The feed's type string also pre-selects the theoretical-ETA performance
    // profile — exact DB match only (type code, then model name), so junk
    // selects nothing. Persisted (unlike identity): the profile choice must
    // survive a reboot mid-flight. The display shows the DB code, never the
    // feed string.
    if (!sim && actype && actype[0]) {
        const perf_ac_t *pa = perfdb_find(actype);
        if (pa && strcmp(pa->type, CFG->perf_type) != 0) {
            ESP_LOGI(TAG, "perf profile: '%s' -> %s (feed type '%s')",
                     CFG->perf_type, pa->type, actype);
            strlcpy(CFG->perf_type, pa->type, sizeof CFG->perf_type);
            cfg_save(CFG);
        }
    }
}

// Emulator: emit a FIXED position at cfg.sim* (matches v9 — does not advance;
// fixed=true so the ADBP consumer-side dead-reckoner leaves it in place).
static void sim_step(uint32_t dt_ms) {
    (void)dt_ms;
    pos_state_t p; pos_get(&p);
    double gs = CFG->sim_gs; if (gs < 0) gs = 0; if (gs > 1500) gs = 1500;
    p.valid = true; p.simulated = true; p.fixed = true; p.have_track = true;
    p.lat = CFG->sim_lat; p.lon = CFG->sim_lon; p.alt_ft = CFG->sim_alt; p.alt_unknown = false;
    p.hdop = 0;
    p.gs_kt = gs; p.track_deg = CFG->sim_trk;
    p.last_fix_ms = now_ms();
    time_t tt = time(NULL); if (tt > 1700000000) p.utc_ms = (uint64_t)tt * 1000;
    strlcpy(p.flight, CFG->ac_tail, sizeof p.flight);
    strlcpy(p.tail, CFG->ac_tail, sizeof p.tail);
    pos_set(&p);
}

// ---- HTTP fetch into a heap buffer ----
typedef struct { char *buf; int len, cap; long date; } fetch_t;

// RFC 7231 date ("Sun, 06 Jul 2026 13:59:00 GMT") -> epoch seconds, 0 if bad.
// Every HTTP response carries one, so a successful poll disciplines the clock
// even from sources with no time field (Panasonic) and with SNTP unreachable.
static long parse_http_date(const char *s) {
    static const char MON[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int d, y, h, mi, se;
    const char *p = strchr(s, ',');
    if (!p || sscanf(p + 1, " %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &se) != 6) return 0;
    const char *f = strstr(MON, mon);
    if (!f || y < 2025 || y > 2100) return 0;
    int m = (int)(f - MON) / 3 + 1;
    // days-from-civil (Howard Hinnant), same as poller_sources.c
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097 + (long)doe - 719468;
    return days * 86400L + h * 3600L + mi * 60L + se;
}

static esp_err_t http_evt(esp_http_client_event_t *e) {
    fetch_t *f = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        if (f->len + e->data_len < f->cap) { memcpy(f->buf + f->len, e->data, e->data_len); f->len += e->data_len; f->buf[f->len] = 0; }
    } else if (e->event_id == HTTP_EVENT_ON_CONNECTED) {
        memwatch_note_connect();   // a new TCP(+TLS) session: line it up with heap dips
    } else if (e->event_id == HTTP_EVENT_ON_HEADER) {
        if (e->header_key && e->header_value && strcasecmp(e->header_key, "Date") == 0)
            f->date = parse_http_date(e->header_value);
    }
    return ESP_OK;
}

// The position-source URL for the configured src_type.
static const char *poll_url(void) {
    switch (CFG->src_type) {
        case 0:  return "https://wifi.inflight.viasat.com/ac/flight/info";
        case 1:  return "http://services.inflightpanasonic.aero/inflight/services/flightdata/v1/flightdata";
        default: return CFG->vs_url;
    }
}

// One persistent, keep-alive HTTP client reused for every poll. The previous
// code re-ran a full TLS handshake every second — allocating and freeing ~20 KB
// of *internal* SRAM per poll (no PSRAM, no mbedTLS dynamic buffer). Under the
// steady memory pressure of LVGL + Wi-Fi + USB-NCM + connected clients, the
// handshake intermittently failed for long stretches, producing bursts of
// "fetch failed" against a perfectly healthy endpoint. Reusing the TCP+TLS
// session removes that per-poll churn: one handshake, then cheap GETs.
static esp_http_client_handle_t s_http;
static fetch_t s_fetch;

// Destroy the client so the next poll builds a fresh one (new transport, new
// DNS resolution). close() alone is NOT enough to recover a wedged handle: it
// drops the socket but keeps esp_http_client's transport state, and once that
// state is stuck every later perform() returns ESP_ERR_HTTP_CONNECT forever.
// Measured in flog: the poller locked up in 19 of 25 recorded boots, once for
// 2 h 40 m straight (ok=0 fail=~55 every 60 s), while the internet probe -- a
// freshly created client on the same uplink -- kept succeeding throughout. Only
// a reboot ever cleared it.
static void http_client_drop(void) {
    if (!s_http) return;
    esp_http_client_cleanup(s_http);
    s_http = NULL;
}

// Consecutive failures before we stop trusting the handle and rebuild it.
// Deliberately LARGE. A rebuild forces a brand-new socket, and socket churn is
// what exhausts the 16-entry pool in the first place (see poll_interval_ms), so
// rebuilding often actively fed the problem: at every 5 fails this fired 28
// times during one outage and changed nothing. Kept only for the genuine latent
// case -- a handle whose transport really is unusable -- at a rate that cannot
// contribute to the churn.
#define POLL_REBUILD_AFTER_FAILS 60

static bool http_client_ensure(void) {
    if (s_http) return true;
    esp_http_client_config_t c = {
        .url = poll_url(), .event_handler = http_evt, .user_data = &s_fetch,
        // 4 s (was 8 s): with keep-alive the server is a few hundred ms away
        // even on a weak link, and lwIP retransmits a lost segment within
        // ~1 s, so 4 s still covers two retransmits. A dead request then costs
        // 4 s of feed, not 8, before the quick retry below.
        .timeout_ms = 4000,
        .skip_cert_common_name_check = true,   // mirror v9 setInsecure() for the HTTPS Viasat endpoint
        .crt_bundle_attach = NULL,
        .disable_auto_redirect = true,         // v9 does not follow redirects
        .keep_alive_enable = true,             // reuse the TCP+TLS session across polls
    };
    s_http = esp_http_client_init(&c);
    if (!s_http) return false;
    esp_http_client_set_header(s_http, "User-Agent", "aidlink");
    return true;
}

// Fetch the configured URL into out (cap). Returns body length, or -1 with a
// human reason in err[] (esp_err name, or "HTTP <status>"). *date_out gets the
// response's Date header as epoch seconds (0 if absent/unparseable).
static int http_get(char *out, int cap, long *date_out, char *err, size_t errcap) {
    if (!http_client_ensure()) { strlcpy(err, "client init (no mem)", errcap); return -1; }
    s_fetch.buf = out; s_fetch.len = 0; s_fetch.cap = cap; s_fetch.date = 0;
    esp_err_t e = esp_http_client_perform(s_http);
    int status = esp_http_client_get_status_code(s_http);
    if (date_out) *date_out = s_fetch.date;
    // On any error, drop the (possibly half-open) socket so the next poll
    // reconnects cleanly instead of reusing a wedged keep-alive connection.
    if (e != ESP_OK)    { esp_http_client_close(s_http); strlcpy(err, esp_err_to_name(e), errcap); return -1; }
    if (status != 200)  { esp_http_client_close(s_http); snprintf(err, errcap, "HTTP %d", status); return -1; }
    return s_fetch.len;
}

// forward decl — source parsers live in poller_sources.c
bool poller_parse_viasat(const char *json, double *lat, double *lon, double *alt,
                         double *gs, double *track, bool *have_track, uint64_t *utc_ms,
                         char *flight, char *tail, char *orig, char *dest, char *actype);
bool poller_parse_panasonic(const char *json, double *lat, double *lon, double *alt,
                            double *gs, double *track, bool *have_track, uint64_t *utc_ms,
                            char *flight, char *tail, char *orig, char *dest, char *actype);
// Provider service state -> the neutral hint in netcore.h. Return false when the
// payload says nothing about service availability.
bool poller_parse_viasat_svc(const char *json, int *available, char *reason, size_t rcap);
bool poller_parse_panasonic_svc(const char *json, int *available, char *reason, size_t rcap);

// Feed the provider's own view of "is the service usable" to netcore, so a dead
// probe can be reported as "service off here" rather than a bare "no internet".
// Dispatch mirrors the position parsers: one case per source, and netcore stays
// ignorant of which provider is configured.
static void push_service_hint(const char *body) {
    int avail = 1;
    char reason[32] = "";
    bool have = (CFG->src_type == 1)
        ? poller_parse_panasonic_svc(body, &avail, reason, sizeof reason)
        : poller_parse_viasat_svc(body, &avail, reason, sizeof reason);
    netcore_service_hint(have ? (avail ? SVC_YES : SVC_NO) : SVC_UNKNOWN, reason);
}

// Back off while the fetch is failing, instead of hammering at 1 Hz.
//
// This is the actual cure for the lockup, and the reason two earlier theories
// were wrong. The device had LWIP_MAX_SOCKETS=16 (believed to be the lwIP maximum;
// it is not — now 32) and MAX_ACTIVE_TCP=16, with TCP_MSL=60 s of TIME_WAIT. A failing poll still costs
// a connection, so retrying every second puts ~50 connections a minute into a
// 16-entry pool that drains over a minute: the pool saturates, every later
// socket() fails, and the retries themselves keep it saturated. That is why it
// NEVER recovered on its own, why a reboot always fixed it instantly, and why
// rebuilding the HTTP client did nothing (a fresh client needs a fresh socket
// too -- if anything it made the churn worse).
//
// The signature is unmistakable once you know it, and matches the note already
// in sdkconfig.defaults: socket-based servers die together while ICMP and NAPT
// keep working. We saw exactly that -- httpd unreachable for two minutes while
// ping stayed at 1.5 ms, and a laptop reaching the very same endpoint through
// our NAT in 100-230 ms while our own client timed out.
//
// Backoff caps at 30 s: well inside the 5-minute DR hold, so the EFB keeps a
// dead-reckoned position throughout, and slow enough to let TIME_WAIT drain.
#define POLL_BACKOFF_MAX_MS 30000
#define POLL_QUICK_RETRIES  2

static uint32_t poll_interval_ms(void) {
    uint32_t base = CFG->poll_ms ? CFG->poll_ms : 1000;
    // The first POLL_QUICK_RETRIES failures retry at the normal cadence: on a
    // weak cabin link most failures are one lost packet, and backing off at
    // once turned each into 2+ s of extra gap. Only a real outage backs off
    // (the socket-churn guard above): 2 s, 4 s, 8 s, 16 s, 30 s.
    if (s_fail_streak <= POLL_QUICK_RETRIES) return base;
    uint32_t k = s_fail_streak - POLL_QUICK_RETRIES;
    uint32_t mult = 1u << (k < 5 ? k : 5);
    uint32_t iv = base * mult;
    return iv > POLL_BACKOFF_MAX_MS ? POLL_BACKOFF_MAX_MS : iv;
}

static void poll_fail(uint32_t lat_ms, const char *err) {
    s_win_fail++;
    if (lat_ms > s_win_maxms) s_win_maxms = lat_ms;
    strlcpy(s_win_lasterr, err, sizeof s_win_lasterr);
    heal_episode_note_fail(&s_episode, now_ms(), netcore_inet_state() == INET_OK, err);
    if (heal_transport_err(err)) s_last_tfail_ms = now_ms();
    if (s_fail_streak++ == 0) {
        s_fail_start_ms = now_ms();
        logln("[poll] FAIL: %s (%lums, rssi %d, iheap %lu, iblk %lu)", err, (unsigned long)lat_ms,
              netcore_sta_rssi(), (unsigned long)s_last_iheap, (unsigned long)s_last_iblk);
    }
}

static void poll_once(void) {
    static char body[4096];
    long http_date = 0;
    char err[40] = "";
    s_last_heap  = esp_get_free_heap_size();
    // INTERNAL|DEFAULT, not INTERNAL|8BIT: the 32 KB SPIRAM_MALLOC_RESERVE_INTERNAL
    // pool matches 8BIT but malloc() can never use it, so the old figure
    // overstated what TLS and cJSON could actually get.
    s_last_iheap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT);
    s_last_iblk  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT);
    if (!s_win_iblk_min || s_last_iblk < s_win_iblk_min) s_win_iblk_min = s_last_iblk;
    uint32_t t0 = now_ms();
    int n = http_get(body, sizeof body, &http_date, err, sizeof err);
    uint32_t lat_ms = now_ms() - t0;
    if (lat_ms > s_win_maxms) s_win_maxms = lat_ms;
    if (n <= 0) {
        s_poll_ok = false;
        snprintf(s_poll_msg, sizeof s_poll_msg, "fetch failed: %s", err[0] ? err : "?");
        ESP_LOGW(TAG, "poll fail: %s (free heap %u, largest block %u)", err[0] ? err : "?",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT));
        poll_fail(lat_ms, err[0] ? err : "?");
        // Rebuild periodically, not just once: if the first rebuild lands while
        // the uplink is still down it proves nothing, and we must keep offering
        // the endpoint a genuinely new connection until one takes.
        if (s_fail_streak && (s_fail_streak % POLL_REBUILD_AFTER_FAILS) == 0) {
            logln("[poll] rebuilding HTTP client after %lu consecutive fails",
                  (unsigned long)s_fail_streak);
            http_client_drop();
        }
        // Last resort (poller_heal.h): a long transport-level failure while the
        // independent internet probe is green is the lockup signature, and a
        // reboot is the only thing that has ever cleared one. The clock is the
        // degraded episode (brief recoveries don't reset it), so the log carries
        // both figures. Log first: flog writes through to flash, so the reason
        // survives the restart.
        uint32_t episode_ms = heal_episode_ms(&s_episode, now_ms());
        if (heal_due(episode_ms, s_heal_n, netcore_inet_state() == INET_OK, err) &&
            heal_episode_dense(&s_episode)) {
            logln("[poll] SELF-HEAL: feed degraded %lus (streak %lus) with uplink ok (%s, iheap %lu, iblk %lu), restart #%lu",
                  (unsigned long)(episode_ms / 1000),
                  (unsigned long)((now_ms() - s_fail_start_ms) / 1000), err, (unsigned long)s_last_iheap,
                  (unsigned long)s_last_iblk, (unsigned long)(s_heal_n + 1));
            s_heal_n++; s_heal_magic = HEAL_MAGIC;
            vTaskDelay(pdMS_TO_TICKS(500));
            usb_ncm_restart();
        }
        return;
    }

    // Discipline the system clock from the response's Date header (1 s grain);
    // SNTP, when it reaches a server, wins by keeping the delta under the gate.
    // Plausible window only (mid-2025 .. 2038, the 32-bit long limit): a portal
    // box with a dead RTC serving a 2000-era or far-future Date must not drag
    // the clock along.
    if (http_date > 1750000000L && http_date < 2145916800L) {
        time_t now = time(NULL);
        long long delta = (long long)now - http_date;
        if (delta < -3 || delta > 3) {
            struct timeval tv = { .tv_sec = (time_t)http_date };
            settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "clock set from HTTP Date (was off %lld s)", delta);
        }
    }

    double lat, lon, alt = 0, gs = -1, track = 0; bool have_track = false; uint64_t utc = 0;
    char flight[16] = "", tail[12] = "", orig[8] = "", dest[8] = "", actype[8] = "";
    bool ok = (CFG->src_type == 1)
        ? poller_parse_panasonic(body, &lat, &lon, &alt, &gs, &track, &have_track, &utc, flight, tail, orig, dest, actype)
        : poller_parse_viasat(body, &lat, &lon, &alt, &gs, &track, &have_track, &utc, flight, tail, orig, dest, actype);
    // The fetch succeeded, so the provider's service flags in this same body are
    // current -- no extra request needed. Do this before the parse check: a body
    // we cannot parse for position may still carry a valid service verdict.
    push_service_hint(body);

    if (!ok) { s_poll_ok = false; strlcpy(s_poll_msg, "parse failed", sizeof s_poll_msg);
               poll_fail(lat_ms, "parse"); return; }

    // Gate the position before anything is published (fixgate.h). One log line
    // per verdict change, so the flash log shows exactly when and why.
    fg_verdict_t fg = fixgate_feed(&s_gate, lat, lon, now_ms(), s_feed.gs_kt,
                                   s_feed.track_deg, s_feed.valid && s_feed.have_track);
    if (fg != s_gate_prev) {
        static const char *nm[] = { "ok", "BAD (junk or out of range)",
                                    "HOLD (unconfirmed jump)", "FROZEN (replayed while moving)" };
        logln("[poll] feed position %s -> %s (%.5f,%.5f)", nm[s_gate_prev], nm[fg], lat, lon);
        // Frozen: date the fix from the position's last real change, so the EFB
        // goes straight to an honest dead-reckoned hold from the right point and
        // time instead of a valid "parked" aircraft.
        if (fg == FG_FROZEN) s_feed.at_ms = s_gate.changed_ms;
        s_gate_prev = fg;
    }
    if (fg == FG_BAD) { s_poll_ok = false; strlcpy(s_poll_msg, "bad position", sizeof s_poll_msg);
                        poll_fail(lat_ms, "parse"); return; }

    if (s_fail_streak) {
        logln("[poll] recovered after %lu fails, %lus gap",
              (unsigned long)s_fail_streak, (unsigned long)((now_ms() - s_fail_start_ms) / 1000));
        s_fail_streak = 0;
    }
    if (s_episode.open) {
        uint32_t ep = heal_episode_ms(&s_episode, now_ms());
        heal_episode_ok(&s_episode, now_ms());
        if (!s_episode.open) logln("[poll] degraded episode over after %lus", (unsigned long)(ep / 1000));
    }
    if (s_heal_n && now_ms() - s_last_tfail_ms >= HEAL_RECOVER_MS) {
        logln("[poll] self-heal worked after %lu restart(s)", (unsigned long)s_heal_n);
        s_heal_n = 0;
    }
    s_win_ok++;
    s_poll_ok = true; s_poll_at_ms = now_ms();
    if (fg == FG_HOLD)   { strlcpy(s_poll_msg, "holding unconfirmed jump", sizeof s_poll_msg); return; }
    if (fg == FG_FROZEN) { strlcpy(s_poll_msg, "feed frozen", sizeof s_poll_msg); return; }
    apply_fix(lat, lon, alt, gs, track, have_track, utc, false, flight, tail, orig, dest, actype);
    strlcpy(s_poll_msg, "ok", sizeof s_poll_msg);
}

// Choose the live source and publish. The ONLY writer of pos_state_t outside
// the emulator.
static void arbitrate(void) {
    // gps_get() FIRST: with t taken before it, a fix stamped in between on the
    // other core made t - last_fix_ms wrap to ~4e9 and GNSS read as dead.
    gps_state_t g; gps_get(&g);
    uint32_t t = now_ms();

    static gps_gate_t s_gate_gps;
    bool gps_fresh = CFG->gps_enable && g.present && (t - g.last_fix_ms) < 5000;
    bool was_live = s_gate_gps.live;
    bool gps_live  = possrc_gps_gate(&s_gate_gps, gps_fresh, g.fix, g.hdop, t);
    if (gps_live != was_live)
        logln("[gps] quality gate %s (fix %s, hdop %.1f, %d sats)", gps_live ? "OPEN" : "closed",
              g.fix == NMEA_FIX_3D ? "3D" : g.fix == NMEA_FIX_2D ? "2D" : "none", g.hdop, g.sats_used);
    bool feed_live = s_feed.valid && (t - s_feed.at_ms) < CFG->stale_ms;

    possrc_t src = possrc_choose(gps_live, feed_live, CFG->gps_pref);
    if (src != s_live_src) {
        ESP_LOGI(TAG, "position source: %s -> %s",
                 s_live_src == SRC_GPS ? "gps" : s_live_src == SRC_FEED ? "feed" : "none",
                 src == SRC_GPS ? "gps" : src == SRC_FEED ? "feed" : "none");
        logln("[pos] source %s -> %s (feed age %lds, gps %s)",
              s_live_src == SRC_GPS ? "gps" : s_live_src == SRC_FEED ? "feed" : "none",
              src == SRC_GPS ? "gps" : src == SRC_FEED ? "feed" : "none",
              s_feed.at_ms ? (long)((t - s_feed.at_ms) / 1000) : -1,
              gps_live ? "live" : "down");
        s_live_src = src;
    }
    // No live source: the POSITION is stale, but the flight identity is not.
    // dep/arr/flight/tail do not change during a flight, so blanking the route,
    // ETA and destination clock because the feed hiccuped throws away data we
    // still hold and tells the crew nothing. Keep publishing identity; only the
    // position goes invalid (and the ADBP DR hold already covers that).
    if (src == SRC_NONE) {
        pos_state_t q; pos_get(&q);
        // A frozen feed (fixgate) dates s_feed back to the position's last real
        // change. When the retained fix is that feed position, take that date,
        // or the ADBP hold would dead-reckon from the last REPLAYED poll and
        // trail the aircraft by the 30 s it took to call the feed frozen.
        if (s_feed.valid && q.lat == s_feed.lat && q.lon == s_feed.lon &&
            (int32_t)(q.last_fix_ms - s_feed.at_ms) > 0)
            q.last_fix_ms = s_feed.at_ms;
        possrc_ident(q.flight, sizeof q.flight, s_feed.flight, CFG->id_flight);
        possrc_ident(q.tail,   sizeof q.tail,   s_feed.tail,   CFG->id_tail);
        possrc_ident(q.orig,   sizeof q.orig,   s_feed.orig,   CFG->id_orig);
        possrc_ident(q.dest,   sizeof q.dest,   s_feed.dest,   CFG->id_dest);
        pos_set(&q);
        pos_mark_stale();
        return;
    }

    pos_state_t p; pos_get(&p);
    p.valid = true; p.simulated = false; p.fixed = false; p.service_avail = true;
    if (src == SRC_GPS) {
        p.lat = g.lat; p.lon = g.lon; p.alt_ft = g.alt_ft; p.alt_unknown = false;
        p.hdop = g.hdop;
        p.gs_kt = g.gs_kt; p.track_deg = g.track_deg; p.have_track = true;
        if (g.utc_ms) p.utc_ms = g.utc_ms;
        p.last_fix_ms = g.last_fix_ms;
    } else {
        p.lat = s_feed.lat; p.lon = s_feed.lon; p.alt_ft = s_feed.alt_ft;
        p.alt_unknown = s_feed.alt_unknown;
        p.hdop = 0;
        p.gs_kt = s_feed.gs_kt; p.track_deg = s_feed.track_deg;
        p.have_track = s_feed.have_track;
        if (s_feed.utc_ms) p.utc_ms = s_feed.utc_ms;
        p.last_fix_ms = s_feed.at_ms;
    }
    // Identity is decoupled from position. GNSS supplies none of it, so without
    // this the identity row, route, ETA, trip bar and destination clock would
    // all blank the instant GPS took over. The feed wins per field; the
    // configured fallback fills only what it left empty.
    possrc_ident(p.flight, sizeof p.flight, s_feed.flight, CFG->id_flight);
    possrc_ident(p.tail,   sizeof p.tail,   s_feed.tail,   CFG->id_tail);
    possrc_ident(p.orig,   sizeof p.orig,   s_feed.orig,   CFG->id_orig);
    possrc_ident(p.dest,   sizeof p.dest,   s_feed.dest,   CFG->id_dest);
    pos_set(&p);
}

possrc_t poller_live_source(void) { return s_live_src; }

static void poller_task(void *arg) {
    uint32_t last_poll = 0, last_sim = now_ms(), last_sum = now_ms();
    // 120 s: one poll can legitimately take DNS retries + the 8 s HTTP timeout.
    sup_watch(SUP_POLLER, 120000);
    for (;;) {
        sup_beat(SUP_POLLER);
        memwatch_tick();   // 1 Hz internal-SRAM low-water / failed-alloc watch
        uint32_t t = now_ms();
        if (CFG->sim_enable) {
            uint32_t dt = t - last_sim; last_sim = t;
            sim_step(dt);
        } else {
            if (t - last_poll >= poll_interval_ms()) { last_poll = t; poll_once(); }
            arbitrate();   // picks the live source, applies identity, publishes
        }
        // One summary line per minute for the persistent log: enough to
        // reconstruct link quality, poll success rate and feed age offline.
        if (t - last_sum >= 60000) {
            uint32_t tn = now_ms();   // not t: poll_once() above may have stamped a newer fix
            if (s_win_ok + s_win_fail) {
                logln("[poll] 60s ok=%lu fail=%lu conn=%lu maxms=%lu rssi=%d heap=%lu iheap=%lu iblk=%lu age=%lds src=%s%s%s",
                      (unsigned long)s_win_ok, (unsigned long)s_win_fail,
                      (unsigned long)(memwatch_connects() - s_win_conn0),
                      (unsigned long)s_win_maxms, netcore_sta_rssi(),
                      (unsigned long)s_last_heap, (unsigned long)s_last_iheap,
                      (unsigned long)s_win_iblk_min,
                      s_feed.at_ms ? (long)((tn - s_feed.at_ms) / 1000) : -1,
                      s_live_src == SRC_GPS ? "gps" : s_live_src == SRC_FEED ? "feed" : "none",
                      s_win_fail ? " last=" : "", s_win_fail ? s_win_lasterr : "");
            }
            s_win_ok = s_win_fail = s_win_maxms = s_win_iblk_min = 0; s_win_lasterr[0] = 0;
            s_win_conn0 = memwatch_connects();
            netcore_dhcp_report();
            last_sum = t;
            // Every 10 min: each task's stack headroom (bytes never touched) and
            // the internal-heap low-water mark, so a post-flight flog shows which
            // margin is shrinking long before anything overflows.
            static unsigned s_sum_n;
            if (++s_sum_n % 10 == 1) {
                static const char *T[] = { "adbp", "poller", "dnsfwd", "display", "httpd",
                                           "inetprobe", "button", "sys_evt", "tiT", "gps", "sup" };
                char line[200]; int o = snprintf(line, sizeof line, "[mem] imin=%u iall=%u stack free:",
                    (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT),
                    (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
                for (unsigned i = 0; i < sizeof T / sizeof T[0] && o < (int)sizeof line - 16; i++) {
                    TaskHandle_t h = xTaskGetHandle(T[i]);
                    if (h) o += snprintf(line + o, sizeof line - o, " %s %u", T[i],
                                         (unsigned)uxTaskGetStackHighWaterMark(h));
                }
                logln("%s", line);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void poller_status(bool *ok, uint32_t *at_ms, char *msg, unsigned msgcap) {
    if (ok) *ok = s_poll_ok;
    if (at_ms) *at_ms = s_poll_at_ms;
    if (msg) strlcpy(msg, s_poll_msg, msgcap);
}

uint32_t poller_last_heap(void) { return s_last_heap; }
void poller_internal_heap(uint32_t *free_b, uint32_t *largest_b) {
    if (free_b)    *free_b    = s_last_iheap;
    if (largest_b) *largest_b = s_last_iblk;
}
uint32_t poller_heal_count(void) { return s_heal_n; }

void poller_start(aidlink_cfg_t *cfg) {
    CFG = cfg;
    if (esp_reset_reason() != ESP_RST_SW || s_heal_magic != HEAL_MAGIC) s_heal_n = 0;
    s_heal_magic = HEAL_MAGIC;
    if (s_heal_n) {
        logln("[poll] booted by self-heal restart #%lu", (unsigned long)s_heal_n);
        s_last_tfail_ms = now_ms();   // the restart counts as the latest failure
    }
    // The v9-parity insecure TLS mode makes mbedTLS print a warning on every
    // single poll — deliberate configuration, not news. Errors still show.
    esp_log_level_set("esp-tls-mbedtls", ESP_LOG_ERROR);
    xTaskCreate(poller_task, "poller", 8192, NULL, 4, NULL);
}
