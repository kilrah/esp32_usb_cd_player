/*
 * DVD video test (ESP32-P4). Experiment (dvd branch): links libmpeg2, which is GPL.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

esp_err_t video_start(const char *path, bool fast);
void video_stop(void);
esp_err_t video_handler(httpd_req_t *req);
