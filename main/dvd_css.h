/*
 * DVD CSS (Content Scramble System): drive authentication, disc and title keys, sector descrambling
 *
 * Adapted from libdvdcss (GPL-2.0-or-later), like the rest of the DVD video experiment on this branch.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/atapi_host.h"

#define DVD_KEY_SIZE 5

typedef struct {
    bool css;                       /* the disc uses CSS */
    bool ok;                        /* disc key decrypted: title keys can be read */
    uint8_t disc_key[DVD_KEY_SIZE];
    uint8_t disc_regions;           /* regions the disc may NOT be played in (bit n: region n + 1) */
    int rpc_type;                   /* drive: -1 unknown, 0 no region set, 1 set, 2 last change, 3 permanent */
    uint8_t drive_regions;          /* regions the drive may NOT play (same coding) */
    int user_changes;               /* drive: region changes left to the user (-1 unknown) */
    int vendor_resets;              /* drive: vendor resets left (-1 unknown) */
    bool refused;                   /* the drive refused a title key (sense 05/6F: region): title keys are cracked */
    bool no_asf;                    /* not authenticated after the disc key: scrambled sectors can't be read */
} dvd_css_t;

/** Copyright info of the disc; for CSS: authenticate with the drive and get the disc key */
esp_err_t dvd_css_open(atapi_host_device_handle_t dev, dvd_css_t *css);

/**
 * After a CSS failure (no disc key, a title key neither given nor cracked, a refused read): why, for the user
 * ("A CSS title key couldn't be recovered (the drive has no DVD region set)"). False if the disc isn't CSS
 */
bool dvd_css_problem(const dvd_css_t *css, char *buf, size_t size);

/** The last command failed with a CSS / region sense (05/6F/xx: no authentication, key not established, ...) */
bool dvd_css_sense(atapi_host_device_handle_t dev);

/**
 * Title key of the VOB set starting at sector @p lba (authenticates again: each key needs a new session).
 * All zeros: the sectors there aren't scrambled. ESP_ERR_NOT_ALLOWED: the drive refused it (region: no region
 * set, or another one). The refusal resets the authentication: the drive is authenticated again (scrambled
 * sectors can then be read) and css->refused is set: no more requests, dvd_css_crack_key() instead.
 */
esp_err_t dvd_css_title_key(atapi_host_device_handle_t dev, dvd_css_t *css, uint32_t lba,
                            uint8_t key[DVD_KEY_SIZE]);

/**
 * Title key cracked from the scrambled sectors of the VOB set at @p lba (as libdvdcss when the drive refuses the
 * key: a repeating pattern before the scrambled part of a sector is taken as plain text), reading up to
 * @p max_sectors. ESP_OK: key found, or all zeros (no scrambled sector in the first 2000)
 */
esp_err_t dvd_css_crack_key(atapi_host_device_handle_t dev, dvd_css_t *css, uint32_t lba, uint32_t max_sectors,
                            uint8_t key[DVD_KEY_SIZE]);

/** Authenticate again (after a refused title key or read): the drive then reads the scrambled sectors */
esp_err_t dvd_css_reauth(atapi_host_device_handle_t dev, dvd_css_t *css);

/** Descramble a 2048-byte sector in place if its PES scrambling flag is set */
void dvd_css_descramble(const uint8_t key[DVD_KEY_SIZE], uint8_t *sector);
