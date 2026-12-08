// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 AIDlink contributors
#include "board.h"
#include "sdkconfig.h"
#include <string.h>
#include <stdint.h>
#include "esp_mac.h"
#include "esp_log.h"

// The display drivers only exist on targets with the LCD peripheral. On the
// classic ESP32 the pointers resolve to NULL and the symbols are never
// referenced, so the linker never looks for them.
#if CONFIG_IDF_TARGET_ESP32S3
#include "paneldrv.h"
#define DISP(p, l)  .panel = &(p), .layout = &(l),
#else
#define DISP(p, l)  .panel = NULL, .layout = NULL,
#endif

// --- hardware profiles, one per BOARD MODEL ---------------------------------
// Several units of the same model share a profile, so a new unit costs one line
// in FLEET below rather than a copy of the whole struct.
static const board_t PROF_S3_DEVKIT = {
    .name = "esp32s3-devkit",
    .panel = NULL, .layout = NULL,
    .led = LED_WS2812, .led_gpio = 48,
    // MAX-M8Q GNSS HAT wired 2026-07-26. 16/12 are the fleet-safe pair; 21 is
    // free on this unit (octal PSRAM uses 33-37, native USB uses 19/20), unlike
    // the T3-S3 where 21 is QWIIC SCL + LoRa DIO3.
    .gps_rx = 16, .gps_tx = 12, .gps_pps = 21, .btn_gpio = -1,
    .bat_adc_gpio = -1, .pwr_btn_gpio = -1, .pwr_en_gpio = -1,
};

static const board_t PROF_TDISPLAY_S3 = {
    .name = "lilygo-tdisplay-s3",
    .disp_desc = "ST7789 320x170 display",
    DISP(panel_st7789, layout_tdisplay)
    // GPIO48 here is LCD data D7 — driving WS2812 pulses onto it would corrupt
    // the panel, so this board has no controllable LED.
    .led = LED_NONE, .led_gpio = -1,
    // RX/TX are the fleet-safe pair; PPS on 21 is safe here and on the devkit,
    // but NOT on the T3-S3 (QWIIC SCL + LoRa DIO3).
    .gps_rx = 16, .gps_tx = 12, .gps_pps = 21,
    .btn_gpio = 14,                   // user key, unused by the rest of the firmware
    // BAT -> 100k/100k -> GPIO4 (ADC1_CH3), always connected (LilyGO schematic)
    .bat_adc_gpio = 4,
    // BOOT (GPIO0) is free once the app runs: it is a strapping pin only at
    // chip reset, and a deep-sleep wake is a core reset, so waking on it is safe
    .pwr_btn_gpio = 0,
    .pwr_en_gpio = 15,
};

// Same panel, pins and layout as the plain T-Display-S3 — the Touch variant
// only adds a CST816 on I2C. Its INT (16) and RST (21) take exactly the two
// GPIOs Board 3 uses for GNSS RX and PPS, so this model has no wired GNSS.
static const board_t PROF_TDISPLAY_S3_TOUCH = {
    .name = "lilygo-tdisplay-s3-touch",
    .disp_desc = "ST7789 320x170 display + CST816 touch",
    DISP(panel_st7789, layout_tdisplay)
    .led = LED_NONE, .led_gpio = -1,             // GPIO48 is LCD D7 here too
    .gps_rx = -1, .gps_tx = -1, .gps_pps = -1,
    .btn_gpio = 14,
    .touch = TOUCH_CST816, .touch_sda = 18, .touch_scl = 17, .touch_rst = 21,
    .bat_adc_gpio = 4,                           // same divider as Board 3
    .pwr_btn_gpio = 0,                           // BOOT, as on Board 3
    .pwr_en_gpio = 15,                           // LCD + sense rail, as on Board 3
};

static const board_t PROF_T3S3 = {
    .name = "lilygo-t3s3",
    .disp_desc = "SSD1306 128x64 OLED",
    DISP(panel_ssd1306, layout_oled)
    // plain LED, not addressable; LoRa pins (5/3/6/7/8/34) left untouched
    .led = LED_GPIO, .led_gpio = 37,
    // 17/18 are the OLED I2C and 21 is QWIIC SCL + LoRa DIO3 — no GNSS here.
    .gps_rx = -1, .gps_tx = -1, .gps_pps = -1, .btn_gpio = -1,
    // GPIO1 senses the battery here, but the mono OLED layout has no gauge yet
    .bat_adc_gpio = -1, .pwr_btn_gpio = -1, .pwr_en_gpio = -1,
};

// --- fleet registry (see ESP32-BOARDS.md) ------------------------------------
// Key = eFuse base MAC. When a new unit arrives, probe it with esptool and add
// one row pointing at the profile for its model.
//
// NOTE: units of the same model do NOT share a MAC, so every physical board
// needs its own row — an unlisted unit falls back to GENERIC and comes up
// headless, which on a display board looks like "the firmware is broken".
static const struct { uint8_t mac[6]; const board_t *b; } FLEET[] = {
    { {0xe8,0x3d,0xc1,0xf7,0xa2,0x58}, &PROF_S3_DEVKIT   },  // Board 2: S3 devkit N16R8
    { {0xd0,0xcf,0x13,0x32,0x2f,0x48}, &PROF_TDISPLAY_S3 },  // Board 3: T-Display-S3
    { {0x1c,0xdb,0xd4,0xbd,0x1f,0x1c}, &PROF_T3S3        },  // Board 4: T3-S3 (LoRa) #1
    { {0xac,0x27,0x6e,0xcd,0x59,0x5c}, &PROF_T3S3        },  // Board 5: T3-S3 (LoRa) #2
    { {0x98,0xc3,0x77,0xa5,0x32,0x00}, &PROF_TDISPLAY_S3_TOUCH },  // Board 6: T-Display-S3 Touch
};

// Unknown unit: never drive display pins blind. Probing a WS2812 on GPIO48 is
// harmless on boards without one (statusled just logs a warning), and GPIO48 is
// the devkit convention, so that stays the generic guess.
static const board_t GENERIC = {
    .name = "generic", .panel = NULL, .layout = NULL,
    .led = LED_WS2812, .led_gpio = 48,
    .gps_rx = -1, .gps_tx = -1, .gps_pps = -1, .btn_gpio = -1,
    .bat_adc_gpio = -1, .pwr_btn_gpio = -1, .pwr_en_gpio = -1,
};

const board_t *board_get(void) {
    static const board_t *cached;
    if (cached) return cached;
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    cached = &GENERIC;
    for (unsigned i = 0; i < sizeof FLEET / sizeof FLEET[0]; i++)
        if (memcmp(mac, FLEET[i].mac, 6) == 0) { cached = FLEET[i].b; break; }
    ESP_LOGI("board", "%02x:%02x:%02x:%02x:%02x:%02x -> %s (display=%s led=%s touch=%s)",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], cached->name,
             cached->panel ? "yes" : "none",
             cached->led == LED_WS2812 ? "ws2812"
                                       : (cached->led == LED_GPIO ? "gpio" : "none"),
             cached->touch == TOUCH_CST816 ? "cst816" : "none");
    return cached;
}
