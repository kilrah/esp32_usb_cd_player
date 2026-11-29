/*
 * DVD-Video virtual machine
 *
 * Commands are 8 bytes; bit positions below count from the most significant bit of the first byte (63) down to
 * the last byte's least significant bit (0), as in libdvdnav's decoder (whose field layouts this follows):
 *   bits 63-61 type: 0 special (if + nop/goto/break/set parental level), 1 link (bit 60 = 0) or jump/call (1),
 *   2 set system register (+ link), 3 set general register (+ link), 4 set + compare -> link sub-instruction,
 *   5 compare -> set + link sub-instruction, 6 compare -> set, link sub-instruction.
 *   Comparisons: bits 54-52 (1 &, 2 ==, 3 !=, 4 >=, 5 >, 6 <=, 7 <), bit 55 immediate operand.
 *   Registers: 0-15 general (GPRM), 0x80 | n system (SPRM n).
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "dvd_vm.h"

static const char *TAG = "dvd_vm";

#define MAX_DEPTH 64        /* links followed in one go (a looping disc ends playback) */

/* link commands (libdvdnav's numbering: the sub-instruction codes 0-16 are the disc's own) */
enum {
    LinkNoLink = 0, LinkTopC = 1, LinkNextC = 2, LinkPrevC = 3, LinkTopPG = 5, LinkNextPG = 6, LinkPrevPG = 7,
    LinkTopPGC = 9, LinkNextPGC = 10, LinkPrevPGC = 11, LinkGoUpPGC = 12, LinkTailPGC = 13, LinkRSM = 16,
    LinkPGCN, LinkPTTN, LinkPGN, LinkCN, Exit, JumpTT, JumpVTS_TT, JumpVTS_PTT, JumpSS_FP, JumpSS_VMGM_MENU,
    JumpSS_VTSM, JumpSS_VMGM_PGC, CallSS_FP, CallSS_VMGM_MENU, CallSS_VTSM, CallSS_VMGM_PGC,
};

typedef struct {
    int cmd;
    int d1, d2, d3;
} link_t;

static link_t lnk(int cmd, int d1, int d2, int d3, ...)
{
    return (link_t){.cmd = cmd, .d1 = d1, .d2 = d2, .d3 = d3};
}
#define LNK(...) lnk(__VA_ARGS__, 0, 0, 0)

static struct {
    dvd_disc_t *disc;
    dvd_pgc_t *buf[2];
    int cur, play;          /* buffer the VM state refers to / the pipeline plays */
    uint16_t gprm[16], sprm[24];
    uint8_t gprm_counter[16];
    int64_t gprm_t0[16];    /* counter mode: value + seconds since it was set */
    int cell;               /* PGC cell number (1-based) */
    int pgn;                /* program */
    int stage;              /* cell end: 0 cell still, 1 cell command / next cell, 2 PGC still, 3 post commands */
    int depth;
    uint32_t pos_ms;
    struct {
        bool valid;
        int vts, pgcn, cell;    /* cell: PGC cell number to resume at its start, 0: at ms */
        uint32_t ms;
        uint16_t sprm[5];       /* 4-8 */
    } rsm;
} M;

#define PGC (M.buf[M.cur])

/* ------------------------------------------------------------------------ */
/* Registers and command decoding                                           */
/* ------------------------------------------------------------------------ */

static uint16_t get_gprm(int r)
{
    r &= 15;
    if (M.gprm_counter[r]) {
        return M.gprm[r] + (uint16_t)((esp_timer_get_time() - M.gprm_t0[r]) / 1000000);
    }
    return M.gprm[r];
}

static void set_gprm(int r, uint16_t v)
{
    r &= 15;
    M.gprm[r] = v;
    M.gprm_t0[r] = esp_timer_get_time();
}

static uint32_t bits(const uint8_t *c, int start, int count)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | c[i];
    }
    return (uint32_t)((v >> (start + 1 - count)) & ((1ull << count) - 1));
}

static uint16_t reg(uint8_t r)
{
    return (r & 0x80) ? M.sprm[(r & 0x1F) % 24] : get_gprm(r & 15);
}

static uint16_t reg_or_data(const uint8_t *c, bool imm, int start)
{
    return imm ? bits(c, start, 16) : reg(bits(c, start - 8, 8));
}

static uint16_t reg_or_data_2(const uint8_t *c, bool imm, int start)
{
    return imm ? bits(c, start - 1, 7) : get_gprm(bits(c, start - 4, 4));
}

static bool compare(int op, uint16_t a, uint16_t b)
{
    switch (op) {
    case 1: return (a & b) != 0;
    case 2: return a == b;
    case 3: return a != b;
    case 4: return a >= b;
    case 5: return a > b;
    case 6: return a <= b;
    case 7: return a < b;
    default: return false;
    }
}

static bool if_v1(const uint8_t *c)
{
    int op = bits(c, 54, 3);
    return !op || compare(op, reg(bits(c, 39, 8)), reg_or_data(c, bits(c, 55, 1), 31));
}

static bool if_v2(const uint8_t *c)
{
    int op = bits(c, 54, 3);
    return !op || compare(op, reg(bits(c, 15, 8)), reg(bits(c, 7, 8)));
}

static bool if_v3(const uint8_t *c)
{
    int op = bits(c, 54, 3);
    return !op || compare(op, reg(bits(c, 47, 8)), reg_or_data(c, bits(c, 55, 1), 15));
}

static bool if_v4(const uint8_t *c)
{
    int op = bits(c, 54, 3);
    return !op || compare(op, reg(bits(c, 51, 4)), reg_or_data(c, bits(c, 55, 1), 31));
}

static void set_op(int op, int r, int r2, uint16_t data)
{
    int32_t v = get_gprm(r);
    switch (op) {
    case 1: v = data; break;
    case 2: set_gprm(r2, get_gprm(r)); v = data; break; /* swap */
    case 3: v += data; break;
    case 4: v -= data; break;
    case 5: v *= data; break;
    case 6: v = data ? v / data : 0xFFFF; break;
    case 7: v = data ? v % data : 0xFFFF; break;
    case 8: v = 1 + (data ? esp_random() % data : 0); break;
    case 9: v &= data; break;
    case 10: v |= data; break;
    case 11: v ^= data; break;
    default: return;
    }
    set_gprm(r, v < 0 ? 0 : v > 0xFFFF ? 0xFFFF : v);
}

static bool link_subins(const uint8_t *c, bool cond, link_t *l)
{
    int op = bits(c, 4, 5);
    if (op > 16) {
        return false;
    }
    l->cmd = op;
    l->d1 = bits(c, 15, 6); /* button */
    return cond;
}

static bool link_ins(const uint8_t *c, bool cond, link_t *l)
{
    switch (bits(c, 51, 4)) {
    case 1: return link_subins(c, cond, l);
    case 4: *l = LNK(LinkPGCN, bits(c, 14, 15)); return cond;
    case 5: *l = LNK(LinkPTTN, bits(c, 9, 10), bits(c, 15, 6)); return cond;
    case 6: *l = LNK(LinkPGN, bits(c, 6, 7), bits(c, 15, 6)); return cond;
    case 7: *l = LNK(LinkCN, bits(c, 7, 8), bits(c, 15, 6)); return cond;
    default: return false;
    }
}

static bool jump_ins(const uint8_t *c, bool cond, link_t *l)
{
    switch (bits(c, 51, 4)) {
    case 1: *l = LNK(Exit); return cond;
    case 2: *l = LNK(JumpTT, bits(c, 22, 7)); return cond;
    case 3: *l = LNK(JumpVTS_TT, bits(c, 22, 7)); return cond;
    case 5: *l = LNK(JumpVTS_PTT, bits(c, 22, 7), bits(c, 41, 10)); return cond;
    case 6:
        switch (bits(c, 23, 2)) {
        case 0: *l = LNK(JumpSS_FP); return cond;
        case 1: *l = LNK(JumpSS_VMGM_MENU, bits(c, 19, 4)); return cond;
        case 2: *l = LNK(JumpSS_VTSM, bits(c, 31, 8), bits(c, 39, 8), bits(c, 19, 4)); return cond;
        default: *l = LNK(JumpSS_VMGM_PGC, bits(c, 46, 15)); return cond;
        }
    case 8:
        switch (bits(c, 23, 2)) {
        case 0: *l = LNK(CallSS_FP, bits(c, 31, 8)); return cond;
        case 1: *l = LNK(CallSS_VMGM_MENU, bits(c, 19, 4), bits(c, 31, 8)); return cond;
        case 2: *l = LNK(CallSS_VTSM, bits(c, 19, 4), bits(c, 31, 8)); return cond;
        default: *l = LNK(CallSS_VMGM_PGC, bits(c, 46, 15), bits(c, 31, 8)); return cond;
        }
    default:
        return false;
    }
}

static bool system_set(const uint8_t *c, bool cond, link_t *l)
{
    bool imm = bits(c, 60, 1);
    switch (bits(c, 59, 4)) {
    case 1: /* audio, subpicture, angle streams */
        for (int i = 1; i <= 3; i++) {
            if (bits(c, 63 - (2 + i) * 8, 1)) {
                uint16_t v = reg_or_data_2(c, imm, 47 - i * 8);
                if (cond) {
                    M.sprm[i] = v;
                }
            }
        }
        break;
    case 2: { /* navigation timer (not implemented: logged) */
        uint16_t t = reg_or_data(c, imm, 47), pgcn = bits(c, 23, 8);
        if (cond) {
            M.sprm[9] = t;
            M.sprm[10] = pgcn;
            ESP_LOGW(TAG, "Navigation timer %u s -> PGC %u: not supported", t, pgcn);
        }
        break;
    }
    case 3: { /* general register mode (counter) and value */
        uint16_t v = reg_or_data(c, imm, 47);
        int r = bits(c, 19, 4);
        M.gprm_counter[r] = bits(c, 23, 1);
        if (cond) {
            set_gprm(r, v);
        }
        break;
    }
    case 6: { /* highlighted button */
        uint16_t v = reg_or_data(c, imm, 31);
        if (cond) {
            M.sprm[8] = v;
        }
        break;
    }
    default:
        break;
    }
    return bits(c, 51, 4) ? link_ins(c, cond, l) : false;
}

/** One command: -1 link (in *l), 0 next line, > 0 go to line (256: break) */
static int eval(const uint8_t *c, link_t *l)
{
    bool cond;
    switch (bits(c, 63, 3)) {
    case 0:
        cond = if_v1(c);
        switch (bits(c, 51, 4)) {
        case 1: return cond ? (int)bits(c, 7, 8) : 0;
        case 2: return cond ? 256 : 0;
        case 3:
            if (cond) {
                M.sprm[13] = bits(c, 11, 4);
                return bits(c, 7, 8);
            }
            return 0;
        default: return 0;
        }
    case 1:
        if (bits(c, 60, 1)) {
            return jump_ins(c, if_v2(c), l) ? -1 : 0;
        }
        return link_ins(c, if_v1(c), l) ? -1 : 0;
    case 2:
        return system_set(c, if_v2(c), l) ? -1 : 0;
    case 3: {
        cond = if_v3(c);
        uint16_t data = reg_or_data(c, bits(c, 60, 1), 31);
        if (cond) {
            set_op(bits(c, 59, 4), bits(c, 35, 4), bits(c, 19, 4), data);
        }
        return bits(c, 51, 4) && link_ins(c, cond, l) ? -1 : 0;
    }
    case 4: {
        uint16_t data = reg_or_data(c, bits(c, 60, 1), 47);
        set_op(bits(c, 59, 4), bits(c, 51, 4), bits(c, 35, 4), data);
        return link_subins(c, if_v4(c), l) ? -1 : 0;
    }
    case 5:
    case 6: {
        cond = if_v4(c);
        uint16_t data = reg_or_data(c, bits(c, 60, 1), 47);
        if (cond) {
            set_op(bits(c, 59, 4), bits(c, 51, 4), bits(c, 35, 4), data);
        }
        return link_subins(c, bits(c, 63, 3) == 6 || cond, l) ? -1 : 0;
    }
    default:
        ESP_LOGW(TAG, "Unknown command type %02x", c[0]);
        return 0;
    }
}

/** Run a command list: true if it ends with a link (*l) */
static bool run(const uint8_t (*cmds)[8], int n, link_t *l)
{
    int i = 0;
    *l = LNK(LinkNoLink);
    for (int total = 0; i < n && total < 10000; total++) {
        int r = eval(cmds[i], l);
        ESP_LOGD(TAG, "  %d: %02x %02x %02x %02x %02x %02x %02x %02x -> %d", i + 1, cmds[i][0], cmds[i][1],
                 cmds[i][2], cmds[i][3], cmds[i][4], cmds[i][5], cmds[i][6], cmds[i][7], r);
        if (r < 0) {
            return true;
        }
        i = r > 0 ? r - 1 : i + 1;
    }
    return false;
}

/* ------------------------------------------------------------------------ */
/* Navigation                                                               */
/* ------------------------------------------------------------------------ */

static dvd_vm_out_t process(link_t l);

static dvd_vm_out_t out(dvd_vm_action_t a)
{
    return (dvd_vm_out_t){.action = a};
}

/** Load a PGC into the buffer the pipeline isn't playing; the VM state then refers to it */
static bool set_pgc(dvd_domain_t dom, int vts, int pgcn)
{
    int target = M.play ^ 1;
    if (dvd_pgc_load(M.disc, dom, vts, pgcn, M.buf[target]) != ESP_OK) {
        ESP_LOGW(TAG, "Can't load PGC %d (domain %d, VTS %d)", pgcn, dom, vts);
        return false;
    }
    M.cur = target;
    M.cell = 0;
    M.pgn = 0;
    if (dom == DVD_DOM_TT) {
        M.sprm[6] = pgcn;
    }
    return true;
}

static dvd_vm_out_t play_post(void)
{
    link_t l;
    if (run((const uint8_t (*)[8])PGC->cmds[PGC->n_pre], PGC->n_post, &l)) {
        return process(l);
    }
    if (PGC->next_pgcn && set_pgc(PGC->domain, PGC->vts, PGC->next_pgcn)) {
        link_t top = LNK(LinkTopPGC);
        return process(top);
    }
    return out(DVD_VM_STOP);
}

static int program_of(int pgc_cell)
{
    int pg = 1;
    while (pg < PGC->n_programs && PGC->program_cell[pg] <= pgc_cell) {
        pg++;
    }
    return pg;
}

static dvd_vm_out_t play_cell(int pgc_cell)
{
    int idx = dvd_cell_index(PGC, pgc_cell);
    if (idx < 0) {
        return play_post();
    }
    M.cell = PGC->cells[idx].pgc_cell;
    M.pgn = program_of(M.cell);
    M.stage = 0;
    if (PGC->domain == DVD_DOM_TT && PGC->n_chapters) {
        M.sprm[7] = dvd_chapter_at(PGC, PGC->cells[idx].start_ms);
    }
    return (dvd_vm_out_t){.action = DVD_VM_PLAY, .cell = idx, .ms = PGC->cells[idx].start_ms};
}

static dvd_vm_out_t play_pg(int pgn)
{
    if (pgn < 1 || pgn > PGC->n_programs) {
        return play_post();
    }
    return play_cell(PGC->program_cell[pgn - 1]);
}

/** Pre commands, then program @p pgn */
static dvd_vm_out_t play_pgc_pg(int pgn)
{
    link_t l;
    if (run((const uint8_t (*)[8])PGC->cmds[0], PGC->n_pre, &l)) {
        return process(l);
    }
    if (!PGC->n_cells) {
        return play_post();
    }
    return play_pg(pgn);
}

static dvd_vm_out_t jump_pgcn(int pgcn)
{
    if (!pgcn || !set_pgc(PGC->domain, PGC->vts, pgcn)) {
        return out(DVD_VM_NONE);
    }
    return play_pgc_pg(1);
}

/** Title @p ttn, chapter @p ptt */
static bool set_tt(int ttn, int ptt, int *pgn)
{
    int vts, pgcn;
    if (dvd_ptt(M.disc, ttn, ptt, &vts, &pgcn, pgn) != ESP_OK || !set_pgc(DVD_DOM_TT, vts, pgcn)) {
        return false;
    }
    M.sprm[4] = ttn;
    M.sprm[5] = M.disc->titles[ttn - 1].vts_ttn;
    M.sprm[7] = ptt;
    return true;
}

static dvd_vm_out_t jump_tt(int ttn, int ptt)
{
    int pgn;
    if (!set_tt(ttn, ptt, &pgn)) {
        return out(DVD_VM_NONE);
    }
    return play_pgc_pg(pgn);
}

static dvd_vm_out_t jump_menu(dvd_domain_t dom, int vts, int menu)
{
    int pgcn;
    if (dvd_menu_pgcn(M.disc, dom, vts, menu, &pgcn) != ESP_OK || !set_pgc(dom, vts, pgcn)) {
        ESP_LOGW(TAG, "No menu %d in %s %d", menu, dom == DVD_DOM_VMGM ? "VMG" : "VTS", vts);
        return out(DVD_VM_NONE);
    }
    return play_pgc_pg(1);
}

static void save_resume(int cell)
{
    if (PGC->domain != DVD_DOM_TT) {
        return;
    }
    M.rsm.valid = true;
    M.rsm.vts = PGC->vts;
    M.rsm.pgcn = PGC->pgcn;
    M.rsm.cell = cell;
    M.rsm.ms = M.pos_ms;
    memcpy(M.rsm.sprm, &M.sprm[4], sizeof(M.rsm.sprm));
    ESP_LOGI(TAG, "Resume point: VTS %d PGC %d %s %d", M.rsm.vts, M.rsm.pgcn, cell ? "cell" : "ms",
             cell ? cell : (int)M.rsm.ms);
}

static dvd_vm_out_t resume(void)
{
    if (!M.rsm.valid || !set_pgc(DVD_DOM_TT, M.rsm.vts, M.rsm.pgcn)) {
        return out(DVD_VM_NONE);
    }
    memcpy(&M.sprm[4], M.rsm.sprm, sizeof(M.rsm.sprm));
    if (M.rsm.cell) {
        return play_cell(M.rsm.cell);
    }
    int idx;
    uint32_t lba;
    dvd_title_seek(PGC, M.rsm.ms, &idx, &lba);
    M.cell = PGC->cells[idx].pgc_cell;
    M.pgn = program_of(M.cell);
    M.stage = 0;
    return (dvd_vm_out_t){.action = DVD_VM_PLAY, .cell = idx, .ms = M.rsm.ms};
}

static void set_button(int n)
{
    if (n) {
        M.sprm[8] = n << 10;
    }
}

static dvd_vm_out_t process(link_t l)
{
    if (++M.depth > MAX_DEPTH) {
        ESP_LOGW(TAG, "Too many links: stop");
        return out(DVD_VM_STOP);
    }
    ESP_LOGI(TAG, "Link %d (%d, %d, %d) from %d/%d/%d cell %d", l.cmd, l.d1, l.d2, l.d3, PGC->domain, PGC->vts,
             PGC->pgcn, M.cell);
    if (l.cmd <= LinkRSM) {
        set_button(l.d1);
    }
    switch (l.cmd) {
    case LinkNoLink: return out(DVD_VM_NONE);
    case LinkTopC: return play_cell(M.cell);
    case LinkNextC: return play_cell(M.cell + 1);
    case LinkPrevC: return play_cell(M.cell > 1 ? M.cell - 1 : 1);
    case LinkTopPG: return play_pg(M.pgn);
    case LinkNextPG: return play_pg(M.pgn + 1);
    case LinkPrevPG: return play_pg(M.pgn > 1 ? M.pgn - 1 : 1);
    case LinkTopPGC: return play_pgc_pg(1);
    case LinkNextPGC: return jump_pgcn(PGC->next_pgcn);
    case LinkPrevPGC: return jump_pgcn(PGC->prev_pgcn);
    case LinkGoUpPGC: return jump_pgcn(PGC->goup_pgcn);
    case LinkTailPGC: return play_post();
    case LinkRSM: return resume();
    case LinkPGCN: return jump_pgcn(l.d1);
    case LinkPTTN: {
        /* as libdvdnav: the chapter's program, without the pre commands (a jump runs them). Running them looped
         * on FIREFLY_D1's title 10, whose pre commands link to its chapter 2 */
        set_button(l.d2);
        int pgn;
        if (PGC->domain != DVD_DOM_TT || !set_tt(M.sprm[4], l.d1, &pgn)) {
            return out(DVD_VM_NONE);
        }
        return play_pg(pgn);
    }
    case LinkPGN: set_button(l.d2); return play_pg(l.d1);
    case LinkCN: set_button(l.d2); return play_cell(l.d1);
    case Exit: return out(DVD_VM_STOP);
    case JumpTT: return jump_tt(l.d1, 1);
    case JumpVTS_TT: return jump_tt(dvd_vts_title(M.disc, PGC->vts, l.d1), 1);
    case JumpVTS_PTT: return jump_tt(dvd_vts_title(M.disc, PGC->vts, l.d1), l.d2);
    case JumpSS_FP:
    case CallSS_FP:
        if (l.cmd == CallSS_FP) {
            save_resume(l.d1);
        }
        return set_pgc(DVD_DOM_FP, 0, 0) ? play_pgc_pg(1) : out(DVD_VM_NONE);
    case JumpSS_VMGM_MENU: return jump_menu(DVD_DOM_VMGM, 0, l.d1);
    case CallSS_VMGM_MENU: save_resume(l.d2); return jump_menu(DVD_DOM_VMGM, 0, l.d1);
    case JumpSS_VTSM: {
        int vts = l.d1 ? l.d1 : PGC->vts;
        if (l.d2) {
            M.sprm[5] = l.d2;
            M.sprm[4] = dvd_vts_title(M.disc, vts, l.d2);
        }
        return jump_menu(DVD_DOM_VTSM, vts, l.d3);
    }
    case CallSS_VTSM: save_resume(l.d2); return jump_menu(DVD_DOM_VTSM, PGC->vts, l.d1);
    case JumpSS_VMGM_PGC:
    case CallSS_VMGM_PGC:
        if (l.cmd == CallSS_VMGM_PGC) {
            save_resume(l.d2);
        }
        return set_pgc(DVD_DOM_VMGM, 0, l.d1) ? play_pgc_pg(1) : out(DVD_VM_NONE);
    default:
        ESP_LOGW(TAG, "Link %d not supported", l.cmd);
        return out(DVD_VM_NONE);
    }
}

/** Entry points: count the links from here, and fall back to the playing PGC if nothing is to be played */
static dvd_vm_out_t finish(dvd_vm_out_t o)
{
    if (o.action != DVD_VM_PLAY && o.action != DVD_VM_STOP && M.cur != M.play && M.buf[M.play]->n_cells) {
        M.cur = M.play; /* e.g. a menu that couldn't be loaded: stay where we are */
    }
    static const char *const names[] = {"none", "play", "still", "stop"};
    ESP_LOGI(TAG, "-> %s (domain %d, VTS %d, PGC %d, cell %d)", names[o.action], PGC->domain, PGC->vts, PGC->pgcn,
             o.cell);
    return o;
}

esp_err_t dvd_vm_reset(dvd_disc_t *disc)
{
    for (int i = 0; i < 2; i++) {
        if (!M.buf[i]) {
            M.buf[i] = heap_caps_calloc(1, sizeof(dvd_pgc_t), MALLOC_CAP_SPIRAM);
            if (!M.buf[i]) {
                return ESP_ERR_NO_MEM;
            }
        }
        memset(M.buf[i], 0, sizeof(dvd_pgc_t));
    }
    M.disc = disc;
    M.cur = M.play = 0;
    memset(M.gprm, 0, sizeof(M.gprm));
    memset(M.gprm_counter, 0, sizeof(M.gprm_counter));
    memset(M.sprm, 0, sizeof(M.sprm));
    M.sprm[0] = 'e' << 8 | 'n';   /* menu language */
    M.sprm[1] = 15;               /* audio stream: none chosen */
    M.sprm[2] = 62;               /* subpicture stream: none, off */
    M.sprm[3] = 1;                /* angle */
    M.sprm[4] = 1;
    M.sprm[5] = 1;
    M.sprm[7] = 1;
    M.sprm[8] = 1 << 10;          /* highlighted button */
    M.sprm[12] = 'U' << 8 | 'S';  /* parental country */
    M.sprm[13] = 15;              /* parental level */
    M.sprm[14] = 0x0C00;          /* 16:9 display */
    M.sprm[15] = 0x7CFC;          /* audio capabilities */
    M.sprm[16] = 'e' << 8 | 'n';
    M.sprm[18] = 'e' << 8 | 'n';
    M.sprm[20] = 1;               /* region */
    M.rsm.valid = false;
    M.cell = M.pgn = M.stage = 0;
    return ESP_OK;
}

const dvd_pgc_t *dvd_vm_pgc(void)
{
    return M.buf[M.cur];
}

void dvd_vm_commit(void)
{
    M.play = M.cur;
}

void dvd_vm_started(void)
{
    M.stage = 0;
}

void dvd_vm_set_position(uint32_t ms)
{
    M.pos_ms = ms;
}

dvd_vm_out_t dvd_vm_first_play(void)
{
    M.depth = 0;
    if (set_pgc(DVD_DOM_FP, 0, 0)) {
        return finish(play_pgc_pg(1));
    }
    /* no first play PGC: the title menu, or title 1 */
    dvd_vm_out_t o = jump_menu(DVD_DOM_VMGM, 0, DVD_MENU_TITLE);
    return finish(o.action == DVD_VM_NONE ? dvd_vm_title(1, 1) : o);
}

dvd_vm_out_t dvd_vm_title(int title, int chapter)
{
    M.depth = 0;
    int pgn;
    if (!set_tt(title, chapter, &pgn)) {
        return finish(out(DVD_VM_NONE));
    }
    return finish(play_pg(pgn));
}

dvd_vm_out_t dvd_vm_menu(int menu)
{
    M.depth = 0;
    if (PGC->domain == DVD_DOM_TT) {
        save_resume(0);
    }
    dvd_vm_out_t o = out(DVD_VM_NONE);
    int vts = PGC->vts ? PGC->vts : M.sprm[4] >= 1 && M.sprm[4] <= M.disc->n_titles ?
              M.disc->titles[M.sprm[4] - 1].vts : 0;
    if (menu != DVD_MENU_TITLE && vts) {
        o = jump_menu(DVD_DOM_VTSM, vts, menu);
    }
    if (o.action == DVD_VM_NONE) {
        o = jump_menu(DVD_DOM_VMGM, 0, DVD_MENU_TITLE);
    }
    return finish(o);
}

dvd_vm_out_t dvd_vm_resume(void)
{
    M.depth = 0;
    return finish(resume());
}

bool dvd_vm_can_resume(void)
{
    return M.rsm.valid;
}

dvd_vm_out_t dvd_vm_button(const uint8_t cmd[8])
{
    M.depth = 0;
    link_t l;
    if (!run((const uint8_t (*)[8])cmd, 1, &l)) {
        return finish(out(DVD_VM_NONE));
    }
    return finish(process(l));
}

dvd_vm_out_t dvd_vm_cell_end(int idx)
{
    M.depth = 0;
    if (idx < 0 || idx >= PGC->n_cells) {
        return finish(play_post());
    }
    const dvd_cell_t *c = &PGC->cells[idx];
    M.cell = c->pgc_cell;
    if (M.stage == 0) {
        M.stage = 1;
        if (c->still) {
            return finish((dvd_vm_out_t){.action = DVD_VM_STILL, .cell = idx, .still = c->still});
        }
    }
    if (M.stage == 1) {
        M.stage = 2;
        link_t l;
        if (c->cmd && c->cmd <= PGC->n_cell &&
            run((const uint8_t (*)[8])PGC->cmds[PGC->n_pre + PGC->n_post + c->cmd - 1], 1, &l)) {
            return finish(process(l));
        }
        if (idx + 1 < PGC->n_cells) {
            return finish(play_cell(PGC->cells[idx + 1].pgc_cell));
        }
    }
    if (M.stage == 2) {
        M.stage = 3;
        if (PGC->still) {
            return finish((dvd_vm_out_t){.action = DVD_VM_STILL, .cell = idx, .still = PGC->still});
        }
    }
    return finish(play_post());
}

int dvd_vm_hl_button(void)
{
    return M.sprm[8] >> 10;
}

void dvd_vm_set_hl_button(int n)
{
    M.sprm[8] = n << 10;
}

int dvd_vm_audio_stream(void)
{
    return M.sprm[1];
}

bool dvd_vm_in_menu(void)
{
    return M.buf[M.play] && M.buf[M.play]->domain != DVD_DOM_TT;
}

int dvd_vm_state_json(char *o, size_t cap)
{
    static const char *const dom[] = {"FP", "VMGM", "VTSM", "TT"};
    const dvd_pgc_t *p = M.buf[M.play];
    if (!p) {
        return snprintf(o, cap, "null");
    }
    int n = snprintf(o, cap, "{\"domain\":\"%s\",\"vts\":%u,\"pgcn\":%u,\"title\":%d,\"cell\":%d,\"pgn\":%d,"
                     "\"button\":%d,\"resume\":%s,\"gprm\":[", dom[p->domain], p->vts, p->pgcn, p->title, M.cell,
                     M.pgn, M.sprm[8] >> 10, M.rsm.valid ? "true" : "false");
    for (int i = 0; i < 16 && n < (int)cap; i++) {
        n += snprintf(o + n, cap - n, "%s%u", i ? "," : "", get_gprm(i));
    }
    n += snprintf(o + n, cap - n, "],\"sprm\":[");
    for (int i = 0; i < 24 && n < (int)cap; i++) {
        n += snprintf(o + n, cap - n, "%s%u", i ? "," : "", M.sprm[i]);
    }
    n += snprintf(o + n, cap - n, "]}");
    return n;
}
