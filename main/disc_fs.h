/*
 * File system of data discs (ISO 9660 / UDF), mounted at DISC_FS_BASE through the VFS
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "usb/atapi_host.h"
#include "usb/atapi_fs.h"

#define DISC_FS_BASE "/cd"

/** Mount the disc's file system, if it has one (main task, after the TOC was read) */
void disc_fs_mount(atapi_host_device_handle_t dev);

/** Unmount (disc removed / changed). Waits for a web request using it to finish. */
void disc_fs_unmount(void);

/** The mounted file system, NULL if none. Unless NULL, keeps it mounted until disc_fs_put() */
atapi_fs_handle_t disc_fs_get(void);
void disc_fs_put(void);

/** As disc_fs_get(), but gives up after @p ms (NULL): the video reader holds it while it plays */
atapi_fs_handle_t disc_fs_get_timeout(uint32_t ms);

/** The drive of the mounted file system (valid while disc_fs_get() holds it) */
atapi_host_device_handle_t disc_fs_device(void);

/** Incremented at every mount: tells whether data read from the disc is still current */
uint32_t disc_fs_generation(void);

/** A file system is mounted */
bool disc_fs_mounted(void);

/** GET /api/cd/ls?path=/DIR[&vfs=1]: directory listing as JSON (vfs=1: through opendir/stat instead of the API) */
esp_err_t disc_fs_ls_handler(httpd_req_t *req);

/** GET /api/cd/get?path=/FILE[&discard=1&bs=65536]: download a file (VFS), or read it and report the speed */
esp_err_t disc_fs_get_handler(httpd_req_t *req);
