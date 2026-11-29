/*
 * USB CD player: USB optical drive + I2S audio + LVGL display. Boards: LilyGO T-Display S3 (PCM5102 DAC),
 * Guition JC1060P470-V2 (ESP32-P4, 7" touch screen, on-board ES8311). Board specifics live in components/<board>.
 *
 * - Detects an optical drive on the USB Host port, waits for an audio CD
 * - Reads TOC and CD-TEXT, starts playing (autoplay setting), streams CD-DA to the I2S DAC (player.c)
 * - Shows track info / transport state on the display (ui.c)
 * - Controlled via serial commands on the console (type 'h' for help), the web UI, and the touch screen
 *   where there is one
 * - Wi-Fi with firmware update over HTTP (net.c, ota.c, tools/ota.py); LittleFS at /data (storage.c)
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "esp_log.h"
#include "driver/uart.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "nvs_flash.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "usb/usb_host.h"
#include "usb/atapi_host.h"
#include "player.h"
#include "audio_out.h"
#include "board.h"
#if BOARD_HAS_DISPLAY
#include "ui.h"
#endif
#include "net.h"
#include "ota.h"
#include "storage.h"
#include "app.h"
#include "meta.h"
#include "auth.h"
#include "disc_fs.h"
#if HAVE_DVD_VIDEO
#include "video.h"
#endif

static const char *TAG = "cd";

#define TRANSPORT_FAILURES_HUNG 2 /* consecutive polls failing at the USB/BOT level (each ~10 s): drive hung */

typedef enum {
    APP_DEVICE_CONNECTED,
    APP_DEVICE_DISCONNECTED,
    APP_EJECT_TOGGLE,
} app_msg_id_t;

typedef struct {
    app_msg_id_t id;
    union {
        uint8_t address;
        atapi_host_device_handle_t handle;
    };
} app_msg_t;

static QueueHandle_t s_queue;

/* ------------------------------------------------------------------------ */
/* USB                                                                      */
/* ------------------------------------------------------------------------ */

static void atapi_event_cb(const atapi_host_event_t *event, void *arg)
{
    app_msg_t msg;
    if (event->event == ATAPI_DEVICE_CONNECTED) {
        msg.id = APP_DEVICE_CONNECTED;
        msg.address = event->device.address;
    } else {
        msg.id = APP_DEVICE_DISCONNECTED;
        msg.handle = event->device.handle;
    }
    xQueueSend(s_queue, &msg, portMAX_DELAY);
}

static void usb_lib_task(void *arg)
{
    const usb_host_config_t host_config = {.intr_flags = ESP_INTR_FLAG_LOWMED};
    ESP_ERROR_CHECK(usb_host_install(&host_config));

    const atapi_host_driver_config_t atapi_config = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = tskNO_AFFINITY,
        .callback = atapi_event_cb,
    };
    ESP_ERROR_CHECK(atapi_host_install(&atapi_config));

    while (true) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Input: serial commands                                                   */
/* ------------------------------------------------------------------------ */

void app_eject_toggle(void)
{
    app_msg_t msg = {.id = APP_EJECT_TOGGLE};
    xQueueSend(s_queue, &msg, 0);
}

static const char *state_name(player_state_t s)
{
    static const char *names[] = {"no disc", "stopped", "playing", "paused"};
    return names[s];
}

static void print_status(void)
{
    player_status_t st;
    player_get_status(&st);
    uint32_t pos = st.track_pos / ATAPI_CD_FRAMES_PER_SECOND, len = st.track_len / ATAPI_CD_FRAMES_PER_SECOND;
    printf("STATUS state=%s track=%d/%d pos=%02"PRIu32":%02"PRIu32"/%02"PRIu32":%02"PRIu32" vol=%d buf=%d%%(%"PRIu32"ms) "
           "underruns=%"PRIu32" read_errors=%"PRIu32"%s title=\"%s\"%s%s\n",
           state_name(st.state), st.track, st.num_tracks, pos / 60, pos % 60, len / 60, len % 60, player_volume_display(st.volume),
           st.buffer_pct, st.buffer_ms, st.underruns, st.read_errors, st.deemphasis ? " deemph" : "",
           st.state == PLAYER_NO_DISC ? st.message : st.title,
           st.performer[0] ? " by " : "", st.performer);
}

static void print_help(void)
{
    printf("Commands: p=play/pause s=stop n=next b=previous f/r=+/-10s +/-=volume e=eject/load\n"
           "          <number><Enter>=play track, i=status, h=help\n"
           "          a=check I2S pins, t=1 kHz test tone (3 s)\n"
           "          w=network/firmware info, W=set Wi-Fi credentials, M=look up album info online again\n"
           "          P=clear the web UI admin password, E=force de-emphasis on/off (test)\n"
           "          m=memory: heap and task stacks\n");
}

/** Heap summary and every task's stack: where it lives and how much of it was never used */
/* 'D': DMA-capable internal RAM in detail (the USB host, Ethernet and ESP-Hosted need it; it fragments): IDF's
 * per-region summary, then the used blocks grouped by size (many of one size point at their owner) and the free
 * blocks. Collected during the walk, printed after it (no printing or allocation in the callback). */
#define DMA_SIZES 48
static struct {
    uint32_t size[DMA_SIZES], count[DMA_SIZES];
    int n_sizes;
    uint32_t free_size[DMA_SIZES];
    int n_free;
    uint32_t used_total, other;
} s_dma;

static bool dma_walk_cb(walker_heap_into_t heap, walker_block_info_t b, void *arg)
{
    if (!b.used) {
        if (s_dma.n_free < DMA_SIZES) {
            s_dma.free_size[s_dma.n_free++] = b.size;
        }
        return true;
    }
    s_dma.used_total += b.size;
    for (int i = 0; i < s_dma.n_sizes; i++) {
        if (s_dma.size[i] == b.size) {
            s_dma.count[i]++;
            return true;
        }
    }
    if (s_dma.n_sizes < DMA_SIZES) {
        s_dma.size[s_dma.n_sizes] = b.size;
        s_dma.count[s_dma.n_sizes++] = 1;
    } else {
        s_dma.other += b.size;
    }
    return true;
}

static void print_dma(void)
{
    heap_caps_print_heap_info(MALLOC_CAP_DMA);
    memset(&s_dma, 0, sizeof(s_dma));
    heap_caps_walk(MALLOC_CAP_DMA, dma_walk_cb, NULL);
    printf("DMA used %u bytes in blocks by size (size x count = total), largest totals first:\n",
           (unsigned)s_dma.used_total);
    for (int k = 0; k < s_dma.n_sizes; k++) { /* selection by total, printed largest first */
        int best = -1;
        for (int i = 0; i < s_dma.n_sizes; i++) {
            if (s_dma.count[i] && (best < 0 || s_dma.size[i] * s_dma.count[i] > s_dma.size[best] * s_dma.count[best])) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        printf("  %6u x %3u = %6u\n", (unsigned)s_dma.size[best], (unsigned)s_dma.count[best],
               (unsigned)(s_dma.size[best] * s_dma.count[best]));
        s_dma.count[best] = 0;
    }
    if (s_dma.other) {
        printf("  other sizes: %u\n", (unsigned)s_dma.other);
    }
    printf("DMA free blocks:");
    for (int i = 0; i < s_dma.n_free; i++) {
        printf(" %u", (unsigned)s_dma.free_size[i]);
    }
    printf("\n");
}

static void print_memory(void)
{
    printf("HEAP internal free=%u min=%u largest=%u, dma free=%u largest=%u, psram free=%u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    UBaseType_t cap = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = heap_caps_malloc(cap * sizeof(*ts), MALLOC_CAP_SPIRAM);
    if (!ts) {
        return;
    }
    UBaseType_t n = uxTaskGetSystemState(ts, cap, NULL);
    printf("TASKS %u (stack free = bytes never used)\n", (unsigned)n);
    for (UBaseType_t i = 0; i < n; i++) {
        printf("  %-16s prio %2u  stack %-8s free %5u\n", ts[i].pcTaskName, (unsigned)ts[i].uxCurrentPriority,
               esp_ptr_external_ram(ts[i].pxStackBase) ? "PSRAM" : "internal",
               (unsigned)ts[i].usStackHighWaterMark);
    }
    free(ts);
}

/* Console input: the console UART, or the USB-Serial-JTAG port (ESP32-P4 board) */
static void console_input_init(void)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver(); /* printf() through the driver too, so output and input don't collide */
#else
    const uart_port_t port = CONFIG_ESP_CONSOLE_UART_NUM;
    ESP_ERROR_CHECK(uart_driver_install(port, 256, 0, 0, NULL, 0));
#if CONFIG_ESP_CONSOLE_UART_CUSTOM /* the default console UART keeps the pins the ROM set up */
    uart_set_pin(port, CONFIG_ESP_CONSOLE_UART_TX_GPIO, CONFIG_ESP_CONSOLE_UART_RX_GPIO,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
#endif
#endif
}

/** Blocking read of one character */
static uint8_t console_getc(void)
{
    uint8_t ch;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    while (usb_serial_jtag_read_bytes(&ch, 1, portMAX_DELAY) != 1) {
    }
#else
    while (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &ch, 1, portMAX_DELAY) != 1) {
    }
#endif
    return ch;
}

/**
 * Read a line with echo (Enter terminates; a LF right after CR is skipped, so CRLF terminals work).
 * @param mask echo '*' instead of the characters
 */
static void read_line(char *buf, size_t size, bool mask)
{
    static bool last_cr;
    size_t len = 0;
    while (true) {
        uint8_t ch = console_getc();
        if (ch == '\n' && last_cr) {
            last_cr = false;
            continue;
        }
        last_cr = ch == '\r';
        if (ch == '\r' || ch == '\n') {
            break;
        }
        if ((ch == '\b' || ch == 0x7f) && len > 0) {
            len--;
            printf("\b \b");
        } else if (ch >= 0x20 && ch < 0x7f && len < size - 1) {
            buf[len++] = ch;
            putchar(mask ? '*' : ch);
        }
        fflush(stdout);
    }
    buf[len] = '\0';
    printf("\n");
}

static void configure_wifi(void)
{
    char ssid[33], pass[65];
    printf("Wi-Fi SSID (empty = clear): ");
    fflush(stdout);
    read_line(ssid, sizeof(ssid), false);
    pass[0] = '\0';
    if (ssid[0]) {
        printf("Password (empty = open network): ");
        fflush(stdout);
        read_line(pass, sizeof(pass), true);
    }
    esp_err_t err = net_set_credentials(ssid, pass);
    if (err != ESP_OK) {
        printf("Saving Wi-Fi credentials failed: %s\n", esp_err_to_name(err));
    }
}

/** Simple command interface on the console, so the player can be driven without buttons */
static void console_task(void *arg)
{
    console_input_init();
    print_help();

    int number = -1;
    while (true) {
        uint8_t ch = console_getc();
        if (isdigit(ch)) {
            number = (number < 0 ? 0 : number * 10) + (ch - '0');
            continue;
        }
        switch (ch) {
        case '\r':
        case '\n':
            if (number > 0) {
                player_command(PLAYER_CMD_TRACK, number);
            }
            break;
        case 'p': player_command(PLAYER_CMD_PLAY_PAUSE, 0); break;
        case 's': player_command(PLAYER_CMD_STOP, 0); break;
        case 'n': player_command(PLAYER_CMD_NEXT, 0); break;
        case 'b': player_command(PLAYER_CMD_PREV, 0); break;
        case 'f': player_command(PLAYER_CMD_SEEK_REL, 10); break;
        case 'r': player_command(PLAYER_CMD_SEEK_REL, -10); break;
        case '+': player_command(PLAYER_CMD_VOLUME_REL, PLAYER_VOLUME_STEP); break;
        case '-': player_command(PLAYER_CMD_VOLUME_REL, -PLAYER_VOLUME_STEP); break;
        case 'e': app_eject_toggle(); break;
        case 'a': audio_out_check_pins(); break;
        case 't': {
            player_status_t st;
            player_get_status(&st);
            if (st.state == PLAYER_PLAYING) {
                player_command(PLAYER_CMD_PAUSE, 0); /* don't write to I2S from two tasks */
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            printf("Test tone 1 kHz, 3 s\n");
            audio_out_test_tone(1000, 3000);
            break;
        }
        case 'i': break;
        case 'w': net_print_info(); meta_print_info(); number = -1; continue;
        case 'M': meta_refresh(); number = -1; continue;
        case 'm': print_memory(); number = -1; continue;
        case 'D': print_dma(); number = -1; continue;
        case 'E': player_force_deemphasis(!player_deemphasis_forced()); break;
        case 'P':
            printf("Admin password %s\n", auth_set_password("") == ESP_OK ? "cleared" : "NOT cleared (NVS error)");
            number = -1;
            continue;
        case 'W': configure_wifi(); number = -1; continue;
        case 'h': print_help(); break;
        default:
            number = -1; /* unknown character: discard a partially typed track number */
            continue;
        }
        number = -1;
        vTaskDelay(pdMS_TO_TICKS(50)); /* let the player apply the command */
        print_status();
    }
}

/* ------------------------------------------------------------------------ */
/* Disc handling                                                            */
/* ------------------------------------------------------------------------ */

static void lba_to_msf(uint32_t lba, int *m, int *s, int *f)
{
    *f = lba % ATAPI_CD_FRAMES_PER_SECOND;
    *s = (lba / ATAPI_CD_FRAMES_PER_SECOND) % 60;
    *m = lba / ATAPI_CD_FRAMES_PER_SECOND / 60;
}

static const char *cdtext_get(const atapi_cd_text_t *cdt, atapi_cd_text_field_t field, int track)
{
    return (cdt && track >= 0 && track <= ATAPI_MAX_TRACKS) ? cdt->text[field][track] : NULL;
}

static void print_toc(const atapi_toc_t *toc, const atapi_cd_text_t *cdt)
{
    int m, s, f;
    lba_to_msf(toc->leadout_lba, &m, &s, &f);
    printf("\n");
    const char *album = cdtext_get(cdt, ATAPI_CDTEXT_TITLE, 0);
    const char *artist = cdtext_get(cdt, ATAPI_CDTEXT_PERFORMER, 0);
    if (album || artist) {
        printf("Album:  %s\nArtist: %s\n", album ? album : "-", artist ? artist : "-");
    }
    const char *upc = cdtext_get(cdt, ATAPI_CDTEXT_UPC_ISRC, 0);
    if (upc) {
        printf("UPC/EAN: %s\n", upc);
    }
    printf("TOC: tracks %d-%d, total %02d:%02d.%02d (%"PRIu32" sectors), %d session%s%s\n",
           toc->first_track, toc->last_track, m, s, f, toc->leadout_lba, toc->num_sessions,
           toc->num_sessions == 1 ? "" : "s", cdt ? "" : ", no CD-TEXT");
    printf(" #   type   start LBA   length\n");
    for (int i = 0; i < toc->num_tracks; i++) {
        const atapi_toc_entry_t *t = &toc->tracks[i];
        lba_to_msf(atapi_toc_track_length(toc, i), &m, &s, &f);
        printf("%2d   %-5s %10"PRIu32"   %02d:%02d.%02d", t->number,
               atapi_toc_entry_is_data(t) ? "data" : "audio", t->lba, m, s, f);
        const char *title = cdtext_get(cdt, ATAPI_CDTEXT_TITLE, t->number);
        const char *perf = cdtext_get(cdt, ATAPI_CDTEXT_PERFORMER, t->number);
        if (title) {
            printf("   %s", title);
        }
        if (perf && (!artist || strcmp(perf, artist) != 0)) {
            printf(" - %s", perf);
        }
        if (atapi_toc_entry_has_preemphasis(t)) {
            printf("  (pre-emphasis)");
        }
        printf("\n");
    }
    printf("\n");
}

static atapi_toc_t s_toc; /* ~1 KB, also used by same_disc() */
static uint32_t s_toc_sig; /* toc_signature() of the loaded disc */

/** FNV-1a over the TOC's layout: tells whether a "media changed" event really brought another disc */
static uint32_t toc_signature(const atapi_toc_t *toc)
{
    uint32_t h = 2166136261u;
    uint32_t v[3] = {toc->leadout_lba, toc->num_tracks, toc->num_sessions};
    for (int i = -1; i < toc->num_tracks; i++) {
        if (i >= 0) {
            const atapi_toc_entry_t *t = &toc->tracks[i];
            v[0] = t->lba;
            v[1] = t->end_lba;
            v[2] = (uint32_t)t->number << 8 | t->control;
        }
        const uint8_t *p = (const uint8_t *)v;
        for (size_t k = 0; k < sizeof(v); k++) {
            h = (h ^ p[k]) * 16777619u;
        }
    }
    return h;
}

/**
 * After a "new media" / "media changed" event with a disc loaded: is it still the same disc? Some drives
 * (TSSTcorp SH-S182M) report a second new-media event right after the disc was read, and reloading it made
 * the UI flash back to the CD screen. A real swap goes through an open tray (seen as no medium), so an
 * identical TOC means the same disc.
 */
static bool same_disc(atapi_host_device_handle_t dev)
{
    if (atapi_host_read_toc(dev, &s_toc) != ESP_OK) {
        return false;
    }
    return toc_signature(&s_toc) == s_toc_sig;
}

static bool load_disc(atapi_host_device_handle_t dev)
{
    player_set_message("Reading disc...");
    esp_err_t err = atapi_host_read_toc(dev, &s_toc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "READ TOC failed: %s (0x%x)", esp_err_to_name(err), err);
        player_set_message("Cannot read disc");
        return false;
    }
    s_toc_sig = toc_signature(&s_toc);

    atapi_cd_text_t *cdtext = calloc(1, sizeof(*cdtext));
    err = cdtext ? atapi_host_read_cd_text(dev, cdtext) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        if (err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "READ CD-TEXT failed: %s (0x%x)", esp_err_to_name(err), err);
        }
        free(cdtext);
        cdtext = NULL;
    }
    print_toc(&s_toc, cdtext);

    bool has_audio = false, has_data = false;
    for (int i = 0; i < s_toc.num_tracks; i++) {
        has_audio |= !atapi_toc_entry_is_data(&s_toc.tracks[i]);
        has_data |= atapi_toc_entry_is_data(&s_toc.tracks[i]);
    }
    if (has_data) {
        disc_fs_mount(dev); /* data disc, or the data session of an Enhanced CD */
#if HAVE_DVD_VIDEO
        video_disc_mounted(); /* DVD-Video: reads the title list */
#endif
    }
    if (!has_audio) {
        /* Data-only disc: nothing to play, no metadata lookup. The player stays without a disc (so the UI shows
         * the message), but the disc counts as loaded: it isn't re-read on every poll, and eject still works. */
        ESP_LOGI(TAG, "No audio tracks on this disc");
        if (cdtext) {
            atapi_cd_text_free(cdtext);
            free(cdtext);
        }
        player_set_message("No audio tracks");
        return true;
    }

    bool has_cdtext = cdtext != NULL;
    player_load_disc(&s_toc, cdtext); /* player owns cdtext now; also sets the read speed */
    meta_disc_loaded(&s_toc, has_cdtext); /* cached / online album info and cover */
    if (player_get_autoplay()) { /* start as soon as a disc is loaded (inserted, or present at boot) */
        player_command(PLAYER_CMD_PLAY, 0);
        ESP_LOGI(TAG, "Autoplay");
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* Drive state (main task only)                                             */
/* ------------------------------------------------------------------------ */

#define MSG_DRIVE_HUNG "Drive not responding - power-cycle it"

static struct {
    atapi_host_device_handle_t dev;
    bool disc_loaded;
    bool tray_open;
    bool locked;              /* PREVENT MEDIUM REMOVAL active (only with GESN, so the button still works) */
    int gesn;                 /* GET EVENT STATUS NOTIFICATION: -1 unknown, 0 not supported, 1 supported */
    esp_err_t last_state;
    int transport_failures;   /* consecutive polls that failed at the USB/BOT level */
} D;

static void unload(void)
{
    player_unload_disc();
    meta_disc_unloaded();
#if HAVE_DVD_VIDEO
    video_stop_wait(); /* the video reader holds the file system */
#endif
    disc_fs_unmount();
    D.disc_loaded = false;
}

static void unlock_tray(void)
{
    if (D.locked) {
        atapi_host_prevent_removal(D.dev, false);
        D.locked = false;
    }
}

static void eject_toggle(void)
{
    D.tray_open = !D.tray_open;
    ESP_LOGI(TAG, "%s tray", D.tray_open ? "Ejecting" : "Loading");
    if (D.tray_open) {
        unload();
        unlock_tray();
        player_set_message("Ejecting...");
    } else {
        player_set_message("Loading...");
    }
    esp_err_t err = D.tray_open ? atapi_host_eject(D.dev) : atapi_host_load(D.dev);
    if (err != ESP_OK) {
        atapi_sense_t sense;
        atapi_host_get_last_sense(D.dev, &sense);
        ESP_LOGW(TAG, "Tray command failed: %s (0x%x), sense %X/%02X/%02X (%s)", esp_err_to_name(err), err,
                 sense.key, sense.asc, sense.ascq, atapi_sense_to_str(&sense));
    }
    D.last_state = ESP_FAIL; /* refresh the message on the next poll */
}

/**
 * Disc state for the 1 s poll. With GESN (media event status), a loaded disc costs one short command and the
 * drive isn't disturbed; it also reports the tray state and eject button presses. Without GESN: TEST UNIT READY.
 * @return ESP_OK (disc ready / still loaded), ESP_ERR_ATAPI_NO_MEDIUM, ESP_ERR_ATAPI_NOT_READY or an error
 */
static esp_err_t poll_drive(bool *eject_request, bool *media_changed)
{
    if (D.gesn != 0) {
        atapi_media_status_t ms;
        esp_err_t err = atapi_host_get_media_status(D.dev, &ms);
        if (err == ESP_OK) {
            if (D.gesn < 0) {
                ESP_LOGI(TAG, "Drive reports media events (GESN): tray state, eject button");
                D.gesn = 1;
            }
            D.tray_open = ms.tray_open;
            *eject_request = ms.event == ATAPI_MEDIA_EVENT_EJECT_REQUEST;
            *media_changed = ms.event == ATAPI_MEDIA_EVENT_NEW_MEDIA || ms.event == ATAPI_MEDIA_EVENT_MEDIA_CHANGED;
            if (!ms.media_present) {
                return ESP_ERR_ATAPI_NO_MEDIUM;
            }
            if (D.disc_loaded && !*media_changed) {
                return ESP_OK; /* still there; no TEST UNIT READY needed (also fine while spun down) */
            }
            return atapi_host_wait_ready(D.dev, 1000); /* present: readable yet? */
        }
        if (err == ESP_ERR_ATAPI_TRANSPORT || err == ESP_ERR_INVALID_STATE) {
            return err;
        }
        if (D.gesn < 0) {
            ESP_LOGI(TAG, "No media events (GESN: %s), polling TEST UNIT READY", esp_err_to_name(err));
        }
        D.gesn = 0;
    }
    esp_err_t state = atapi_host_wait_ready(D.dev, 1000);
    if (state == ESP_ERR_ATAPI_NOT_READY && D.disc_loaded && player_is_spun_down()) {
        return ESP_OK; /* motor stopped for power saving, the disc is still there */
    }
    return state;
}

/* ------------------------------------------------------------------------ */

void app_main(void)
{
    s_queue = xQueueCreate(8, sizeof(app_msg_t));
    assert(s_queue);

    /* NVS holds the persistent settings (volume) */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erasing (%s), settings are reset", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ota_log_boot_info();
#if HAVE_DVD_VIDEO
    video_init(); /* first: its tasks' stacks need DMA-capable internal RAM, which fragments later */
#endif
    storage_init(); /* not fatal: the player works without the cache */

    ESP_ERROR_CHECK(player_init());
    ESP_ERROR_CHECK(meta_init());
#if BOARD_HAS_DISPLAY
    ESP_ERROR_CHECK(ui_init());
#endif
    /* After the UI, so the LVGL DMA buffers get internal RAM first. Not fatal: the player works offline */
    auth_init();
    err = net_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi init failed: %s", esp_err_to_name(err));
    }
    /* Stack in PSRAM: saves internal RAM. Only allowed for tasks that never write to flash (NVS, LittleFS, OTA):
     * the cache is disabled during a flash write. */
    xTaskCreateWithCaps(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL, MALLOC_CAP_SPIRAM);
    xTaskCreate(console_task, "console", 4096, NULL, 3, NULL);

    ESP_LOGI(TAG, "Waiting for USB optical drive...");

    while (true) {
        app_msg_t msg;
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(1000)) == pdTRUE) {
            switch (msg.id) {
            case APP_DEVICE_CONNECTED: {
                if (D.dev) {
                    ESP_LOGW(TAG, "Only one drive supported, ignoring device %d", msg.address);
                    break;
                }
                player_set_message("Drive found...");
                atapi_host_device_handle_t dev;
                esp_err_t err = atapi_host_install_device(msg.address, &dev);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Device %d is not a usable optical drive: %s", msg.address, esp_err_to_name(err));
                    /* NOT_SUPPORTED: not a BOT CD/DVD device. Otherwise INQUIRY never got an answer: hung drive */
                    player_set_message(err == ESP_ERR_NOT_SUPPORTED ? "Unsupported USB device" : MSG_DRIVE_HUNG);
                    break;
                }
                atapi_host_device_info_t info;
                atapi_host_get_device_info(dev, &info);
                ESP_LOGI(TAG, "Optical drive connected: %s %s (rev %s), VID 0x%04x PID 0x%04x",
                         info.vendor, info.product, info.revision, info.vid, info.pid);
                memset(&D, 0, sizeof(D));
                D.dev = dev;
                D.gesn = -1;
                D.last_state = ESP_FAIL;
                player_set_device(dev);
                break;
            }
            case APP_DEVICE_DISCONNECTED:
                if (D.dev && msg.handle == D.dev) {
                    ESP_LOGI(TAG, "Optical drive disconnected");
                    unload();
                    player_set_device(NULL);
                    atapi_host_uninstall_device(D.dev);
                    D.dev = NULL;
                    player_set_message("Waiting for drive");
                }
                break;
            case APP_EJECT_TOGGLE:
                if (D.dev) {
                    eject_toggle();
                }
                break;
            }
            continue;
        }

        /* Periodic disc presence polling */
        if (!D.dev) {
            continue;
        }
        bool eject_request = false, media_changed = false;
        esp_err_t state = poll_drive(&eject_request, &media_changed);

        /* A hung drive: the bridge takes commands but never answers, BOT reset recovery doesn't help, and
         * neither does a USB bus reset (tested: root port power cycle / ESP reboot re-enumerate the bridge,
         * the drive behind it stays hung). Only cutting the drive's power helps; VBUS isn't switchable on
         * the boards so far, so tell the user. */
        D.transport_failures = state == ESP_ERR_ATAPI_TRANSPORT ? D.transport_failures + 1 : 0;
        if (D.transport_failures == TRANSPORT_FAILURES_HUNG) {
            ESP_LOGE(TAG, "Drive not responding (%d failed polls); it needs a power cycle", D.transport_failures);
            player_set_message(MSG_DRIVE_HUNG);
        }
        if (eject_request && !D.tray_open) {
            ESP_LOGI(TAG, "Eject button pressed");
            eject_toggle();
            continue;
        }
        if (media_changed && D.disc_loaded && state == ESP_OK && same_disc(D.dev)) {
            ESP_LOGI(TAG, "Media event, same disc: kept loaded");
            media_changed = false;
        }
        if (media_changed && D.disc_loaded) {
            ESP_LOGI(TAG, "Disc changed");
            unload();
        }
        if (state != D.last_state) {
            if (state == ESP_ERR_ATAPI_NO_MEDIUM) {
                atapi_sense_t s;
                atapi_host_get_last_sense(D.dev, &s);
                /* With GESN, poll_drive() already knows the tray state. Otherwise the sense says it: ASCQ 01 = tray
                 * closed, 02 = open. Some drives (JLMS XJ-HD165H) only report the generic 3A/00: then keep the
                 * tracked state (otherwise eject would never close the tray again). */
                if (D.gesn <= 0 && (s.ascq == 0x01 || s.ascq == 0x02)) {
                    D.tray_open = s.ascq == 0x02;
                }
                ESP_LOGI(TAG, "No disc, tray %s", D.tray_open ? "open" : "closed");
                player_set_message(D.tray_open ? "Tray open" : "No disc");
            } else if (state == ESP_ERR_ATAPI_NOT_READY) {
                ESP_LOGI(TAG, "Disc becoming ready...");
                player_set_message("Loading...");
            } else if (state != ESP_OK) {
                ESP_LOGW(TAG, "Drive state: %s (0x%x)", esp_err_to_name(state), state);
                if (D.transport_failures < TRANSPORT_FAILURES_HUNG) {
                    player_set_message("Drive error");
                }
            }
            D.last_state = state;
        }
        if (state == ESP_OK && !D.disc_loaded) {
            D.tray_open = false;
            ESP_LOGI(TAG, "Disc ready");
            D.disc_loaded = load_disc(D.dev);
            if (D.disc_loaded && D.gesn > 0) {
                /* The eject button now only reports an eject request (GESN), so playback stops cleanly first */
                D.locked = atapi_host_prevent_removal(D.dev, true) == ESP_OK;
                ESP_LOGI(TAG, "Tray %slocked while the disc is loaded", D.locked ? "" : "NOT ");
            }
        } else if (state != ESP_OK && D.disc_loaded) {
            ESP_LOGI(TAG, "Disc removed");
            unload();
        }
    }
}
