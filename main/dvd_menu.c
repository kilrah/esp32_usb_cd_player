/*
 * DVD menus: subpictures and button highlights
 *
 * Subpicture unit (SPU): u16 size, u16 offset of the first control sequence, the run-length coded picture (top
 * field lines, then bottom field lines), control sequences: u16 delay, u16 next sequence, commands:
 *   00 forced start, 01 start, 02 stop, 03 colors (2 bytes: palette index of pixel 3 2 1 0, a nibble each),
 *   04 contrast (same order), 05 area (x1, x2, y1, y2: 12 bits each), 06 field offsets (2 x u16), FF end.
 * RLE: per line, codes of 4, 8, 12 or 16 bits: run length << 2 | pixel value (0 background, 1 pattern,
 *   2 emphasis 1, 3 emphasis 2); length 0 = to the end of the line; lines are byte aligned.
 *
 * PCI highlight information (from byte 0x60 of the PCI): u16 status (bits 1-0: 0 none, 1 new, 2 same as before,
 *   3 same but new commands), times, 0x0E u16 button mode (groups, display type of each), 0x10 button offset,
 *   0x11 button count, 0x14 forced selected button, 0x15 forced activated button, 0x16 colors: 3 groups x
 *   {selected, action} u32 (palette indexes of pixels 3..0, then contrasts 3..0), 0x2E 36 buttons x 18 bytes:
 *   color group (2 bits), x start (10), 2, x end (10); auto action (2), y start (10), 2, y end (10);
 *   up, down, left, right (6 bits each, in a byte); command (8 bytes). With 2 or 3 button groups (one per display
 *   type: 0 4:3, 1 wide, 2 letterbox, 3 pan-scan), the table is split in 18 or 12 entries per group.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "board.h"
#include "dvd_vm.h"
#include "video.h"
#include "dvd_menu.h"

static const char *TAG = "dvd_menu";

#define UNIT_MAX   65536
#define MAX_BTN    36

typedef struct {
    int16_t x0, x1, y0, y1;
    uint8_t coln, auto_action, up, down, left, right;
    uint8_t cmd[8];
} button_t;

static struct {
    SemaphoreHandle_t lock;
    bool enabled, wide;
    uint8_t spu_id;
    uint32_t palette[16];          /* Y Cr Cb */
    /* SPU unit being assembled */
    uint8_t *unit;
    size_t unit_len;
    /* decoded subpicture: one byte per pixel (value 0-3) of the area */
    uint8_t *pix;
    bool have_spu;
    int ax, ay, aw, ah;
    uint8_t col[4], con[4];
    /* picture on screen */
    int vid_w, vid_h, gx, gy, gw, gh;
    /* buttons */
    int n_btn, selected;
    bool action;
    button_t btn[MAX_BTN];
    uint32_t coli[3][2];
    /* sprite */
    uint32_t *sprite;
    size_t sprite_cap;
    int sx, sy, sw, sh;
    bool sprite_ok;
    dvd_sprite_band_t band[DVD_SPRITE_MAX_BANDS]; /* where the sprite isn't transparent (sprite coordinates) */
    int n_bands;
} S;

static inline uint16_t be16(const uint8_t *p)
{
    return (p[0] << 8) | p[1];
}

static inline uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static void lock(void)
{
    if (!S.lock) {
        static StaticSemaphore_t buf;
        S.lock = xSemaphoreCreateMutexStatic(&buf);
    }
    xSemaphoreTake(S.lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(S.lock);
}

static uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/** Palette entry (0 Y Cr Cb, BT.601 limited range) with a contrast (0-15) -> ARGB8888 */
static uint32_t argb(int idx, int contrast)
{
    if (!contrast) {
        return 0;
    }
    uint32_t e = S.palette[idx & 15];
    int y = (e >> 16) & 0xFF, cr = ((e >> 8) & 0xFF) - 128, cb = (e & 0xFF) - 128;
    int c = (y - 16) * 298;
    uint8_t r = clamp8((c + 409 * cr + 128) >> 8);
    uint8_t g = clamp8((c - 100 * cb - 208 * cr + 128) >> 8);
    uint8_t b = clamp8((c + 516 * cb + 128) >> 8);
    return (uint32_t)(contrast * 17) << 24 | r << 16 | g << 8 | b;
}

/** Render the sprite (lock held) */
static void render(void)
{
    S.sprite_ok = false;
    if (!S.enabled || !S.have_spu || !S.gw || !S.vid_w || !S.aw || !S.ah) {
        return;
    }
    int x0 = S.gx + S.ax * S.gw / S.vid_w, x1 = S.gx + (S.ax + S.aw) * S.gw / S.vid_w;
    int y0 = S.gy + S.ay * S.gh / S.vid_h, y1 = S.gy + (S.ay + S.ah) * S.gh / S.vid_h;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > BOARD_LCD_H_RES ? BOARD_LCD_H_RES : x1;
    y1 = y1 > BOARD_LCD_V_RES ? BOARD_LCD_V_RES : y1;
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) {
        return;
    }
    size_t need = (size_t)w * h * 4;
    if (need > S.sprite_cap) {
        heap_caps_free(S.sprite);
        S.sprite = heap_caps_aligned_alloc(128, need, MALLOC_CAP_SPIRAM);
        S.sprite_cap = S.sprite ? need : 0;
        if (!S.sprite) {
            ESP_LOGW(TAG, "No memory for a %dx%d subpicture", w, h);
            return;
        }
    }
    uint32_t nor[4], hl[4];
    for (int i = 0; i < 4; i++) {
        nor[i] = argb(S.col[i], S.con[i]);
    }
    const button_t *b = NULL;
    if (S.selected >= 1 && S.selected <= S.n_btn && S.btn[S.selected - 1].coln) {
        b = &S.btn[S.selected - 1];
        uint32_t c = S.coli[b->coln - 1][S.action ? 1 : 0];
        for (int i = 0; i < 4; i++) {
            hl[i] = argb((c >> (16 + 4 * i)) & 15, (c >> (4 * i)) & 15);
        }
    }
    static int16_t xs[BOARD_LCD_H_RES]; /* source column of each sprite column */
    for (int x = 0; x < w; x++) {
        int vx = (x0 + x - S.gx) * S.vid_w / S.gw - S.ax;
        xs[x] = vx < 0 ? 0 : vx >= S.aw ? S.aw - 1 : vx;
    }
    /* Bands of rows with something in them, each with its column range: the display blends only those (the
     * whole sprite, mostly transparent, took the PPA long enough to make menu videos stutter) */
    S.n_bands = 0;
    dvd_sprite_band_t *cur = NULL;
    for (int y = 0; y < h; y++) {
        int vy = (y0 + y - S.gy) * S.vid_h / S.gh - S.ay;
        vy = vy < 0 ? 0 : vy >= S.ah ? S.ah - 1 : vy;
        const uint8_t *src = S.pix + (size_t)vy * S.aw;
        uint32_t *o = S.sprite + (size_t)y * w;
        bool brow = b && vy + S.ay >= b->y0 && vy + S.ay <= b->y1;
        int lo = w, hi = -1;
        for (int x = 0; x < w; x++) {
            int vx = xs[x];
            uint32_t p = (brow && vx + S.ax >= b->x0 && vx + S.ax <= b->x1) ? hl[src[vx]] : nor[src[vx]];
            o[x] = p;
            if (p >> 24) {
                lo = x < lo ? x : lo;
                hi = x;
            }
        }
        if (hi < 0) {
            cur = NULL; /* an empty row ends the band */
            continue;
        }
        if (!cur && S.n_bands < DVD_SPRITE_MAX_BANDS) {
            cur = &S.band[S.n_bands++];
            *cur = (dvd_sprite_band_t){.x = lo, .y = y, .w = hi - lo + 1, .h = 1};
            continue;
        }
        if (!cur) {
            cur = &S.band[S.n_bands - 1]; /* out of bands: the last one grows over the gap */
        }
        int bx1 = cur->x + cur->w;
        cur->x = lo < cur->x ? lo : cur->x;
        cur->w = (hi + 1 > bx1 ? hi + 1 : bx1) - cur->x;
        cur->h = y - cur->y + 1;
    }
    S.sx = x0;
    S.sy = y0;
    S.sw = w;
    S.sh = h;
    S.sprite_ok = true;
}

static void changed(void)
{
    render();
    unlock();
    video_overlay_changed();
}

void dvd_menu_reset(const dvd_pgc_t *pgc)
{
    lock();
    S.enabled = pgc && pgc->domain != DVD_DOM_TT;
    S.wide = pgc && pgc->wide;
    S.spu_id = 0;
    if (S.enabled) {
        memcpy(S.palette, pgc->palette, sizeof(S.palette));
        /* stream 0 of the PGC: its number for a 16:9 picture (wide), or for 4:3 */
        uint32_t c = pgc->subp_ctl[0];
        int n = (c & 0x80000000u) ? (S.wide ? (c >> 16) & 0x1F : (c >> 24) & 0x1F) : 0;
        S.spu_id = 0x20 + n;
    }
    S.unit_len = 0;
    S.have_spu = false;
    S.n_btn = 0;
    S.selected = 0;
    S.action = false;
    S.sprite_ok = false;
    unlock();
    video_overlay_changed();
}

void dvd_menu_geometry(int vid_w, int vid_h, int x, int y, int w, int h)
{
    lock();
    bool same = S.vid_w == vid_w && S.vid_h == vid_h && S.gx == x && S.gy == y && S.gw == w && S.gh == h;
    S.vid_w = vid_w;
    S.vid_h = vid_h;
    S.gx = x;
    S.gy = y;
    S.gw = w;
    S.gh = h;
    if (same) {
        unlock();
    } else {
        changed();
    }
}

uint8_t dvd_menu_spu_id(void)
{
    return S.spu_id;
}

static inline unsigned nibble(const uint8_t *u, size_t *nib, size_t end)
{
    size_t n = (*nib)++;
    return n < end ? (u[n >> 1] >> ((n & 1) ? 0 : 4)) & 15 : 0;
}

/** Decode one field's lines of the area from nibble offset @p nib */
static void rle_field(const uint8_t *u, size_t size, size_t nib, int first)
{
    const size_t end = size * 2;
    for (int y = first; y < S.ah; y += 2) {
        uint8_t *line = S.pix + (size_t)y * S.aw;
        int x = 0;
        while (x < S.aw) {
            unsigned v = nibble(u, &nib, end);
            if (v < 4) {
                v = v << 4 | nibble(u, &nib, end);
                if (v < 0x10) {
                    v = v << 4 | nibble(u, &nib, end);
                    if (v < 0x40) {
                        v = v << 4 | nibble(u, &nib, end);
                    }
                }
            }
            int len = v >> 2;
            if (!len || len > S.aw - x) {
                len = S.aw - x;
            }
            memset(line + x, v & 3, len);
            x += len;
            if (nib >= end) {
                break;
            }
        }
        nib = (nib + 1) & ~(size_t)1; /* byte aligned */
    }
}

static void spu_decode(const uint8_t *u, size_t size)
{
    size_t ctl = be16(u + 2);
    int top = -1, bottom = -1;
    bool area = false;
    uint8_t col[4] = {0}, con[4] = {0};
    int ax0 = 0, ax1 = 0, ay0 = 0, ay1 = 0;
    for (int seq = 0; seq < 16 && ctl + 4 <= size; seq++) {
        size_t next = be16(u + ctl + 2), i = ctl + 4;
        while (i < size) {
            uint8_t c = u[i++];
            if (c == 0xFF) {
                break;
            } else if (c <= 2) {
                continue; /* display on/off: menus show the subpicture as long as they play */
            } else if (c == 3 && i + 2 <= size) {
                col[3] = u[i] >> 4, col[2] = u[i] & 15, col[1] = u[i + 1] >> 4, col[0] = u[i + 1] & 15;
                i += 2;
            } else if (c == 4 && i + 2 <= size) {
                con[3] = u[i] >> 4, con[2] = u[i] & 15, con[1] = u[i + 1] >> 4, con[0] = u[i + 1] & 15;
                i += 2;
            } else if (c == 5 && i + 6 <= size) {
                ax0 = (u[i] << 4) | (u[i + 1] >> 4);
                ax1 = ((u[i + 1] & 15) << 8) | u[i + 2];
                ay0 = (u[i + 3] << 4) | (u[i + 4] >> 4);
                ay1 = ((u[i + 4] & 15) << 8) | u[i + 5];
                area = true;
                i += 6;
            } else if (c == 6 && i + 4 <= size) {
                top = be16(u + i);
                bottom = be16(u + i + 2);
                i += 4;
            } else {
                ESP_LOGW(TAG, "SPU command %02x not supported", c);
                break;
            }
        }
        if (next == ctl) {
            break;
        }
        ctl = next;
    }
    int w = ax1 - ax0 + 1, h = ay1 - ay0 + 1;
    if (!area || top < 0 || bottom < 0 || w <= 0 || h <= 0 || w > 720 || h > 576) {
        ESP_LOGW(TAG, "SPU without a valid area (%d x %d)", w, h);
        return;
    }
    if (!S.pix) {
        S.pix = heap_caps_malloc(720 * 576, MALLOC_CAP_SPIRAM);
        if (!S.pix) {
            return;
        }
    }
    S.ax = ax0;
    S.ay = ay0;
    S.aw = w;
    S.ah = h;
    memcpy(S.col, col, 4);
    memcpy(S.con, con, 4);
    rle_field(u, size, (size_t)top * 2, 0);
    rle_field(u, size, (size_t)bottom * 2, 1);
    S.have_spu = true;
    ESP_LOGI(TAG, "Subpicture %02x: %dx%d at %d,%d", S.spu_id, w, h, ax0, ay0);
}

void dvd_menu_spu_packet(const uint8_t *data, size_t len, bool start)
{
    if (!S.unit) {
        S.unit = heap_caps_malloc(UNIT_MAX, MALLOC_CAP_SPIRAM);
        if (!S.unit) {
            return;
        }
    }
    lock();
    if (start) {
        S.unit_len = 0;
    }
    if (S.unit_len + len <= UNIT_MAX) {
        memcpy(S.unit + S.unit_len, data, len);
        S.unit_len += len;
    }
    size_t size = S.unit_len >= 4 ? be16(S.unit) : 0;
    if (size >= 4 && S.unit_len >= size) {
        spu_decode(S.unit, size);
        S.unit_len = 0;
        changed();
        return;
    }
    unlock();
}

void dvd_menu_pci(const uint8_t *pci, size_t len)
{
    if (len < 0x60 + 0x2E + MAX_BTN * 18) {
        return;
    }
    const uint8_t *h = pci + 0x60;
    int ss = be16(h) & 3;
    if (ss == 2) {
        return; /* same as the previous one */
    }
    lock();
    if (ss == 0) {
        if (S.n_btn) {
            S.n_btn = 0;
            S.selected = 0;
            changed();
        } else {
            unlock();
        }
        return;
    }
    /* button group for our display: wide (1) for a 16:9 picture, else normal 4:3 (0) */
    int md = be16(h + 0x0E), groups = (md >> 12) & 3, g = 0;
    if (groups < 1) {
        groups = 1;
    }
    for (int i = 0; i < groups; i++) {
        int type = (md >> (8 - 4 * i)) & 7;
        if (type == (S.wide ? 1 : 0)) {
            g = i;
            break;
        }
    }
    int per = MAX_BTN / groups, n = h[0x11];
    if (n > per) {
        n = per;
    }
    for (int i = 0; i < 3; i++) {
        S.coli[i][0] = be32(h + 0x16 + 8 * i);
        S.coli[i][1] = be32(h + 0x1A + 8 * i);
    }
    for (int i = 0; i < n; i++) {
        const uint8_t *e = h + 0x2E + 18 * (g * per + i);
        uint32_t x = (uint32_t)e[0] << 16 | e[1] << 8 | e[2], y = (uint32_t)e[3] << 16 | e[4] << 8 | e[5];
        button_t *b = &S.btn[i];
        b->coln = x >> 22;
        b->x0 = (x >> 12) & 0x3FF;
        b->x1 = x & 0x3FF;
        b->auto_action = y >> 22;
        b->y0 = (y >> 12) & 0x3FF;
        b->y1 = y & 0x3FF;
        b->up = e[6] & 63;
        b->down = e[7] & 63;
        b->left = e[8] & 63;
        b->right = e[9] & 63;
        memcpy(b->cmd, e + 10, 8);
    }
    if (ss == 1 || S.n_btn != n) {
        int sel = h[0x14] ? h[0x14] : dvd_vm_hl_button();
        S.selected = sel >= 1 && sel <= n ? sel : (n ? 1 : 0);
        S.action = false;
        dvd_vm_set_hl_button(S.selected);
    }
    if (S.n_btn != n) {
        ESP_LOGI(TAG, "%d buttons (group %d of %d), button %d", n, g + 1, groups, S.selected);
    }
    S.n_btn = n;
    changed();
}

int dvd_menu_buttons(void)
{
    return S.n_btn;
}

int dvd_menu_selected(void)
{
    return S.selected;
}

/* Taps next to a button (video pixels): many discs' button rectangles are only the highlight (an arrow beside the
 * text: FIREFLY_D1's episode menus), so a tap on the text takes the button on the same row */
#define HIT_ROW_MARGIN 8    /* above / below the button */
#define HIT_ROW_REACH  240  /* left / right of it */

int dvd_menu_hit(int x, int y)
{
    int hit = 0;
    lock();
    if (S.gw && S.gh && S.vid_w) {
        int vx = (x - S.gx) * S.vid_w / S.gw, vy = (y - S.gy) * S.vid_h / S.gh;
        for (int i = 0; i < S.n_btn && !hit; i++) {
            const button_t *b = &S.btn[i];
            if (vx >= b->x0 && vx <= b->x1 && vy >= b->y0 && vy <= b->y1) {
                hit = i + 1;
            }
        }
        /* none: the button of this row (vertical centre nearest the tap, then the nearest horizontally) */
        int best_dy = INT_MAX, best_dx = INT_MAX, near = 0;
        for (int i = 0; i < S.n_btn && !hit; i++) {
            const button_t *b = &S.btn[i];
            int dx = vx < b->x0 ? b->x0 - vx : vx > b->x1 ? vx - b->x1 : 0;
            int dy = abs(2 * vy - b->y0 - b->y1); /* x2: distance to the centre */
            if (vy < b->y0 - HIT_ROW_MARGIN || vy > b->y1 + HIT_ROW_MARGIN || dx > HIT_ROW_REACH) {
                continue;
            }
            if (dy < best_dy || (dy == best_dy && dx < best_dx)) {
                best_dy = dy;
                best_dx = dx;
                near = i + 1;
            }
        }
        if (!hit) {
            hit = near;
        }
    }
    unlock();
    return hit;
}

bool dvd_menu_select(int n)
{
    lock();
    if (n < 1 || n > S.n_btn) {
        unlock();
        return false;
    }
    bool aa = S.btn[n - 1].auto_action != 0;
    if (n != S.selected || S.action) {
        S.selected = n;
        S.action = false;
        dvd_vm_set_hl_button(n);
        changed();
    } else {
        unlock();
    }
    return aa;
}

int dvd_menu_move(dvd_key_t key, bool *auto_action)
{
    *auto_action = false;
    int sel = S.selected;
    if (sel < 1 || sel > S.n_btn) {
        return 0;
    }
    const button_t *b = &S.btn[sel - 1];
    int to = key == DVD_KEY_UP ? b->up : key == DVD_KEY_DOWN ? b->down : key == DVD_KEY_LEFT ? b->left : b->right;
    if (to >= 1 && to <= S.n_btn && to != sel) {
        *auto_action = dvd_menu_select(to);
        return to;
    }
    return sel;
}

bool dvd_menu_activate(int n, uint8_t cmd[8])
{
    lock();
    if (n < 1 || n > S.n_btn) {
        unlock();
        return false;
    }
    memcpy(cmd, S.btn[n - 1].cmd, 8);
    S.selected = n;
    S.action = true;
    dvd_vm_set_hl_button(n);
    changed();
    return true;
}

int dvd_menu_json(char *o, size_t cap)
{
    lock();
    int n = snprintf(o, cap, "{\"spu\":\"%02x\",\"subpicture\":%s,\"area\":[%d,%d,%d,%d],\"sprite\":[%d,%d,%d,%d],"
                     "\"bands\":%d,\"selected\":%d,\"buttons\":[", S.spu_id, S.have_spu ? "true" : "false", S.ax, S.ay, S.aw, S.ah,
                     S.sprite_ok ? S.sx : 0, S.sprite_ok ? S.sy : 0, S.sprite_ok ? S.sw : 0, S.sprite_ok ? S.sh : 0,
                     S.sprite_ok ? S.n_bands : 0, S.selected);
    for (int i = 0; i < S.n_btn && n < (int)cap; i++) {
        const button_t *b = &S.btn[i];
        n += snprintf(o + n, cap - n, "%s{\"n\":%d,\"x\":[%d,%d],\"y\":[%d,%d],\"nav\":[%u,%u,%u,%u],"
                      "\"cmd\":\"%02x%02x%02x%02x%02x%02x%02x%02x\"}", i ? "," : "", i + 1, b->x0, b->x1, b->y0, b->y1,
                      b->up, b->down, b->left, b->right, b->cmd[0], b->cmd[1], b->cmd[2], b->cmd[3], b->cmd[4],
                      b->cmd[5], b->cmd[6], b->cmd[7]);
    }
    unlock();
    if (n < (int)cap) {
        n += snprintf(o + n, cap - n, "]}");
    }
    return n;
}

bool dvd_menu_sprite_lock(const uint32_t **px, int *x, int *y, int *w, int *h, const dvd_sprite_band_t **bands,
                          int *n_bands)
{
    lock();
    if (!S.sprite_ok) {
        unlock();
        return false;
    }
    *px = S.sprite;
    *x = S.sx;
    *y = S.sy;
    *w = S.sw;
    *h = S.sh;
    *bands = S.band;
    *n_bands = S.n_bands;
    return true;
}

void dvd_menu_sprite_unlock(void)
{
    unlock();
}
