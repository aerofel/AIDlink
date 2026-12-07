// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 AIDlink contributors
//
// Device configuration (persisted in NVS namespace "aidlink"). This header is
// intentionally free of ESP-IDF types so the pure helpers below can be built and
// unit-tested on the host with a plain C compiler.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

// ARINC 834 AID Web API version, reported to EFB probes (getAPIVersion) and
// shown in /status. Fixed in code — v9 shipped "3.1" and EFBs (e.g. Jeppesen
// FliteDeck) detect the AID against it; bump ONLY when the served API surface
// actually changes, never per-aircraft (it is not a configuration item).
#define AID_API_VERSION "3.1"

typedef struct {
    // --- uplink (STA) ---
    char    sta_ssid[33];      // uplink SSID we connect to
    char    sta_pass[65];      // uplink passphrase
    bool    sta_dhcp;          // true = DHCP, false = static below
    char    sta_ip[16], sta_gw[16], sta_mask[16], sta_dns[16];  // static uplink
    // --- SoftAP downstream ---
    char    ap_ssid[33];       // our SoftAP SSID
    char    ap_pass[65];       // our SoftAP passphrase
    bool    ap_hidden;         // hide SSID beacon
    char    ap_ip[16];         // SoftAP / AID IP (e.g. "172.20.1.1")
    char    ap_mask[16];       // SoftAP netmask (e.g. "255.255.255.192")
    char    ap_lease[16];      // DHCP pool start IP (e.g. "172.20.1.2")
    uint16_t ap_lease_min;     // DHCP lease time, minutes
    int      ap_dhcp_count;    // DHCP pool size
    int      ap_channel;       // 0 = follow STA
    int      ap_max_clients;   // 1..10
    char    ap_client_dns[16]; // optional forced client DNS ("" = live uplink resolver)
    // --- USB-NCM downstream (S3) ---
    uint8_t usb_ip[4];         // USB-NCM gateway IP (S3 only, e.g. 172.20.2.1)
    uint8_t usb_prefix;        // USB-NCM subnet prefix length (e.g. 29)
    bool    napt_enable;       // master NAT switch
    // --- device / services ---
    char    dev_name[32];      // hostname -> mDNS <dev_name>.local
    uint16_t adbp_port;        // ADBP TCP port (default 24000)
    uint16_t ds_port;          // EFB DataStreamPort (default 51000)
    // ADBP push framing (ARINC-834 experiment): frame_len 0=full/1=method/2=omit,
    // frame_delim 0=none/1=CRLF/2=LF/3=NUL, frame_prolog_each = XML prolog every frame.
    int      frame_len, frame_delim; bool frame_prolog_each;
    // unSubscribe reply (FliteDeck reconnect speed, 2026-12-07):
    // 0 = legacy: errorcode 0 + empty <parameters>
    // 1 = FOMAX spec (ISI 46.26.00008 §2.6.5): errorcode 0, no <parameters>
    // 2 = spec, and errorcode 7 (INVALID_PORT) when no subscription matched
    int      adbp_unsub_mode;
    // Aircraft identity as reported by the live position feed — RAM-only, empty
    // on every boot (never loaded from or saved to NVS): the feed is
    // AUTHORITATIVE and a reboot deliberately forgets what it said.
    // It is no longer the ONLY source: the id_* fields below are a persisted
    // fallback used strictly for whatever the feed leaves empty, because GNSS
    // supplies no identity at all and a GPS-only boot would otherwise have no
    // tail, flight number or route.
    char    ac_tail[12], ac_type[8];
    // --- theoretical-ETA performance profile (persisted, unlike identity:
    //     the selection must survive a reboot mid-flight) ---
    char    perf_type[8];      // perfdb ICAO type code ("" = plain GS estimator)
    bool    winds_enable;      // statistical winds aloft in the profile
    // --- position source ---
    int      src_type;         // 0=Viasat, 1=Panasonic, 2=custom
    char     vs_url[128];      // custom/test source URL
    uint32_t poll_ms, stale_ms;
    // Dead-reckoning hold (spec 2026-08-13): after stale_ms, ADBP keeps serving
    // the extrapolated position as valid for this long before going NCD, so a
    // feed stall does not blank the EFB ownship. 0 = off (NCD at stale_ms).
    uint32_t dr_hold_ms;
    // --- wired GNSS source ---
    bool     gps_enable;       // allow GPS to be chosen at all
    int      gps_pref;         // preferred source: 0 = Wi-Fi feed, 1 = GPS
    // --- manual aircraft identity (persisted fallback, see ac_tail above) ---
    // Used ONLY for fields the live feed leaves empty; the feed always wins.
    char     id_tail[12], id_flight[16], id_orig[8], id_dest[8];
    // --- emulator ---
    bool     sim_enable;
    double   sim_lat, sim_lon, sim_trk, sim_gs, sim_alt;
    // --- logging ---
    bool     log_enable;
    // --- onboard screen ---
    // Backlight off and panel asleep after this many minutes without a touch
    // or key press (power saving in flight); any touch wakes it. 0 = always on.
    uint32_t scr_sleep_min;
    // --- auth (settings-page login; salted SHA-256, no plaintext) ---
    bool     auth_enable;
    char     auth_user[24];
    char     auth_hash[65];    // 64 hex chars + NUL
    char     auth_salt[24];
} aidlink_cfg_t;

// Pure helper (host-testable): host-order netmask for a CIDR prefix.
// prefix 26 -> 0xFFFFFFC0, prefix 29 -> 0xFFFFFFF8, prefix 0 -> 0.
uint32_t cfg_netmask_from_prefix(uint8_t prefix);

// Check a configuration before it is saved. Appends one human-readable reason
// per problem to err ("; "-separated) and returns how many were found; 0 = ok.
// Catches what would otherwise brick connectivity after the reboot: a mask or
// pool that does not fit the AID subnet, a port of 0, a sub-8-char AP
// passphrase (which used to turn the AP silently OPEN), DR timings out of range.
int cfg_validate(const aidlink_cfg_t *c, char *err, size_t cap);

// Load config from NVS, seeding defaults for any missing key.
void cfg_load(aidlink_cfg_t *c);

// Persist config to NVS. Returns 0 on success, -1 on error.
int cfg_save(const aidlink_cfg_t *c);
// Replace the live config with *next and persist it, atomically with respect
// to every other cfg_save() (the user key, the poller). On a failed NVS write
// the live config is left exactly as it was. Returns 0 on success.
int cfg_commit(aidlink_cfg_t *live, const aidlink_cfg_t *next);
