/*
 * DVD CSS (Content Scramble System)
 *
 * Adapted from libdvdcss's css.c and ioctl.c (Copyright (C) 1999-2008 VideoLAN; Stéphane Borel, Samuel Hocevar,
 * Håkan Hjort and others; GPL-2.0-or-later): the authentication with the drive (CryptKey), key decryption with the
 * public player keys (DecryptKey) and descrambling (dvdcss_unscramble). The tables are libdvdcss's csstables.h,
 * unchanged (dvd_csstables.h). The drive commands are sent as raw MMC CDBs through the ATAPI driver:
 *   REPORT KEY (A4), SEND KEY (A3): bytes 2-5 LBA (title key), 7 key class 0, 8-9 allocation length,
 *     10 = key format | AGID << 6. Formats: 00 AGID, 01 challenge, 02 KEY1, 03 KEY2 (send), 04 title key,
 *     05 authentication success flag, 08 region (RPC) state, 3F invalidate AGID.
 *   READ DVD STRUCTURE (AD): 7 format (01 copyright, 02 disc key), 8-9 allocation length, 10 = AGID << 6.
 * Replies have fixed sizes (8, 12, 16, 2052 bytes): the allocation length is exact, which USB-IDE bridges need.
 *
 * Sequence (as libdvdcss with a drive): copyright info -> bus key (AGID, host challenge, KEY1 -> variant, drive
 * challenge, KEY2, bus key) -> disc key block (2048 bytes, xor bus key) -> disc key = the block decrypted with one
 * of the player keys at one of its 408 positions (checked against the block's first key, the disc key encrypted
 * with itself). Then for each VOB set: new bus key -> title key at its first sector, xor bus key, decrypted with
 * the disc key. A successful authentication also lets the drive read the scrambled sectors (ASF = 1).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <sys/param.h>
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "dvd_css.h"
#include "dvd_csstables.h"

static const char *TAG = "dvd_css";

#define CMD_TIMEOUT_MS 5000

/* ------------------------------------------------------------------------ */
/* Drive commands                                                           */
/* ------------------------------------------------------------------------ */

static esp_err_t report_key(atapi_host_device_handle_t dev, uint8_t format, int agid, uint32_t lba, uint8_t *buf,
                            uint16_t len)
{
    uint8_t c[12] = {0xA4, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, len >> 8, len, format | (agid << 6), 0};
    if (buf) {
        memset(buf, 0, len);
    }
    return atapi_host_execute_cdb(dev, c, sizeof(c), buf, len, true, CMD_TIMEOUT_MS, NULL);
}

static esp_err_t send_key(atapi_host_device_handle_t dev, uint8_t format, int agid, uint8_t *buf, uint16_t len)
{
    uint8_t c[12] = {0xA3, 0, 0, 0, 0, 0, 0, 0, len >> 8, len, format | (agid << 6), 0};
    return atapi_host_execute_cdb(dev, c, sizeof(c), buf, len, false, CMD_TIMEOUT_MS, NULL);
}

static esp_err_t read_structure(atapi_host_device_handle_t dev, uint8_t format, int agid, uint8_t *buf,
                                uint16_t len)
{
    uint8_t c[12] = {0xAD, 0, 0, 0, 0, 0, 0, format, len >> 8, len, agid << 6, 0};
    memset(buf, 0, len);
    return atapi_host_execute_cdb(dev, c, sizeof(c), buf, len, true, CMD_TIMEOUT_MS, NULL);
}

static void invalidate_agid(atapi_host_device_handle_t dev, int agid)
{
    report_key(dev, 0x3F, agid, 0, NULL, 0);
}

/** Authentication success flag: 1 authenticated, 0 not, -1 error */
static int get_asf(atapi_host_device_handle_t dev)
{
    uint8_t b[8];
    return report_key(dev, 0x05, 0, 0, b, sizeof(b)) == ESP_OK ? (b[7] & 1) : -1;
}

/* ------------------------------------------------------------------------ */
/* Key algorithms (libdvdcss)                                               */
/* ------------------------------------------------------------------------ */

/** Key type 0: KEY1, 1: KEY2, 2: bus key; variant 0-31 */
static void crypt_key(int key_type, int variant, const uint8_t *challenge, uint8_t *key)
{
    static const uint8_t perm_challenge[3][10] = {
        {1, 3, 0, 7, 5, 2, 9, 6, 4, 8},
        {6, 1, 9, 3, 8, 5, 7, 4, 0, 2},
        {4, 0, 3, 5, 7, 2, 8, 6, 1, 9},
    };
    static const uint8_t perm_variant[2][32] = {
        {0x0a, 0x08, 0x0e, 0x0c, 0x0b, 0x09, 0x0f, 0x0d, 0x1a, 0x18, 0x1e, 0x1c, 0x1b, 0x19, 0x1f, 0x1d,
         0x02, 0x00, 0x06, 0x04, 0x03, 0x01, 0x07, 0x05, 0x12, 0x10, 0x16, 0x14, 0x13, 0x11, 0x17, 0x15},
        {0x12, 0x1a, 0x16, 0x1e, 0x02, 0x0a, 0x06, 0x0e, 0x10, 0x18, 0x14, 0x1c, 0x00, 0x08, 0x04, 0x0c,
         0x13, 0x1b, 0x17, 0x1f, 0x03, 0x0b, 0x07, 0x0f, 0x11, 0x19, 0x15, 0x1d, 0x01, 0x09, 0x05, 0x0d},
    };
    static const uint8_t variants[32] = {
        0xB7, 0x74, 0x85, 0xD0, 0xCC, 0xDB, 0xCA, 0x73, 0x03, 0xFE, 0x31, 0x03, 0x52, 0xE0, 0xB7, 0x42,
        0x63, 0x16, 0xF2, 0x2A, 0x79, 0x52, 0xFF, 0x1B, 0x7A, 0x11, 0xCA, 0x1A, 0x9B, 0x40, 0xAD, 0x01,
    };
    static const uint8_t secret[5] = {0x55, 0xD6, 0xC4, 0xC5, 0x28};

    uint8_t bits[30], scratch[10], tmp1[5], tmp2[5];
    for (int i = 9; i >= 0; --i) {
        scratch[i] = challenge[perm_challenge[key_type][i]];
    }
    uint8_t css_variant = key_type == 0 ? variant : perm_variant[key_type - 1][variant];

    /* the secret feeds the seeds of two LFSRs (degree 25 and 17), whose outputs are added with carry */
    for (int i = 5; --i >= 0;) {
        tmp1[i] = scratch[5 + i] ^ secret[i] ^ p_crypt_tab2[i];
    }
    uint32_t lfsr0 = (tmp1[0] << 17) | (tmp1[1] << 9) | ((tmp1[2] & ~7) << 1) | 8 | (tmp1[2] & 7);
    uint32_t lfsr1 = (tmp1[3] << 9) | 0x100 | tmp1[4];
    int index = sizeof(bits);
    uint8_t carry = 0;
    do {
        uint8_t val = 0;
        for (int bit = 0; bit < 8; ++bit) {
            uint8_t o0 = ((lfsr0 >> 24) ^ (lfsr0 >> 21) ^ (lfsr0 >> 20) ^ (lfsr0 >> 12)) & 1;
            lfsr0 = (lfsr0 << 1) | o0;
            uint8_t o1 = ((lfsr1 >> 16) ^ (lfsr1 >> 2)) & 1;
            lfsr1 = (lfsr1 << 1) | o1;
            uint8_t combined = !o1 + carry + !o0;
            carry = (combined >> 1) & 1;
            val |= (combined & 1) << bit;
        }
        bits[--index] = val;
    } while (index > 0);

    uint8_t cse = variants[css_variant] ^ p_crypt_tab2[css_variant];
    uint8_t term, idx;
    /* six rounds of 40 bits; the 3rd and 4th use table 0 */
    term = 0;
    for (int i = 5; --i >= 0; term = scratch[i]) {
        idx = bits[25 + i] ^ scratch[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        tmp1[i] = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
    }
    tmp1[4] ^= tmp1[0];
    term = 0;
    for (int i = 5; --i >= 0; term = tmp1[i]) {
        idx = bits[20 + i] ^ tmp1[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        tmp2[i] = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
    }
    tmp2[4] ^= tmp2[0];
    term = 0;
    for (int i = 5; --i >= 0; term = tmp2[i]) {
        idx = bits[15 + i] ^ tmp2[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        idx = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
        tmp1[i] = p_crypt_tab0[idx] ^ p_crypt_tab2[idx];
    }
    tmp1[4] ^= tmp1[0];
    term = 0;
    for (int i = 5; --i >= 0; term = tmp1[i]) {
        idx = bits[10 + i] ^ tmp1[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        idx = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
        tmp2[i] = p_crypt_tab0[idx] ^ p_crypt_tab2[idx];
    }
    tmp2[4] ^= tmp2[0];
    term = 0;
    for (int i = 5; --i >= 0; term = tmp2[i]) {
        idx = bits[5 + i] ^ tmp2[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        tmp1[i] = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
    }
    tmp1[4] ^= tmp1[0];
    term = 0;
    for (int i = 5; --i >= 0; term = tmp1[i]) {
        idx = bits[i] ^ tmp1[i];
        idx = p_crypt_tab1[idx] ^ ~p_crypt_tab2[idx] ^ cse;
        key[i] = p_crypt_tab2[idx] ^ p_crypt_tab3[idx] ^ term;
    }
}

/** Decrypt @p crypted with @p key: invert 0x00 for a disc key (with a player key), 0xff for a title key */
static void decrypt_key(uint8_t invert, const uint8_t *key, const uint8_t *crypted, uint8_t *result)
{
    unsigned lfsr1_lo = key[0] | 0x100, lfsr1_hi = key[1];
    unsigned lfsr0 = ((key[4] << 17) | (key[3] << 9) | (key[2] << 1)) + 8 - (key[2] & 7);
    lfsr0 = (p_css_tab4[lfsr0 & 0xff] << 24) | (p_css_tab4[(lfsr0 >> 8) & 0xff] << 16) |
            (p_css_tab4[(lfsr0 >> 16) & 0xff] << 8) | p_css_tab4[(lfsr0 >> 24) & 0xff];
    unsigned combined = 0;
    uint8_t k[5];
    for (int i = 0; i < DVD_KEY_SIZE; ++i) {
        uint8_t o1 = p_css_tab2[lfsr1_hi] ^ p_css_tab3[lfsr1_lo];
        lfsr1_hi = lfsr1_lo >> 1;
        lfsr1_lo = ((lfsr1_lo & 1) << 8) ^ o1;
        o1 = p_css_tab4[o1];
        uint8_t o0 = ((((((lfsr0 >> 8) ^ lfsr0) >> 1) ^ lfsr0) >> 3) ^ lfsr0) >> 7;
        lfsr0 = (lfsr0 >> 8) | (o0 << 24);
        combined += (o0 ^ invert) + o1;
        k[i] = combined & 0xff;
        combined >>= 8;
    }
    uint8_t r[5];
    r[4] = k[4] ^ p_css_tab1[crypted[4]] ^ crypted[3];
    r[3] = k[3] ^ p_css_tab1[crypted[3]] ^ crypted[2];
    r[2] = k[2] ^ p_css_tab1[crypted[2]] ^ crypted[1];
    r[1] = k[1] ^ p_css_tab1[crypted[1]] ^ crypted[0];
    r[0] = k[0] ^ p_css_tab1[crypted[0]] ^ r[4];
    r[4] = k[4] ^ p_css_tab1[r[4]] ^ r[3];
    r[3] = k[3] ^ p_css_tab1[r[3]] ^ r[2];
    r[2] = k[2] ^ p_css_tab1[r[2]] ^ r[1];
    r[1] = k[1] ^ p_css_tab1[r[1]] ^ r[0];
    r[0] = k[0] ^ p_css_tab1[r[0]];
    memcpy(result, r, sizeof(r));
}

/* Player keys found with Frank A. Stevenson's PlayerKey cracker (as in libdvdcss) */
static const uint8_t player_keys[][DVD_KEY_SIZE] = {
    {0x01, 0xaf, 0xe3, 0x12, 0x80}, {0x12, 0x11, 0xca, 0x04, 0x3b}, {0x14, 0x0c, 0x9e, 0xd0, 0x09},
    {0x14, 0x71, 0x35, 0xba, 0xe2}, {0x1a, 0xa4, 0x33, 0x21, 0xa6}, {0x26, 0xec, 0xc4, 0xa7, 0x4e},
    {0x2c, 0xb2, 0xc1, 0x09, 0xee}, {0x2f, 0x25, 0x9e, 0x96, 0xdd}, {0x33, 0x2f, 0x49, 0x6c, 0xe0},
    {0x35, 0x5b, 0xc1, 0x31, 0x0f}, {0x36, 0x67, 0xb2, 0xe3, 0x85}, {0x39, 0x3d, 0xf1, 0xf1, 0xbd},
    {0x3b, 0x31, 0x34, 0x0d, 0x91}, {0x45, 0xed, 0x28, 0xeb, 0xd3}, {0x48, 0xb7, 0x6c, 0xce, 0x69},
    {0x4b, 0x65, 0x0d, 0xc1, 0xee}, {0x4c, 0xbb, 0xf5, 0x5b, 0x23}, {0x51, 0x67, 0x67, 0xc5, 0xe0},
    {0x53, 0x94, 0xe1, 0x75, 0xbf}, {0x57, 0x2c, 0x8b, 0x31, 0xae}, {0x63, 0xdb, 0x4c, 0x5b, 0x4a},
    {0x7b, 0x1e, 0x5e, 0x2b, 0x57}, {0x85, 0xf3, 0x85, 0xa0, 0xe0}, {0xab, 0x1e, 0xe7, 0x7b, 0x72},
    {0xab, 0x36, 0xe3, 0xeb, 0x76}, {0xb1, 0xb8, 0xf9, 0x38, 0x03}, {0xb8, 0x5d, 0xd8, 0x53, 0xbd},
    {0xbf, 0x92, 0xc3, 0xb0, 0xe2}, {0xcf, 0x1a, 0xb2, 0xf8, 0x0a}, {0xec, 0xa0, 0xcf, 0xb3, 0xff},
    {0xfc, 0x95, 0xa9, 0x87, 0x35},
};

/** The disc key from the 2048-byte disc key block: every player key at every position, checked against the
 *  block's first entry (the disc key encrypted with itself) */
static bool decrypt_disc_key(const uint8_t *block, uint8_t *disc_key)
{
    uint8_t verify[DVD_KEY_SIZE];
    for (size_t n = 0; n < sizeof(player_keys) / sizeof(player_keys[0]); n++) {
        for (int i = 1; i < 409; i++) {
            decrypt_key(0, player_keys[n], block + 5 * i, disc_key);
            decrypt_key(0, disc_key, block, verify);
            if (memcmp(disc_key, verify, DVD_KEY_SIZE) == 0) {
                ESP_LOGI(TAG, "Disc key from player key %u at position %d", (unsigned)n, i);
                return true;
            }
        }
    }
    memset(disc_key, 0, DVD_KEY_SIZE);
    return false;
}

/* ------------------------------------------------------------------------ */
/* Authentication                                                           */
/* ------------------------------------------------------------------------ */

/** Mutual authentication with the drive: a new session key (bus key) on AGID *agid */
static esp_err_t bus_key(atapi_host_device_handle_t dev, int *agid, uint8_t bus[DVD_KEY_SIZE])
{
    uint8_t b[16];
    esp_err_t err = report_key(dev, 0x00, 0, 0, b, 8);
    /* hung authentication processes in the drive: invalidate the AGIDs in turn and retry */
    for (int i = 0; err != ESP_OK && i < 4; i++) {
        invalidate_agid(dev, i);
        err = report_key(dev, 0x00, 0, 0, b, 8);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No authentication grant ID: %s", esp_err_to_name(err));
        return err;
    }
    *agid = b[7] >> 6;

    /* host challenge (any value), sent reversed */
    uint8_t challenge[10], key1[5], key2[5], check[5];
    for (int i = 0; i < 10; i++) {
        challenge[i] = i;
    }
    memset(b, 0, sizeof(b));
    b[1] = 0x0E;
    for (int i = 0; i < 10; i++) {
        b[4 + 9 - i] = challenge[i];
    }
    if ((err = send_key(dev, 0x01, *agid, b, 16)) != ESP_OK) {
        goto fail;
    }
    if ((err = report_key(dev, 0x02, *agid, 0, b, 12)) != ESP_OK) { /* KEY1 */
        goto fail;
    }
    for (int i = 0; i < DVD_KEY_SIZE; i++) {
        key1[i] = b[4 + 4 - i];
    }
    int variant = -1;
    for (int v = 0; v < 32 && variant < 0; v++) {
        crypt_key(0, v, challenge, check);
        if (memcmp(check, key1, DVD_KEY_SIZE) == 0) {
            variant = v;
        }
    }
    if (variant < 0) {
        ESP_LOGW(TAG, "Drive would not authenticate (KEY1 matches no variant)");
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }
    if ((err = report_key(dev, 0x01, *agid, 0, b, 16)) != ESP_OK) { /* drive challenge */
        goto fail;
    }
    for (int i = 0; i < 10; i++) {
        challenge[i] = b[4 + 9 - i];
    }
    crypt_key(1, variant, challenge, key2);
    memset(b, 0, sizeof(b));
    b[1] = 0x0A;
    for (int i = 0; i < DVD_KEY_SIZE; i++) {
        b[4 + 4 - i] = key2[i];
    }
    if ((err = send_key(dev, 0x03, *agid, b, 12)) != ESP_OK) {
        goto fail;
    }
    memcpy(challenge, key1, DVD_KEY_SIZE);
    memcpy(challenge + DVD_KEY_SIZE, key2, DVD_KEY_SIZE);
    crypt_key(2, variant, challenge, bus);
    return ESP_OK;

fail:
    ESP_LOGW(TAG, "Authentication failed: %s", esp_err_to_name(err));
    invalidate_agid(dev, *agid);
    return err;
}

static esp_err_t disc_key_auth(atapi_host_device_handle_t dev, dvd_css_t *css, bool decrypt);

esp_err_t dvd_css_open(atapi_host_device_handle_t dev, dvd_css_t *css)
{
    memset(css, 0, sizeof(*css));
    css->rpc_type = -1;
    css->user_changes = -1;
    css->vendor_resets = -1;
    uint8_t b[8];
    esp_err_t err = read_structure(dev, 0x01, 0, b, sizeof(b));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Copyright info: %s", esp_err_to_name(err));
        return err;
    }
    css->css = b[4] == 1;
    css->disc_regions = b[5];
    if (!css->css) {
        return ESP_OK;
    }
    if (report_key(dev, 0x08, 0, 0, b, sizeof(b)) == ESP_OK) {
        /* RPC state: type (bits 7-6), vendor resets left (5-3), user changes left (2-0); region mask */
        css->rpc_type = b[4] >> 6;
        css->vendor_resets = (b[4] >> 3) & 7;
        css->user_changes = b[4] & 7;
        css->drive_regions = b[5];
    }
    ESP_LOGI(TAG, "CSS disc, not for regions mask %02x; drive region state %d, not for %02x, %d user changes and "
             "%d vendor resets left", css->disc_regions, css->rpc_type, css->drive_regions, css->user_changes,
             css->vendor_resets);
    return disc_key_auth(dev, css, true);
}

/**
 * Authentication with the disc key: afterwards the drive reads the scrambled sectors (ASF = 1), whatever its
 * region. @p decrypt: also decrypt the disc key (css->ok)
 */
static esp_err_t disc_key_auth(atapi_host_device_handle_t dev, dvd_css_t *css, bool decrypt)
{
    int agid;
    uint8_t bus[DVD_KEY_SIZE];
    ESP_RETURN_ON_ERROR(bus_key(dev, &agid, bus), TAG, "bus key");
    uint8_t *block = heap_caps_malloc(2048 + 4, MALLOC_CAP_SPIRAM);
    if (!block) {
        invalidate_agid(dev, agid);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = read_structure(dev, 0x02, agid, block, 2048 + 4);
    if (err == ESP_OK && get_asf(dev) != 1) {
        ESP_LOGW(TAG, "Authentication success flag not set after the disc key (region mismatch?)");
        invalidate_agid(dev, agid);
        css->no_asf = true;
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK && decrypt) {
        uint8_t *k = block + 4;
        for (int i = 0; i < 2048; i++) {
            k[i] ^= bus[4 - (i % DVD_KEY_SIZE)];
        }
        css->ok = decrypt_disc_key(k, css->disc_key);
        if (!css->ok) {
            ESP_LOGW(TAG, "No player key decrypts the disc key");
            err = ESP_ERR_NOT_FOUND;
        }
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "Disc key: %s", esp_err_to_name(err));
    }
    heap_caps_free(block);
    return err;
}

esp_err_t dvd_css_reauth(atapi_host_device_handle_t dev, dvd_css_t *css)
{
    /* as libdvdcss after a refused title key: read an unscrambled sector, then the disc key again */
    uint8_t *sec = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    if (!sec) {
        return ESP_ERR_NO_MEM;
    }
    atapi_host_read_data(dev, 0, 1, sec);
    heap_caps_free(sec);
    esp_err_t err = disc_key_auth(dev, css, false);
    ESP_LOGI(TAG, "Drive authenticated again for the scrambled sectors: %s (ASF %d)", esp_err_to_name(err),
             get_asf(dev));
    return err;
}

esp_err_t dvd_css_title_key(atapi_host_device_handle_t dev, dvd_css_t *css, uint32_t lba,
                            uint8_t key[DVD_KEY_SIZE])
{
    memset(key, 0, DVD_KEY_SIZE);
    if (!css->ok) {
        return ESP_ERR_INVALID_STATE;
    }
    if (css->refused) {
        return ESP_ERR_NOT_ALLOWED; /* every request would reset the authentication: crack them instead */
    }
    int agid;
    uint8_t bus[DVD_KEY_SIZE], b[12];
    ESP_RETURN_ON_ERROR(bus_key(dev, &agid, bus), TAG, "bus key");
    esp_err_t err = report_key(dev, 0x04, agid, lba, b, sizeof(b));
    if (err != ESP_OK) {
        atapi_sense_t sense = {0};
        bool region = dvd_css_sense(dev);
        atapi_host_get_last_sense(dev, &sense);
        int asf = get_asf(dev);
        ESP_LOGW(TAG, "Title key at %"PRIu32": %s, sense %X/%02X/%02X (ASF %d%s)", lba, esp_err_to_name(err),
                 sense.key, sense.asc, sense.ascq, asf, region ? ", refused: region, title keys will be cracked" : "");
        invalidate_agid(dev, agid);
        if (region) {
            css->refused = true;
            dvd_css_reauth(dev, css); /* the refusal reset the ASF: scrambled sectors can't be read until then */
        }
        return region ? ESP_ERR_NOT_ALLOWED : err;
    }
    for (int i = 0; i < DVD_KEY_SIZE; i++) {
        key[i] = b[5 + i] ^ bus[4 - (i % DVD_KEY_SIZE)];
    }
    if (key[0] | key[1] | key[2] | key[3] | key[4]) {
        decrypt_key(0xff, css->disc_key, key, key);
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------------ */
/* Title key cracking (libdvdcss: RecoverTitleKey by Frank A. Stevenson,    */
/* AttackPattern from DeCSSPlus, CrackTitleKey)                              */
/* ------------------------------------------------------------------------ */

/** Key from 10 bytes of cipher text and the guessed plain text; -1: none */
static int recover_title_key(int start, const uint8_t *crypted, const uint8_t *decrypted, const uint8_t *seed,
                             uint8_t *key)
{
    uint8_t buffer[10];
    unsigned t1, t2, t3, t4, t5, t6, candidate, i, j;
    int res = -1;
    for (i = 0; i < 10; i++) {
        buffer[i] = p_css_tab1[crypted[i]] ^ decrypted[i];
    }
    for (unsigned try = start; try < 0x10000; try++) {
        t1 = try >> 8 | 0x100;
        t2 = try & 0xff;
        t3 = 0;
        t5 = 0;
        /* iterate the cipher 4 times to reconstruct LFSR2 */
        for (i = 0; i < 4; i++) {
            t4 = p_css_tab2[t2] ^ p_css_tab3[t1];
            t2 = t1 >> 1;
            t1 = ((t1 & 1) << 8) ^ t4;
            t4 = p_css_tab5[t4];
            t6 = buffer[i];
            if (t5) {
                t6 = (t6 + 0xff) & 0x0ff;
            }
            if (t6 < t4) {
                t6 += 0x100;
            }
            t6 -= t4;
            t5 += t6 + t4;
            t6 = p_css_tab4[t6];
            t3 = (t3 << 8) | t6;
            t5 >>= 8;
        }
        candidate = t3;
        /* 6 more times to validate the candidate */
        for (; i < 10; i++) {
            t4 = p_css_tab2[t2] ^ p_css_tab3[t1];
            t2 = t1 >> 1;
            t1 = ((t1 & 1) << 8) ^ t4;
            t4 = p_css_tab5[t4];
            t6 = (((((((t3 >> 3) ^ t3) >> 1) ^ t3) >> 8) ^ t3) >> 5) & 0xff;
            t3 = (t3 << 8) | t6;
            t6 = p_css_tab4[t6];
            t5 += t6 + t4;
            if ((t5 & 0xff) != buffer[i]) {
                break;
            }
            t5 >>= 8;
        }
        if (i == 10) {
            /* 4 steps back on t3 to the initial state */
            t3 = candidate;
            for (i = 0; i < 4; i++) {
                t1 = t3 & 0xff;
                t3 = t3 >> 8;
                for (j = 0; j < 256; j++) {
                    t3 = (t3 & 0x1ffff) | (j << 17);
                    t6 = (((((((t3 >> 3) ^ t3) >> 1) ^ t3) >> 8) ^ t3) >> 5) & 0xff;
                    if (t6 == t1) {
                        break;
                    }
                }
            }
            t4 = (t3 >> 1) - 4;
            for (t5 = 0; t5 < 8; t5++) {
                if (((t4 + t5) * 2 + 8 - ((t4 + t5) & 7)) == t3) {
                    key[0] = try >> 8;
                    key[1] = try & 0xFF;
                    key[2] = (t4 + t5) & 0xFF;
                    key[3] = ((t4 + t5) >> 8) & 0xFF;
                    key[4] = ((t4 + t5) >> 16) & 0xFF;
                    res = try + 1;
                }
            }
        }
    }
    if (res >= 0) {
        for (i = 0; i < DVD_KEY_SIZE; i++) {
            key[i] ^= seed[i];
        }
    }
    return res;
}

/**
 * A repeating pattern just before the scrambled part (0x80) is guessed to go on into it: plain text for
 * recover_title_key(). 1: key found
 */
static int attack_pattern(const uint8_t *sec, uint8_t *key)
{
    unsigned best_plen = 0, best_p = 0;
    for (unsigned i = 2; i < 0x30; i++) {
        for (unsigned j = i + 1; j < 0x80 && sec[0x7F - (j % i)] == sec[0x7F - j]; j++) {
            if (j > best_plen) {
                best_plen = j;
                best_p = i;
            }
        }
    }
    if (best_plen > 3 && best_plen / best_p >= 2) {
        memset(key, 0, DVD_KEY_SIZE);
        return recover_title_key(0, &sec[0x80], &sec[0x80 - (best_plen / best_p) * best_p], &sec[0x54], key) >= 0;
    }
    return 0;
}

#define CRACK_CHUNK 16 /* sectors per read */

esp_err_t dvd_css_crack_key(atapi_host_device_handle_t dev, dvd_css_t *css, uint32_t lba, uint32_t max_sectors,
                            uint8_t key[DVD_KEY_SIZE])
{
    memset(key, 0, DVD_KEY_SIZE);
    uint8_t *buf = heap_caps_malloc(CRACK_CHUNK * 2048, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    int64_t t0 = esp_timer_get_time();
    uint32_t reads = 0, encrypted = 0;
    bool found = false, end = false, reauth = false;
    esp_err_t err = ESP_OK;
    while (!found && !end && reads < max_sectors) {
        uint32_t n = MIN((uint32_t)CRACK_CHUNK, max_sectors - reads);
        err = atapi_host_read_data(dev, lba + reads, n, buf);
        if (err != ESP_OK) {
            if (!reauth && dvd_css_sense(dev)) {
                reauth = true; /* not authenticated (anymore): once */
                dvd_css_reauth(dev, css);
                continue;
            }
            ESP_LOGW(TAG, "Crack: read at %"PRIu32": %s", lba + reads, esp_err_to_name(err));
            break;
        }
        for (uint32_t i = 0; i < n && !found; i++) {
            const uint8_t *s = buf + i * 2048;
            if (s[0] || s[1] || s[2] != 1) {
                end = true; /* not an MPEG pack: end of the VOB set */
                break;
            }
            reads++;
            /* scrambling control: not in a system header, padding or private stream 2 */
            if ((s[0x14] & 0x30) && s[0x11] != 0xBB && s[0x11] != 0xBE && s[0x11] != 0xBF) {
                encrypted++;
                uint8_t k[DVD_KEY_SIZE];
                if (attack_pattern(s, k)) {
                    memcpy(key, k, DVD_KEY_SIZE);
                    found = true;
                }
            }
        }
        if (reads >= 2000 && encrypted == 0) {
            break; /* as libdvdcss: no scrambled sector in the first 2000 */
        }
    }
    heap_caps_free(buf);
    ESP_LOGI(TAG, "Title key at %"PRIu32" cracked: %s (%"PRIu32" scrambled of %"PRIu32" sectors read, %lld ms)",
             lba, found ? "yes" : encrypted ? "no" : "not scrambled", encrypted, reads,
             (esp_timer_get_time() - t0) / 1000);
    if (found || (encrypted == 0 && reads > 0)) {
        return ESP_OK;
    }
    return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
}

bool dvd_css_sense(atapi_host_device_handle_t dev)
{
    atapi_sense_t sense;
    return atapi_host_get_last_sense(dev, &sense) == ESP_OK && sense.key == 0x05 && sense.asc == 0x6F;
}

/** Regions (1-8) whose bit is clear in @p mask, as "1" or "2, 4": the regions it does NOT exclude */
static int region_list(uint8_t mask, char *buf, size_t size)
{
    int n = 0;
    size_t o = 0;
    buf[0] = '\0';
    for (int r = 0; r < 8; r++) {
        if (!(mask & (1u << r))) {
            o += snprintf(buf + o, o < size ? size - o : 0, "%s%d", n ? ", " : "", r + 1);
            n++;
        }
    }
    return n;
}

bool dvd_css_problem(const dvd_css_t *css, char *buf, size_t size)
{
    if (!css->css) {
        return false;
    }
    char disc[24], drive[24], why[96];
    int n_disc = region_list(css->disc_regions, disc, sizeof(disc));
    int n_drive = region_list(css->drive_regions, drive, sizeof(drive));
    if (css->rpc_type == 0 || (css->rpc_type > 0 && n_drive == 0)) {
        snprintf(why, sizeof(why), "the drive has no DVD region set");
    } else if (css->rpc_type > 0 && !(~css->disc_regions & ~css->drive_regions & 0xFF)) {
        snprintf(why, sizeof(why), "region %s disc, the drive is set to region %s", n_disc ? disc : "-", drive);
    } else {
        why[0] = '\0';
    }
    if (css->no_asf) {
        snprintf(buf, size, "The drive won't read scrambled sectors%s%s", why[0] ? ": " : "", why);
    } else if (!css->ok) {
        snprintf(buf, size, "No CSS disc key: scrambled parts can't play");
    } else {
        snprintf(buf, size, "A CSS title key couldn't be recovered%s%s%s", why[0] ? " (" : "", why,
                 why[0] ? ")" : "");
    }
    return true;
}

void dvd_css_descramble(const uint8_t key[DVD_KEY_SIZE], uint8_t *sec)
{
    if (!(sec[0x14] & 0x30)) {
        return; /* PES scrambling control: not scrambled */
    }
    unsigned t1 = (key[0] ^ sec[0x54]) | 0x100, t2 = key[1] ^ sec[0x55];
    unsigned t3 = (key[2] | (key[3] << 8) | (key[4] << 16)) ^ (sec[0x56] | (sec[0x57] << 8) | (sec[0x58] << 16));
    unsigned t4 = t3 & 7, t5 = 0, t6;
    t3 = t3 * 2 + 8 - t4;
    for (uint8_t *p = sec + 0x80, *end = sec + 2048; p != end; p++) {
        t4 = p_css_tab2[t2] ^ p_css_tab3[t1];
        t2 = t1 >> 1;
        t1 = ((t1 & 1) << 8) ^ t4;
        t4 = p_css_tab5[t4];
        t6 = (((((((t3 >> 3) ^ t3) >> 1) ^ t3) >> 8) ^ t3) >> 5) & 0xff;
        t3 = (t3 << 8) | t6;
        t6 = p_css_tab4[t6];
        t5 += t6 + t4;
        *p = p_css_tab1[*p] ^ (t5 & 0xff);
        t5 >>= 8;
    }
    sec[0x14] &= 0x8F; /* now clear (as libdvdcss does) */
}
