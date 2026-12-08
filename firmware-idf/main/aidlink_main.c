// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 AIDlink contributors
#include <stdio.h>
#include <string.h>
#include "esp_system.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "nvs_flash.h"
#include "config.h"
#include "netcore.h"
#include "usb_ncm.h"
#include "auth.h"
#include "web.h"
#include "pos.h"
#include "adbp.h"
#include "gps.h"
#include "button.h"
#include "supervisor.h"
#include "sdkconfig.h"
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
#include "esp_core_dump.h"
#endif
#include "poller.h"
#include "services.h"
#include "log.h"
#include "flog.h"
#include "memwatch.h"
#include "statusled.h"
#include "board.h"
#include "display.h"
#include "battery.h"

static const char *TAG = "aidlink";
static aidlink_cfg_t cfg;   // static: consulted by the web server for the device's lifetime

void app_main(void) {
    ESP_LOGI(TAG, "[aidlink-idf] boot %s (%s)", CONFIG_IDF_TARGET, board_get()->name);

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    pos_init();
    log_init();
    cfg_load(&cfg);
    flog_init();               // persistent flash log (no-op without a flog partition)
    log_set_sink(flog_line);   // every captured logln line also lands on flash
    // Capture from here on. It used to start in web_start() with the saved
    // setting (off by default) and only came on in display_start(), so boot-
    // time evidence — self-heal / supervisor restarts, a stored core dump,
    // touch detection — was logged while capture was off and silently lost.
    // Display boards always capture (display.c forces it too).
    log_set_enable(cfg.log_enable || board_get()->panel != NULL);
    memwatch_init();           // failed-alloc hook + PSRAM-first mbedTLS allocator (before Wi-Fi)
    supervisor_start();        // task liveness: restart on a hung adbp/poller/dnsfwd/display/gps
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    {   // make a stored post-mortem visible in the flash log
        size_t a, sz;
        if (esp_core_dump_image_check() == ESP_OK && esp_core_dump_image_get(&a, &sz) == ESP_OK && sz)
            logln("[boot] core dump stored (%u bytes) - download /coredump", (unsigned)sz);
    }
#endif

    // First-boot credential seed: default login admin / password (salted SHA-256).
    if (cfg.auth_hash[0] == 0) {
        auth_rand_hex(cfg.auth_salt, 8);
        auth_hash(cfg.auth_salt, "password", cfg.auth_hash);
        cfg.auth_enable = true;
        if (cfg.auth_user[0] == 0) strcpy(cfg.auth_user, "admin");
        cfg_save(&cfg);
        ESP_LOGI(TAG, "seeded default login admin/password");
    }
    auth_init();

    battery_start();       // Li-ion gauge ADC (boards with a sense pin)
    battery_boot_guard();  // empty cell on battery: back to sleep before Wi-Fi
    netcore_start(&cfg);
    usb_ncm_start(&cfg);   // USB-NCM cable networking (no-op without native USB)
    web_start(&cfg);
    adbp_start(&cfg);      // ARINC-834 ADBP position feed
    gps_start();           // wired GNSS receiver (boards that declare pins)
    button_start(&cfg);    // user key + touch panel: hold swaps position source
    poller_start(&cfg);    // position source poller + emulator
    services_start(&cfg);  // mDNS: <dev_name>.local + service advertisement
    statusled_start();     // onboard RGB status LED (boards that have one)
    display_start(&cfg);   // onboard flight display (boards that have one)
}
