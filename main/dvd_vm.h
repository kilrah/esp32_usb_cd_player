/*
 * DVD-Video virtual machine: registers, navigation commands, links between program chains (menus <-> titles)
 *
 * Every entry point runs the VM until it reaches something to play, a still or the end, and returns that. The
 * caller (video.c, command task) stops the pipeline if needed, calls dvd_vm_commit() and plays the PGC from the
 * returned cell. The VM loads PGCs into a buffer the pipeline isn't using, so a command that doesn't link
 * anywhere (a button that only sets a register) leaves playback alone.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "dvd_ifo.h"

typedef enum {
    DVD_VM_NONE,    /* nothing changes */
    DVD_VM_PLAY,    /* play dvd_vm_pgc() from cell index .cell, PGC time .ms */
    DVD_VM_STILL,   /* hold the picture for .still seconds (255: until a user action), then dvd_vm_cell_end() */
    DVD_VM_STOP,    /* end of playback */
} dvd_vm_action_t;

typedef struct {
    dvd_vm_action_t action;
    int cell;
    uint32_t ms;
    int still;
} dvd_vm_out_t;

/** Reset the VM for a disc (registers, no resume point) */
esp_err_t dvd_vm_reset(dvd_disc_t *disc);

/** The PGC the VM is in (to be played after a DVD_VM_PLAY) */
const dvd_pgc_t *dvd_vm_pgc(void);

/** The pipeline was stopped and now plays dvd_vm_pgc() */
void dvd_vm_commit(void);

/** The pipeline (re)started on the PGC (play or seek): the next cell end starts with the cell's still */
void dvd_vm_started(void);

/** Position of playback (PGC time), for the resume point of a menu call */
void dvd_vm_set_position(uint32_t ms);

dvd_vm_out_t dvd_vm_first_play(void);

/** Title @p title from chapter @p chapter (title list: the title's pre commands are not run) */
dvd_vm_out_t dvd_vm_title(int title, int chapter);

/** Menu key: DVD_MENU_TITLE / DVD_MENU_ROOT (from a title: remembers where to resume) */
dvd_vm_out_t dvd_vm_menu(int menu);

/** Back to the title after a menu call */
dvd_vm_out_t dvd_vm_resume(void);
bool dvd_vm_can_resume(void);

/** Execute a button command */
dvd_vm_out_t dvd_vm_button(const uint8_t cmd[8]);

/** The stream reached the end of cell index @p cell (and after a still, call again): still, cell command,
 *  next cell or the PGC's post commands */
dvd_vm_out_t dvd_vm_cell_end(int cell);

/** Highlighted button (SPRM 8), 1-based */
int dvd_vm_hl_button(void);
void dvd_vm_set_hl_button(int n);

/** Audio stream number (SPRM 1) */
int dvd_vm_audio_stream(void);

/** In a menu domain (FP / VMGM / VTSM) */
bool dvd_vm_in_menu(void);

/** JSON object with the VM state (debug) */
int dvd_vm_state_json(char *out, size_t cap);
