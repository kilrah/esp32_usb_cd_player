/*
 * File system of data discs (ISO 9660 / UDF): mount/unmount with the disc, web endpoints to browse and read it.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "usb/atapi_fs.h"
#include "disc_fs.h"

static const char *TAG = "disc_fs";

#define VFS_MAX_FILES 4
#define LOG_ENTRIES   40

static SemaphoreHandle_t s_lock;
static atapi_fs_handle_t s_fs;
static atapi_host_device_handle_t s_dev;
static uint32_t s_generation;

static bool lock_wait(TickType_t wait)
{
    if (!s_lock) {
        static StaticSemaphore_t buf;
        s_lock = xSemaphoreCreateMutexStatic(&buf); /* first call is from the main task, before any request */
    }
    return xSemaphoreTake(s_lock, wait) == pdTRUE;
}

static void lock(void)
{
    lock_wait(portMAX_DELAY);
}

/** Web requests: the video reader holds the file system for as long as it plays: don't block the server */
static bool lock_web(httpd_req_t *req)
{
    if (lock_wait(pdMS_TO_TICKS(2000))) {
        return true;
    }
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "File system busy (video playing)\n");
    return false;
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

void disc_fs_mount(atapi_host_device_handle_t dev)
{
    disc_fs_unmount();
    int64_t t0 = esp_timer_get_time();
    atapi_fs_handle_t fs;
    esp_err_t err = atapi_fs_mount(dev, NULL, &fs);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "No file system mounted: %s", esp_err_to_name(err));
        }
        return;
    }
    err = atapi_fs_vfs_register(fs, DISC_FS_BASE, VFS_MAX_FILES);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "VFS registration failed: %s", esp_err_to_name(err));
    }

    /* Log the root directory */
    atapi_fs_dir_t *d;
    if (atapi_fs_opendir(fs, "/", &d) == ESP_OK) {
        atapi_fs_stat_t *st = malloc(sizeof(*st));
        int n = 0;
        while (st && atapi_fs_readdir(d, st) == ESP_OK) {
            if (n++ < LOG_ENTRIES) {
                ESP_LOGI(TAG, "  %s%s  %"PRIu64, st->name, st->is_dir ? "/" : "", st->size);
            }
        }
        if (n > LOG_ENTRIES) {
            ESP_LOGI(TAG, "  ... %d entries", n);
        }
        free(st);
        atapi_fs_closedir(d);
    }
    ESP_LOGI(TAG, "Mounted at " DISC_FS_BASE " in %"PRId64" ms", (esp_timer_get_time() - t0) / 1000);
    lock();
    s_fs = fs;
    s_dev = dev;
    s_generation++;
    unlock();
}

void disc_fs_unmount(void)
{
    lock();
    if (s_fs) {
        esp_err_t err = atapi_fs_unmount(s_fs);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Unmount failed: %s", esp_err_to_name(err)); /* leaks rather than freeing in-use memory */
        }
        s_fs = NULL;
    }
    unlock();
}

atapi_host_device_handle_t disc_fs_device(void)
{
    return s_dev;
}

uint32_t disc_fs_generation(void)
{
    return s_generation;
}

bool disc_fs_mounted(void)
{
    return s_fs != NULL;
}

atapi_fs_handle_t disc_fs_get(void)
{
    lock();
    if (!s_fs) {
        unlock();
    }
    return s_fs;
}

atapi_fs_handle_t disc_fs_get_timeout(uint32_t ms)
{
    if (!lock_wait(pdMS_TO_TICKS(ms))) {
        return NULL;
    }
    if (!s_fs) {
        unlock();
    }
    return s_fs;
}

void disc_fs_put(void)
{
    unlock();
}

/* ------------------------------------------------------------------------ */
/* Web                                                                      */
/* ------------------------------------------------------------------------ */

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *o++ = *s == '+' ? ' ' : *s;
        }
    }
    *o = '\0';
}

/** Query parameter @p key, URL-decoded; @p def if missing */
static void query_param(httpd_req_t *req, const char *key, char *out, size_t cap, const char *def)
{
    char *q = NULL;
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    strlcpy(out, def, cap);
    if (qlen > 1 && (q = malloc(qlen)) && httpd_req_get_url_query_str(req, q, qlen) == ESP_OK &&
            httpd_query_key_value(q, key, out, cap) == ESP_OK) {
        url_decode(out);
    }
    free(q);
}

static void json_str(char *out, size_t cap, const char *s)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *s && o + 8 < cap; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = c;
        } else if (c < 0x20) {
            o += snprintf(out + o, cap - o, "\\u%04x", c);
        } else {
            out[o++] = c;
        }
    }
    out[o++] = '"';
    out[o] = '\0';
}

static esp_err_t send_err(httpd_req_t *req, esp_err_t err)
{
    char msg[64];
    snprintf(msg, sizeof(msg), "%s", esp_err_to_name(err));
    return httpd_resp_send_err(req, err == ESP_ERR_NOT_FOUND ? HTTPD_404_NOT_FOUND : HTTPD_500_INTERNAL_SERVER_ERROR,
                               msg);
}

esp_err_t disc_fs_ls_handler(httpd_req_t *req)
{
    char path[256], vfs[4];
    query_param(req, "path", path, sizeof(path), "/");
    query_param(req, "vfs", vfs, sizeof(vfs), "0");
    char *line = malloc(1200);
    if (!line) {
        return send_err(req, ESP_ERR_NO_MEM);
    }
    if (!lock_web(req)) {
        free(line);
        return ESP_OK;
    }
    if (!s_fs) {
        unlock();
        free(line);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No file system mounted");
    }
    httpd_resp_set_type(req, "application/json");
    atapi_fs_info_t info;
    atapi_fs_get_info(s_fs, &info);
    static const char *const types[] = {"auto", "iso9660", "joliet", "rockridge", "udf"};
    char label[300];
    json_str(label, sizeof(label), info.volume_label);
    snprintf(line, 1200, "{\"fs\":\"%s\",\"label\":%s,\"session\":%"PRIu32",\"entries\":[",
             types[info.type], label, info.session_lba);

    esp_err_t err = ESP_OK;
    int n = 0;
    int64_t t0 = esp_timer_get_time();
    if (vfs[0] == '1') {
        char full[280];
        snprintf(full, sizeof(full), DISC_FS_BASE "%s", path);
        DIR *dir = opendir(full);
        if (!dir) {
            err = ESP_ERR_NOT_FOUND;
        } else {
            httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
            struct dirent *de;
            while ((de = readdir(dir))) {
                char fp[544], name[400];
                snprintf(fp, sizeof(fp), "%s/%s", full, de->d_name);
                struct stat st = {0};
                int r = stat(fp, &st);
                json_str(name, sizeof(name), de->d_name);
                snprintf(line, 1200, "%s{\"name\":%s,\"dir\":%s,\"size\":%ld,\"mtime\":%lld%s}", n++ ? "," : "",
                         name, de->d_type == DT_DIR ? "true" : "false", (long)st.st_size, (long long)st.st_mtime,
                         r ? ",\"stat_failed\":true" : "");
                httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
            }
            closedir(dir);
        }
    } else {
        atapi_fs_dir_t *d;
        err = atapi_fs_opendir(s_fs, path, &d);
        if (err == ESP_OK) {
            httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
            atapi_fs_stat_t *st = malloc(sizeof(*st));
            while (st && atapi_fs_readdir(d, st) == ESP_OK) {
                char name[600];
                json_str(name, sizeof(name), st->name);
                snprintf(line, 1200, "%s{\"name\":%s,\"dir\":%s,\"size\":%"PRIu64",\"mtime\":%lld}", n++ ? "," : "",
                         name, st->is_dir ? "true" : "false", st->size, (long long)st->mtime);
                httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
            }
            free(st);
            atapi_fs_closedir(d);
        }
    }
    unlock();
    if (err != ESP_OK) {
        free(line);
        return send_err(req, err);
    }
    snprintf(line, 1200, "],\"ms\":%lld}\n", (long long)(esp_timer_get_time() - t0) / 1000);
    httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    free(line);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/** Read the whole file with the direct API in @p bs blocks and report the speed */
static esp_err_t read_speed(httpd_req_t *req, const char *path, size_t bs, uint64_t max)
{
    atapi_fs_file_t *f;
    esp_err_t err = atapi_fs_open(s_fs, path, &f);
    if (err != ESP_OK) {
        return send_err(req, err);
    }
    uint8_t *buf = heap_caps_malloc(bs, MALLOC_CAP_SPIRAM);
    if (!buf) {
        atapi_fs_close(f);
        return send_err(req, ESP_ERR_NO_MEM);
    }
    uint32_t lba = 0;
    uint64_t run = 0;
    atapi_fs_map(f, 0, &lba, &run);
    uint64_t total = 0;
    uint32_t sum = 0;
    int64_t t0 = esp_timer_get_time();
    size_t n;
    while (total < max && (err = atapi_fs_read(f, buf, MIN((uint64_t)bs, max - total), &n)) == ESP_OK && n) {
        for (size_t i = 0; i < n; i += 4) {
            sum = sum * 31 + buf[i]; /* touch the data, cheap check value */
        }
        total += n;
    }
    int64_t us = esp_timer_get_time() - t0;
    uint64_t size = atapi_fs_size(f);
    atapi_fs_close(f);
    free(buf);
    char out[256];
    snprintf(out, sizeof(out), "{\"size\":%"PRIu64",\"read\":%"PRIu64",\"err\":\"%s\",\"ms\":%lld,\"kBps\":%lld,"
             "\"lba\":%"PRIu32",\"contiguous\":%"PRIu64",\"check\":%"PRIu32"}\n", size, total, esp_err_to_name(err),
             (long long)(us / 1000), us ? (long long)(total * 1000000 / 1024 / us) : 0LL, lba, run, sum);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

esp_err_t disc_fs_get_handler(httpd_req_t *req)
{
    char path[256], discard[4], bs_s[12], max_s[24];
    query_param(req, "path", path, sizeof(path), "");
    query_param(req, "discard", discard, sizeof(discard), "0");
    query_param(req, "bs", bs_s, sizeof(bs_s), "65536");
    query_param(req, "max", max_s, sizeof(max_s), "0");
    if (!lock_web(req)) {
        return ESP_OK;
    }
    if (!s_fs) {
        unlock();
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No file system mounted");
    }
    if (discard[0] == '1') {
        long bs = strtol(bs_s, NULL, 10);
        esp_err_t err = read_speed(req, path, bs < 512 ? 512 : bs > (1 << 20) ? (1 << 20) : bs,
                                   strtoull(max_s, NULL, 10) ?: UINT64_MAX);
        unlock();
        return err;
    }

    /* Through the VFS, like an application would */
    char full[280];
    snprintf(full, sizeof(full), DISC_FS_BASE "%s", path);
    FILE *f = fopen(full, "rb");
    if (!f) {
        unlock();
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    }
    const size_t bs = 16384;
    char *buf = heap_caps_malloc(bs, MALLOC_CAP_SPIRAM);
    esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    httpd_resp_set_type(req, "application/octet-stream");
    size_t n;
    while (err == ESP_OK && (n = fread(buf, 1, bs, f)) > 0) {
        err = httpd_resp_send_chunk(req, buf, n);
    }
    bool failed = ferror(f);
    fclose(f);
    free(buf);
    unlock();
    if (failed) {
        ESP_LOGW(TAG, "Read error in %s", path);
        return ESP_FAIL; /* closes the connection: the download is incomplete */
    }
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}
