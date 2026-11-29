/*
 * DVD menus: subpictures (the menu graphics) and button highlights
 *
 * The demux hands over the subpicture packets of the menu's stream and the navigation packs' PCI (button table).
 * The subpicture is decoded once, then rendered with the highlight of the selected button into an ARGB8888 sprite
 * at screen scale, which the display blends over the picture.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "dvd_ifo.h"

typedef enum { DVD_KEY_UP, DVD_KEY_DOWN, DVD_KEY_LEFT, DVD_KEY_RIGHT } dvd_key_t;

/** A new stream starts (decoder task): forget the subpicture and buttons; menus show their subpicture */
void dvd_menu_reset(const dvd_pgc_t *pgc);

/** Where the picture is on screen (decoder task, at each sequence header) */
void dvd_menu_geometry(int vid_w, int vid_h, int x, int y, int w, int h);

/** Substream id (0x20-0x3F) of the subpicture stream to show, 0 none */
uint8_t dvd_menu_spu_id(void);

/** A PES packet of that stream (payload after the substream id); @p start: it has a PTS (new unit) */
void dvd_menu_spu_packet(const uint8_t *data, size_t len, bool start);

/** PCI packet of a navigation pack (979 bytes after the substream id) */
void dvd_menu_pci(const uint8_t *pci, size_t len);

/** Number of buttons (0: no menu on screen) and the highlighted one */
int dvd_menu_buttons(void);
int dvd_menu_selected(void);

/** Button at screen position (0 none) */
int dvd_menu_hit(int x, int y);

/** Highlight button @p n; returns true if it is an auto-action button (activate it at once) */
bool dvd_menu_select(int n);

/** Move the highlight; returns the new button (activate it if *auto_action) */
int dvd_menu_move(dvd_key_t key, bool *auto_action);

/** Button @p n's command, and show it activated (action colors); false if there is no such button */
bool dvd_menu_activate(int n, uint8_t cmd[8]);

/** Button list as JSON (debug) */
int dvd_menu_json(char *out, size_t cap);

#define DVD_SPRITE_MAX_BANDS 8

/** A rectangle of the sprite (sprite coordinates) that has non-transparent pixels */
typedef struct {
    int16_t x, y, w, h;
} dvd_sprite_band_t;

/**
 * For the display: the sprite (ARGB8888, w x h at x, y on screen) under the lock; false if nothing to show.
 * Outside the @p n_bands bands it is fully transparent (n_bands 0: nothing to blend).
 */
bool dvd_menu_sprite_lock(const uint32_t **px, int *x, int *y, int *w, int *h, const dvd_sprite_band_t **bands,
                          int *n_bands);
void dvd_menu_sprite_unlock(void);
