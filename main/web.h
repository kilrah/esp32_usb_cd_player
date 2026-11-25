/*
 * Web UI: player controls and settings in the browser (http://cdplayer.local/)
 *
 *   GET  /                 the page (main/web/index.html, embedded)
 *   GET  /api/status       player, network, firmware state (JSON)
 *   GET  /api/tracks       track list of the loaded disc (JSON)
 *   GET  /api/cover        cover art of the loaded disc (cached JPEG, 404 if none)
 *   POST /api/cmd?c=..&v=  player command, returns /api/status
 *   POST /api/wifi         form body ssid=..&pass=.. (URL-encoded)
 *   GET  /api/wifi/scan    nearby networks (JSON, takes ~2 s)
 * Unknown URLs redirect to / (captive portal on the setup AP).
 *   POST /api/reboot
 *   POST /api/admin        form body pass=.. : set the admin password (empty = none)
 *   POST /api/display      form body mode=never|idle|always&on=1..16&dim=0..16&dim_delay=s&off_delay=s
 * Firmware upload, Wi-Fi, reboot, admin, and the setup_ap / meta_forget / meta_forget_all commands need the
 * admin password if one is set (auth.c).
 * Firmware upload uses POST /ota (ota.c).
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_http_server.h"

/** Number of URI handlers web_register() adds */
#if CONFIG_IDF_TARGET_ESP32P4
#define WEB_URI_HANDLERS 17 /* + /api/video, /api/dvd (DVD video experiment) */
#else
#define WEB_URI_HANDLERS 15
#endif

esp_err_t web_register(httpd_handle_t server);
