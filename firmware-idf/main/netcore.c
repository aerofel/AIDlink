// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 AIDlink contributors
#include "netcore.h"
#include "dnsfwd.h"
#include "log.h"
#include <string.h>
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "dhcpserver/dhcpserver.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"
#include "lwip/dhcp.h"
#include "esp_netif_net_stack.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "power.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// On USB-capable targets (S3) we front the Wi-Fi AP and the USB-NCM port with an
// L2 bridge that owns the AID IP/DHCP/NAPT, so both see the AID at 172.20.1.1.
#if CONFIG_SOC_USB_OTG_SUPPORTED
#define AIDLINK_BRIDGE 1
#include "esp_netif_br_glue.h"
#endif

static const char *TAG = "net";
static esp_netif_t *s_sta, *s_ap;
#if AIDLINK_BRIDGE
static esp_netif_t *s_br;   // L2 bridge (Wi-Fi AP + USB-NCM), holds the AID IP
#endif

static bool s_sta_up;
static uint8_t s_sta_ip[4];
static bool s_have_ssid;          // an uplink SSID is configured
static volatile bool s_no_reconnect;   // suppress auto-reconnect (during a scan)
static volatile bool s_scanning;       // a Wi-Fi scan is in progress
static volatile bool s_roam_scan;      // a roaming scan (netcore roam_check) is in progress
static void sta_connect(const char *why);   // reconnect watchdog section below

esp_netif_t *netcore_sta_netif(void) { return s_sta; }
esp_netif_t *netcore_ap_netif(void) { return s_ap; }

uint32_t netcore_downstream_ip(void) {
    esp_netif_ip_info_t i;
    esp_netif_t *n = netcore_downstream_netif();
    return (n && esp_netif_get_ip_info(n, &i) == ESP_OK) ? i.ip.addr : 0;
}

bool netcore_sock_is_downstream(int fd) {
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) return false;
    uint32_t a = 0;
    if (ss.ss_family == AF_INET) {
        a = ((struct sockaddr_in *)&ss)->sin_addr.s_addr;
    } else if (ss.ss_family == AF_INET6) {      // dual-stack listener: ::ffff:a.b.c.d
        const uint8_t *b = (const uint8_t *)&((struct sockaddr_in6 *)&ss)->sin6_addr;
        static const uint8_t v4map[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (memcmp(b, v4map, 12) != 0) return false;   // real IPv6 (link-local etc.)
        memcpy(&a, b + 12, 4);
    } else return false;
    uint32_t mine = netcore_downstream_ip();
    return mine && a == mine;
}

esp_netif_t *netcore_bridge_netif(void) {
#if AIDLINK_BRIDGE
    return s_br;
#else
    return NULL;
#endif
}

// The netif that owns the AID IP, DHCP pool and NAPT: the bridge on the S3,
// else the SoftAP. Used for NAPT and for enumerating DHCP leases (clients list).
esp_netif_t *netcore_downstream_netif(void) {
#if AIDLINK_BRIDGE
    return s_br;
#else
    return s_ap;
#endif
}

bool netcore_sta_up(uint8_t ip4_out[4]) {
    if (s_sta_up && ip4_out) memcpy(ip4_out, s_sta_ip, 4);
    return s_sta_up;
}

int netcore_ap_client_count(void) {
    wifi_sta_list_t list;
    return esp_wifi_ap_get_sta_list(&list) == ESP_OK ? (int)list.num : 0;
}

// DHCP-server replies built since the last report (aid_lwip_hooks.h). Bumped
// from the tcpip thread, read + reset from the poller: plain counters, a
// rare lost count is harmless for a diagnostic.
static volatile uint32_t s_dhcp_offer, s_dhcp_ack, s_dhcp_nak;

void aid_dhcps_reply_hook(int msg_type) {
    if (msg_type == 2)      s_dhcp_offer++;
    else if (msg_type == 5) s_dhcp_ack++;
    else if (msg_type == 6) s_dhcp_nak++;
}

void netcore_dhcp_report(void) {
    uint32_t o = s_dhcp_offer, a = s_dhcp_ack, n = s_dhcp_nak;
    if (!(o | a | n)) return;
    s_dhcp_offer = s_dhcp_ack = s_dhcp_nak = 0;
    logln("[dhcp] 60s replies: offer=%lu ack=%lu nak=%lu",
          (unsigned long)o, (unsigned long)a, (unsigned long)n);
}

bool netcore_has_ssid(void) { return s_have_ssid; }

int netcore_sta_rssi(void) {
    if (!s_sta_up) return 0;
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

bool netcore_sta_ipinfo(char *ip, char *gw, char *mask, char *dns) {
    ip[0] = gw[0] = mask[0] = dns[0] = 0;
    if (!s_sta_up || !s_sta) return false;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_sta, &info) == ESP_OK) {
        snprintf(ip, 16, IPSTR, IP2STR(&info.ip));
        snprintf(gw, 16, IPSTR, IP2STR(&info.gw));
        snprintf(mask, 16, IPSTR, IP2STR(&info.netmask));
    }
    esp_netif_dns_info_t d;
    if (esp_netif_get_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &d) == ESP_OK)
        snprintf(dns, 16, IPSTR, IP2STR(&d.ip.u_addr.ip4));
    return true;
}

// Scan uplink networks. The STA is put into a scannable state first: pause
// auto-reconnect and stop any in-progress connection attempt (the driver rejects
// a scan while "STA is connecting"). Returns 0 on success; fills *count.
//
// With the uplink UP the scan runs without disconnecting (the driver allows a
// scan while associated): dropping the cabin uplink just to list networks cut
// the feed and every client for seconds. The radio still visits each channel,
// so AP clients see a short stall either way.
int netcore_scan(wifi_ap_record_t *recs, uint16_t max, uint16_t *count) {
    *count = 0;
    // A roam scan in flight would make ours fail as busy: let it finish.
    for (int i = 0; i < 30 && s_roam_scan; i++) vTaskDelay(pdMS_TO_TICKS(100));
    s_scanning = true;
    bool was_up = s_sta_up;
    if (!was_up) {
        s_no_reconnect = true;
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(120));   // let the connecting state clear
    }
    wifi_scan_config_t sc = { .show_hidden = true };
    esp_err_t e = esp_wifi_scan_start(&sc, true);   // blocking
    if (e == ESP_OK) {
        uint16_t n = 0;
        esp_wifi_scan_get_ap_num(&n);
        if (n > max) n = max;
        if (n) esp_wifi_scan_get_ap_records(&n, recs);
        *count = n;
    } else {
        ESP_LOGW(TAG, "scan_start failed: %s", esp_err_to_name(e));
    }
    s_scanning = false;
    if (!was_up) {
        s_no_reconnect = false;
        if (s_have_ssid) sta_connect("after scan");   // resume connecting to the uplink
    }
    return e == ESP_OK ? 0 : -1;
}

bool netcore_scanning(void) { return s_scanning; }

// ---- internet reachability probe ------------------------------------------
// An associated uplink says nothing about actual internet (walled gardens).
// Internet reachability = an HTTP generate_204 GET that must return EXACTLY 204.
// This tells real internet apart from a captive-portal intercept (which answers
// 200 + HTML or a 3xx redirect) and from no uplink (timeout). The earlier probe
// was a bare TCP handshake to a public-DNS IP (1.1.1.1:53) — but this Viasat
// satellite walled garden BLOCKS direct-IP-to-public-DNS on 53 *and* 443 while
// passing real hostname HTTPS, so the old probe reported "no internet" when there
// was internet (false red cloud). Measured cost on the metered link: ~127 B of
// response headers + framing ≈ 0.8 KB/probe; at the 60 s cadence below that is
// ~1.2 MB/day. Port 80 (no TLS) deliberately — HTTPS would add a ~2.5 KB
// handshake per probe. The body is never read: a real 204 has none, and a
// captive 200's HTML must not be downloaded on metered data.
#define INET_PROBE_URL "http://connectivitycheck.gstatic.com/generate_204"
static volatile bool s_inet;
static volatile bool s_inet_probe_now;
static volatile inet_state_t s_inet_state = INET_NO_UPLINK;

// Provider service hint (see netcore.h). Expires so a stalled position source
// cannot pin a stale "service off" verdict forever.
#define SVC_HINT_TTL_MS 120000
static volatile svc_tri_t s_svc = SVC_UNKNOWN;
static volatile uint32_t  s_svc_at_ms;
static char s_svc_reason[32];

void netcore_service_hint(svc_tri_t available, const char *reason) {
    s_svc = available;
    s_svc_at_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (reason) strlcpy(s_svc_reason, reason, sizeof s_svc_reason);
    else s_svc_reason[0] = 0;
}

static svc_tri_t svc_hint_fresh(void) {
    if (s_svc == SVC_UNKNOWN) return SVC_UNKNOWN;
    uint32_t age = (uint32_t)(esp_timer_get_time() / 1000) - s_svc_at_ms;
    return age > SVC_HINT_TTL_MS ? SVC_UNKNOWN : s_svc;
}

inet_state_t netcore_inet_state(void) { return s_inet_state; }

static const char *state_str(inet_state_t s) {
    switch (s) {
        case INET_OK:          return "ok";
        case INET_PORTAL:      return "portal";
        case INET_SERVICE_OFF: return "service_off";
        case INET_DOWN:        return "down";
        default:               return "no_uplink";
    }
}

const char *netcore_inet_state_str(void) { return state_str(s_inet_state); }

// Probe outcome. The distinction that matters is between "something answered
// but it wasn't a 204" (a captive portal is intercepting -> the user can fix
// this by signing in) and "nothing answered at all" (the link itself is down).
typedef enum { PROBE_204, PROBE_INTERCEPT, PROBE_NOLINK } probe_res_t;

static probe_res_t http204_probe(int timeout_ms) {
    esp_http_client_config_t c = {
        .url = INET_PROBE_URL,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,   // a captive 3xx must read as "not 204", not be followed
    };
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) return PROBE_NOLINK;
    esp_http_client_set_header(h, "User-Agent", "aidlink");
    probe_res_t res = PROBE_NOLINK;
    if (esp_http_client_open(h, 0) == ESP_OK) {          // GET, no request body
        // read status + headers only; the body is intentionally left unread
        if (esp_http_client_fetch_headers(h) >= 0) {
            int status = esp_http_client_get_status_code(h);
            // Exactly 204 is real internet. Anything else that still produced a
            // status line came from an intercepting portal (200 + HTML, a 3xx
            // redirect, or 511 Network Authentication Required).
            res = (status == 204) ? PROBE_204 : PROBE_INTERCEPT;
        }
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return res;
}

static void inet_task(void *arg) {
    (void)arg;
    uint32_t wait_ms = 3000;     // first probe shortly after boot
    for (;;) {
        for (uint32_t w = 0; w < wait_ms && !s_inet_probe_now; w += 500)
            vTaskDelay(pdMS_TO_TICKS(500));
        s_inet_probe_now = false;
        if (!s_sta_up) {
            if (s_inet_state != INET_NO_UPLINK) logln("internet: no uplink");
            s_inet_state = INET_NO_UPLINK; s_inet = false; wait_ms = 60000; continue;
        }
        probe_res_t pr = http204_probe(12000);   // 12 s tolerates satellite RTT (measured 1-10 s)
        // One lost probe on a loaded satellite link is not an outage: in flight
        // (2026-10-10) a single timed-out probe turned the indicator red for a
        // full minute while passenger traffic was flowing (7 such episodes in
        // 4 h). Confirm a drop from OK before reporting it.
        for (int k = 0; k < 2 && pr == PROBE_NOLINK && s_inet_state == INET_OK && s_sta_up; k++) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            pr = http204_probe(12000);
        }

        inet_state_t st;
        if (pr == PROBE_204)            st = INET_OK;
        else if (pr == PROBE_INTERCEPT) st = INET_PORTAL;        // sign-in needed
        else if (svc_hint_fresh() == SVC_NO) st = INET_SERVICE_OFF;
        else                            st = INET_DOWN;          // link itself is dead

        if (st != s_inet_state) {
            if (st == INET_SERVICE_OFF && s_svc_reason[0])
                logln("internet: service_off (%s)", s_svc_reason);
            else
                logln("internet: %s", state_str(st));
        }
        s_inet_state = st;
        s_inet = (st == INET_OK);
        wait_ms = 60000;         // every 60 s (~0.8 KB/probe; the plan is time-based, not metered)
    }
}

bool netcore_inet_up(void) { return s_inet; }

// STA reconnect with backoff. Reconnecting the instant the driver gives up made
// the single radio scan almost continuously while the cabin network was down
// (IFE reboot, gate): the SoftAP kept leaving its channel and the EFB stalled.
// 1, 2, 5, 10, then every 30 s; reset on a lease.
static const uint16_t RETRY_S[] = { 1, 2, 5, 10, 30 };
static unsigned s_retry_i;
static esp_timer_handle_t s_retry_tmr;

// Reconnect watchdog (2026-11-11, in flight): three times the uplink dropped
// (reason 7) and never came back until someone restarted the unit, which then
// connected within 5 s. The retry chain above is driven only by DISCONNECTED
// events, so an attempt that raises none (connect() refused, or associated but
// no DHCP lease) ended it for good. These timestamps let a 10 s watchdog see
// a dead chain and restart it.
static volatile uint32_t s_last_try_ms;    // last connect() call or STA event
static volatile uint32_t s_down_ms;        // when the uplink went down (0 = up)
static volatile uint32_t s_assoc_ms;       // associated (L2) but no IP yet, since
static bool s_ever_up;                     // uplink worked at least once this boot
static esp_timer_handle_t s_wd_tmr;
#define WD_MAGIC 0x57444f47u               // "WDOG"
static RTC_NOINIT_ATTR uint32_t s_wd_magic, s_wd_restarts;   // per power cycle
#define WD_ASSOC_NOIP_S  40   // associated this long without a lease: start over
#define WD_IDLE_S        45   // no attempt and no event this long: chain is dead
#define WD_RESTART_S    240   // down this long (after having worked): restart
#define WD_MAX_RESTARTS   2   // per power cycle, so a cabin Wi-Fi that is really
                              // off (ground, descent) cannot cause a restart loop

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void sta_connect(const char *why) {
    s_last_try_ms = ms_now();
    esp_err_t e = esp_wifi_connect();
    if (e != ESP_OK && e != ESP_ERR_WIFI_CONN) {
        // No DISCONNECTED will follow a refused call: reschedule ourselves, or
        // the chain dies here.
        logln("[sta] connect (%s) refused: %s, retrying in 5 s", why, esp_err_to_name(e));
        if (s_retry_tmr) { esp_timer_stop(s_retry_tmr); esp_timer_start_once(s_retry_tmr, 5000000ULL); }
    }
}

static void retry_cb(void *arg) {
    if (s_have_ssid && !s_no_reconnect && !s_sta_up) sta_connect("retry");
}

static void wd_restart_task(void *arg) {
    power_restart("uplink stuck");   // detaches USB first, then esp_restart()
    vTaskDelete(NULL);
}

// Roaming (2026-12-09). A cabin has several APs under one SSID, and the STA
// picks the strongest only when it connects: from a seat or galley far from
// that AP it then stays on it at -79..-88 dBm for the whole flight, with feed
// polls taking 6-8 s. When the link stays weak, scan for the same SSID on the
// other APs; if one is clearly stronger, drop and reconnect. The connect scan
// sorts by signal (sort_method below), so the driver lands on the better AP
// without a BSSID lock that could strand us if that AP goes away.
#define ROAM_RSSI_DBM    (-78)   // weak below this ...
#define ROAM_WEAK_TICKS  2       // ... for this many 10 s watchdog ticks (20 s)
#define ROAM_MARGIN_DB   8       // a candidate must beat the current AP by this
#define ROAM_COOLDOWN_S  120     // between roam scans (each costs ~1 s off-channel)
static int      s_roam_weak;                 // consecutive weak ticks
static uint32_t s_roam_last_ms;              // last roam scan started
static int8_t   s_roam_cur_rssi;
static uint8_t  s_roam_cur_bssid[6];
static uint8_t  s_roam_ssid[33];             // outlives the non-blocking scan

static void roam_check(void) {
    if (!s_have_ssid || s_no_reconnect || s_scanning || s_roam_scan) return;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return;
    if (ap.rssi >= ROAM_RSSI_DBM) { s_roam_weak = 0; return; }
    if (++s_roam_weak < ROAM_WEAK_TICKS) return;
    uint32_t now = ms_now();
    if (s_roam_last_ms && now - s_roam_last_ms < ROAM_COOLDOWN_S * 1000u) return;
    wifi_config_t cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) return;
    s_roam_last_ms = now;
    s_roam_cur_rssi = ap.rssi;
    memcpy(s_roam_cur_bssid, ap.bssid, sizeof s_roam_cur_bssid);
    memcpy(s_roam_ssid, cfg.sta.ssid, sizeof cfg.sta.ssid);
    s_roam_ssid[32] = 0;
    // Same SSID only, short active dwell, back to the home channel between
    // channels: the AP clients (EFB) see short stalls, not a 2 s blackout.
    wifi_scan_config_t sc = {
        .ssid = s_roam_ssid,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 30, .max = 60 },
    };
    s_roam_scan = true;
    esp_err_t e = esp_wifi_scan_start(&sc, false);
    if (e != ESP_OK) {
        s_roam_scan = false;
        logln("[sta] roam scan refused: %s", esp_err_to_name(e));
        return;
    }
    logln("[sta] weak uplink %d dBm ch %u for %ds: scanning for a stronger AP",
          ap.rssi, ap.primary, ROAM_WEAK_TICKS * 10);
}

static void roam_scan_done(void) {
    s_roam_scan = false;
    wifi_ap_record_t r;
    int best = -127, seen = 0;
    uint8_t bb[6] = {0}, bch = 0;
    while (esp_wifi_scan_get_ap_record(&r) == ESP_OK) {   // one at a time: small stack
        seen++;
        if (!memcmp(r.bssid, s_roam_cur_bssid, sizeof r.bssid)) continue;
        if (r.rssi > best) { best = r.rssi; memcpy(bb, r.bssid, sizeof bb); bch = r.primary; }
    }
    esp_wifi_clear_ap_list();
    if (!s_sta_up || s_no_reconnect) return;
    if (best < s_roam_cur_rssi + ROAM_MARGIN_DB) {
        logln("[sta] roam: no stronger AP (%d heard, best other %d dBm vs %d now)",
              seen, seen > 1 ? best : 0, s_roam_cur_rssi);
        return;
    }
    logln("[sta] roam: %02x:%02x:%02x:%02x:%02x:%02x ch %u at %d dBm vs %d now, reconnecting",
          bb[0], bb[1], bb[2], bb[3], bb[4], bb[5], bch, best, s_roam_cur_rssi);
    s_roam_weak = 0;
    s_retry_i = 0;
    esp_wifi_disconnect();   // DISCONNECTED -> retry chain -> connect sorts by signal
}

static void wd_cb(void *arg) {
    if (s_sta_up) { roam_check(); return; }
    if (!s_have_ssid || s_no_reconnect || s_scanning) return;
    uint32_t now = ms_now();
    if (!s_down_ms) s_down_ms = now;
    uint32_t down_s = (now - s_down_ms) / 1000;
    if (s_assoc_ms && (now - s_assoc_ms) / 1000 >= WD_ASSOC_NOIP_S) {
        logln("[sta] watchdog: associated %lus without a DHCP lease, starting over",
              (unsigned long)((now - s_assoc_ms) / 1000));
        s_assoc_ms = 0;
        s_last_try_ms = now;
        esp_wifi_disconnect();            // raises DISCONNECTED: the chain resumes
    } else if ((now - s_last_try_ms) / 1000 >= WD_IDLE_S) {
        logln("[sta] watchdog: reconnect chain idle %lus (down %lus, attempt %u), kicking",
              (unsigned long)((now - s_last_try_ms) / 1000), (unsigned long)down_s, s_retry_i);
        esp_wifi_disconnect();
        sta_connect("watchdog");
    }
    if (s_ever_up && down_s >= WD_RESTART_S && s_wd_restarts < WD_MAX_RESTARTS) {
        s_wd_restarts++;
        s_wd_magic = WD_MAGIC;
        logln("[sta] watchdog: uplink down %lus after working, restart %lu/%d",
              (unsigned long)down_s, (unsigned long)s_wd_restarts, WD_MAX_RESTARTS);
        s_down_ms = now;                  // once per window even if the task is slow
        xTaskCreate(wd_restart_task, "wd_rst", 3072, NULL, 5, NULL);
    }
}

static void wifi_evt(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_have_ssid && !s_no_reconnect) sta_connect("start");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // Associated (L2); DHCP still to come. The watchdog starts over if no
        // lease follows within WD_ASSOC_NOIP_S.
        s_assoc_ms = ms_now(); s_last_try_ms = s_assoc_ms;
        if (s_retry_i) {
            wifi_event_sta_connected_t *c = data;
            logln("[sta] associated ch %u (attempt %u), waiting for DHCP", c->channel, s_retry_i);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_sta_up = false;
        s_inet = false;
        s_assoc_ms = 0;
        s_last_try_ms = ms_now();
        if (!s_down_ms) s_down_ms = s_last_try_ms;
        // Not just s_inet: the self-heal and the display read the STATE, which
        // otherwise kept saying "ok" until the probe's next pass (up to ~72 s).
        if (s_inet_state != INET_NO_UPLINK) logln("internet: no uplink (STA disconnected)");
        s_inet_state = INET_NO_UPLINK;
        if (s_have_ssid && !s_no_reconnect) {
            wifi_event_sta_disconnected_t *e = data;
            unsigned i = s_retry_i < sizeof RETRY_S / sizeof RETRY_S[0]
                       ? s_retry_i : sizeof RETRY_S / sizeof RETRY_S[0] - 1;
            // The reason code tells roaming / beacon loss / auth failure apart in
            // a post-flight flog; log the first 5 and then every 10th of a streak
            // (only the 1st was visible in the stuck cases of 2026-11-11).
            if (s_retry_i < 5 || s_retry_i % 10 == 0)
                logln("[sta] disconnected: reason %d, rssi %d, retry in %us (attempt %u)",
                      e->reason, e->rssi, RETRY_S[i], s_retry_i + 1);
            s_retry_i++;
            if (s_retry_tmr) { esp_timer_stop(s_retry_tmr);
                               esp_timer_start_once(s_retry_tmr, (uint64_t)RETRY_S[i] * 1000000ULL); }
            else sta_connect("event");
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        if (s_roam_scan) roam_scan_done();   // the portal's scan reads its own results
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        logln("AP client joined %02X:%02X:%02X:%02X:%02X:%02X",
              e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        // Whether the client left holding a lease is the post-flight answer
        // to "did DHCP ever complete for it" (an iPhone that never gets one
        // leaves with reason 8 after ~60 s, then rejoins).
        esp_netif_pair_mac_ip_t pr = {0};
        memcpy(pr.mac, e->mac, sizeof pr.mac);
        esp_netif_t *down = netcore_downstream_netif();
        bool leased = down && esp_netif_dhcps_get_clients_by_mac(down, 1, &pr) == ESP_OK && pr.ip.addr;
        char lease[24] = "no lease";
        if (leased) snprintf(lease, sizeof lease, "lease " IPSTR, IP2STR(&pr.ip));
        logln("AP client left  %02X:%02X:%02X:%02X:%02X:%02X (reason %d, %s)",
              e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->reason, lease);
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        // Posted by esp_netif's DHCP-server callback after an ACK went out
        // (any downstream netif, so the bridge too): the lease actually granted.
        ip_event_ap_staipassigned_t *e = data;
        logln("[dhcp] lease " IPSTR " -> %02X:%02X:%02X:%02X:%02X:%02X", IP2STR(&e->ip),
              e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        s_sta_ip[0] = esp_ip4_addr1_16(&e->ip_info.ip);
        s_sta_ip[1] = esp_ip4_addr2_16(&e->ip_info.ip);
        s_sta_ip[2] = esp_ip4_addr3_16(&e->ip_info.ip);
        s_sta_ip[3] = esp_ip4_addr4_16(&e->ip_info.ip);
        s_sta_up = true;
        s_assoc_ms = 0;
        s_ever_up = true;
        if (s_retry_i > 1) logln("[sta] connected after %u attempts", s_retry_i);
        if (s_down_ms && (ms_now() - s_down_ms) > 10000)
            logln("[sta] uplink back after %lus down", (unsigned long)((ms_now() - s_down_ms) / 1000));
        s_down_ms = 0;
        // The cabin network drops the STA every ~30.5 min (reason 1, 2026-10-10),
        // which is where a 1 h lease would renew. Log what the server granted so
        // the flash log can confirm or rule that out.
        {
            struct netif *n = esp_netif_get_netif_impl(s_sta);
            struct dhcp *d = n ? netif_dhcp_data(n) : NULL;
            wifi_ap_record_t ap = {0};
            esp_wifi_sta_get_ap_info(&ap);
            logln("[sta] up " IPSTR " ch %u rssi %d, dhcp lease %lus renew %lus",
                  IP2STR(&e->ip_info.ip), ap.primary, ap.rssi,
                  d ? (unsigned long)d->offered_t0_lease : 0UL,
                  d ? (unsigned long)d->offered_t1_renew : 0UL);
        }
        s_retry_i = 0;
        s_inet_probe_now = true;   // uplink just came up — probe internet promptly
        ESP_LOGI(TAG, "[STA] up IP=" IPSTR, IP2STR(&e->ip_info.ip));
    }
}

// Parse a dotted-quad string to a network-order IPv4 addr (0 on failure).
static uint32_t ip4_of(const char *s) {
    ip4_addr_t a;
    return ip4addr_aton(s, &a) ? a.addr : 0;
}

// Configure the downstream netif's IP, DHCP pool, and DNS offer (its own IP ->
// our forwarder). Works on either the SoftAP or the bridge netif.
static void configure_dhcp(esp_netif_t *nif, const aidlink_cfg_t *c) {
    esp_netif_dhcps_stop(nif);

    uint32_t ap_addr = ip4_of(c->ap_ip);
    uint32_t ap_mask = ip4_of(c->ap_mask);
    uint32_t lease_start = ip4_of(c->ap_lease);
    if (!ap_addr) ap_addr = ip4_of("172.20.1.1");
    if (!ap_mask) ap_mask = ip4_of("255.255.255.192");
    if (!lease_start) lease_start = (ap_addr & 0x00FFFFFF) | (((ap_addr >> 24) + 1) << 24);

    esp_netif_ip_info_t ip = {0};
    ip.ip.addr = ap_addr; ip.gw.addr = ap_addr; ip.netmask.addr = ap_mask;
    ESP_ERROR_CHECK(esp_netif_set_ip_info(nif, &ip));

    // DHCP lease pool: from ap_lease for ap_dhcp_count addresses.
    int count = c->ap_dhcp_count ? c->ap_dhcp_count : 1;
    uint8_t last = (lease_start >> 24) & 0xFF;
    int end_last = last + count - 1; if (end_last > 254) end_last = 254;
    dhcps_lease_t lease = {0};
    lease.enable = true;
    lease.start_ip.addr = lease_start;
    lease.end_ip.addr = (lease_start & 0x00FFFFFF) | ((uint32_t)end_last << 24);
    esp_netif_dhcps_option(nif, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS, &lease, sizeof(lease));
    uint32_t lease_min = c->ap_lease_min ? c->ap_lease_min : 120;
    esp_netif_dhcps_option(nif, ESP_NETIF_OP_SET, ESP_NETIF_IP_ADDRESS_LEASE_TIME, &lease_min, sizeof(lease_min));

    // Offer our own IP as the DNS server; the forwarder relays to the uplink.
    esp_netif_dns_info_t di = {0};
    di.ip.type = ESP_IPADDR_TYPE_V4;
    di.ip.u_addr.ip4.addr = ap_addr;
    esp_netif_set_dns_info(nif, ESP_NETIF_DNS_MAIN, &di);
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(nif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));

    esp_err_t e = esp_netif_dhcps_start(nif);
    esp_netif_ip_info_t got = {0};
    esp_netif_get_ip_info(nif, &got);
    ESP_LOGI(TAG, "[NET] DHCP on %s: %s IP=" IPSTR " pool " IPSTR "+%d",
             esp_netif_get_desc(nif), e == ESP_OK ? "started" : esp_err_to_name(e),
             IP2STR(&got.ip), IP2STR(&lease.start_ip), count);
}

#if AIDLINK_BRIDGE
// Build the L2 bridge that fronts the Wi-Fi AP (added here) and the USB-NCM port
// (added later by usb_ncm_start). The bridge owns the AID IP/DHCP; NAPT is
// enabled on it by the caller. s_ap must already be a bridged AP port (created
// with flags=AUTOUP, ip_info=NULL). Returns with the bridge started.
static void build_bridge(const aidlink_cfg_t *c) {
    uint32_t ap_addr = ip4_of(c->ap_ip);
    uint32_t ap_mask = ip4_of(c->ap_mask);
    if (!ap_addr) ap_addr = ip4_of("172.20.1.1");
    if (!ap_mask) ap_mask = ip4_of("255.255.255.192");
    static esp_netif_ip_info_t brip;   // must outlive esp_netif_new
    memset(&brip, 0, sizeof brip);
    brip.ip.addr = ap_addr; brip.gw.addr = ap_addr; brip.netmask.addr = ap_mask;

    esp_netif_inherent_config_t brc = ESP_NETIF_INHERENT_DEFAULT_BR_DHCPS();
    brc.ip_info = &brip;                                  // override the 192.168.4.1 default
    static bridgeif_config_t brinfo = {                  // must outlive the netif
        .max_fdb_dyn_entries = 16, .max_fdb_sta_entries = 4, .max_ports = 4,
    };
    brc.bridge_info = &brinfo;
    esp_read_mac(brc.mac, ESP_MAC_WIFI_SOFTAP);          // bridge MAC = device (AP) MAC
    esp_netif_config_t brcfg = { .base = &brc, .stack = ESP_NETIF_NETSTACK_DEFAULT_BR };
    s_br = esp_netif_new(&brcfg);

    esp_netif_br_glue_handle_t glue = esp_netif_br_glue_new();
    ESP_ERROR_CHECK(esp_netif_br_glue_add_wifi_port(glue, s_ap));
    ESP_ERROR_CHECK(esp_netif_attach(s_br, glue));
    // The glue owns the bridge lifecycle: on WIFI_EVENT_AP_START it starts the
    // bridge, adds the AP port, and (DHCP_SERVER flag) starts DHCP. We apply our
    // custom pool afterwards in netcore_start, once the bridge is up.
}
#endif

esp_netif_t *netcore_start(const aidlink_cfg_t *c) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_evt, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_evt, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, wifi_evt, NULL, NULL));
    const esp_timer_create_args_t ta = { .callback = retry_cb, .name = "sta_retry" };
    esp_timer_create(&ta, &s_retry_tmr);
    // The restart counter survives only a software reset behind its magic.
    if (esp_reset_reason() != ESP_RST_SW || s_wd_magic != WD_MAGIC) { s_wd_restarts = 0; s_wd_magic = WD_MAGIC; }
    const esp_timer_create_args_t tw = { .callback = wd_cb, .name = "sta_wd" };
    if (esp_timer_create(&tw, &s_wd_tmr) == ESP_OK) esp_timer_start_periodic(s_wd_tmr, 10000000ULL);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    s_sta = esp_netif_create_default_wifi_sta();
#if AIDLINK_BRIDGE
    // AP as a bridged L2 port: no IP of its own, keep AUTOUP so it comes up to be
    // bridged. The bridge (built below) holds the AID IP + DHCP + NAPT.
    esp_netif_inherent_config_t apc = ESP_NETIF_INHERENT_DEFAULT_WIFI_AP();
    apc.flags = ESP_NETIF_FLAG_AUTOUP;
    apc.ip_info = NULL;
    s_ap = esp_netif_create_wifi(WIFI_IF_AP, &apc);
    ESP_ERROR_CHECK(esp_wifi_set_default_wifi_ap_handlers());
#else
    s_ap = esp_netif_create_default_wifi_ap();
#endif

    // STA config
    s_have_ssid = c->sta_ssid[0] != 0;
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, c->sta_ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, c->sta_pass, sizeof(sta.sta.password));
    // A cabin has several APs under one SSID. The zero-init default (fast scan)
    // joined the FIRST one heard from channel 1 up, however weak (-77..-88 dBm
    // seen in flight); scan them all and take the strongest.
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // 802.11k/v (2026-12-09): let a managed cabin network steer us. With k the
    // AP can ask for neighbour reports, with v it can send a BSS transition
    // request naming a better AP, and the supplicant moves there. Networks
    // without them ignore the flags. Complements the RSSI roam in wd_cb().
    sta.sta.rm_enabled = 1;
    sta.sta.btm_enabled = 1;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));

    // AP config
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, c->ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(c->ap_ssid);
    strlcpy((char *)ap.ap.password, c->ap_pass, sizeof(ap.ap.password));
    // The portal's AP settings, applied (they used to be stored and ignored).
    int maxc = c->ap_max_clients > 0 ? c->ap_max_clients : 8;
    ap.ap.max_connection = maxc > 10 ? 10 : maxc;
    ap.ap.ssid_hidden = c->ap_hidden ? 1 : 0;
    ap.ap.authmode = strlen(c->ap_pass) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    // Single radio: once the STA is associated the AP follows the uplink's
    // channel regardless; ap_channel only applies while there is no uplink.
    ap.ap.channel = (c->ap_channel >= 1 && c->ap_channel <= 13) ? c->ap_channel : 0;
    ap.ap.csa_count = 3;   // announce a channel change to clients (follow-STA)
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

#if AIDLINK_BRIDGE
    build_bridge(c);        // creates s_br, bridges the AP port, starts DHCP on the bridge
#else
    configure_dhcp(s_ap, c);
#endif

    // 20 MHz channels on both sides. A 40 MHz channel in 2.4 GHz overlaps a
    // second one, and a cabin is full of other networks and phones: 20 MHz
    // holds up better at low signal, and the feed and ADBP traffic are a few
    // kB/s, so the extra width buys nothing here.
    esp_err_t bw_sta = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_err_t bw_ap  = esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
    logln("[net] bandwidth HT20: sta %s, ap %s", esp_err_to_name(bw_sta), esp_err_to_name(bw_ap));

    ESP_ERROR_CHECK(esp_wifi_start());
    // A router must not doze: the IDF default (WIFI_PS_MIN_MODEM) lets the STA
    // sleep between beacons, adding wake-up latency and buffering at the cabin
    // AP for every forwarded packet. Power is not a constraint here.
    esp_wifi_set_ps(WIFI_PS_NONE);

    // Drop the 802.11b rates on the AP. Broadcast, multicast and management
    // frames go out at the lowest supported basic rate: with 11b enabled that is
    // 1 Mbit/s, roughly 6x the airtime of the 6 Mbit/s OFDM basic rate for the
    // same frame. In a cabin we share one congested 2.4 GHz channel with the
    // uplink AP and every other passenger, AND the AP+STA are the same radio, so
    // that airtime is the scarce resource -- measured as a jittery client hop
    // (3.5/15.2/113.5 ms) against 1.1/1.7/3.4 ms over the USB cable. Every EFB,
    // phone and laptop is 802.11n or better; only a genuinely 11b-only client
    // would be excluded, and none exists on this aircraft.
    esp_err_t rate_err = esp_wifi_config_11b_rate(WIFI_IF_AP, true);
    ESP_LOGI(TAG, "[NET] AP 11b rates %s",
             rate_err == ESP_OK ? "disabled" : esp_err_to_name(rate_err));

#if AIDLINK_BRIDGE
    // The glue starts the bridge netif on WIFI_EVENT_AP_START but only brings its
    // link "up" on the first Wi-Fi association (WIFI_EVENT_AP_STACONNECTED). We
    // need the bridge up unconditionally — a USB client alone, with no Wi-Fi
    // client, must still get DHCP/NAPT — so we connect it ourselves once the glue
    // has created it (AP_START), then apply our DHCP pool. action_connected only
    // brings the link up (no netif_add), so it won't collide with the glue.
    vTaskDelay(pdMS_TO_TICKS(300));                      // let AP_START reach the glue
    esp_netif_action_connected(s_br, NULL, 0, NULL);     // bring the bridge link up
    for (int i = 0; i < 20 && !esp_netif_is_netif_up(s_br); i++) vTaskDelay(pdMS_TO_TICKS(50));
    configure_dhcp(s_br, c);
#endif

    esp_netif_t *down = netcore_downstream_netif();
    if (c->napt_enable) {
        esp_err_t e = esp_netif_napt_enable(down);
        ESP_LOGI(TAG, "[NET] NAPT %s", e == ESP_OK ? "ON" : "FAILED");
    }
    ESP_LOGI(TAG, "[NET] %s AID IP=%s mask=%s DNS->self%s", c->ap_ssid, c->ap_ip, c->ap_mask,
             netcore_bridge_netif() ? " (bridged AP+USB)" : "");

    dnsfwd_start(s_sta, c->ap_client_dns);
    // 4 KB: runs a whole esp_http_client request plus logln() on this stack.
    xTaskCreate(inet_task, "inetprobe", 4096, NULL, 2, NULL);
    return s_sta;
}
