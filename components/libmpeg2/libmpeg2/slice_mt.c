/*
 * ESP32-P4 (dvd branch): decoding a picture's slices on both cores
 *
 * MPEG-2 slices are independent within a picture: each starts from its start code (its macroblock row) with its
 * predictors reset, and only reads the (complete) reference pictures. The decoder task gives slices to a worker
 * task on the other core while it has fewer than MAX_PENDING waiting, and decodes the rest itself, so the split
 * follows how busy each core is. The worker decodes with its own copy of the decoder state, taken at the first
 * slice it gets in each picture (the picture-level fields; the slice-level ones are reset by every slice). When the
 * picture's slices are over (libmpeg2 meets a start code that is not a slice), mpeg2_slices_sync waits for the
 * worker: the picture is complete before libmpeg2 reports it.
 *
 * Only without a convert hook (it must see the macroblock rows in order): with one, slices are decoded in place.
 * The worker's stack holds the PIE IDCT's scratch data: PSRAM (PIE can't store to LP SRAM, which a plain internal
 * allocation may return; PSRAM is fine and as fast here, and DMA-capable internal RAM is short).
 *
 * Part of libmpeg2 here, GPL-2.0-or-later.
 */

#include <string.h>
#include <inttypes.h>

#include "config.h"
#include "mpeg2.h"
#include "attributes.h"
#include "mpeg2_internal.h"
#undef likely   /* attributes.h's: IDF's headers have their own */
#undef unlikely

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define SLOTS       3
#define SLOT_SIZE   (64 * 1024)  /* a larger slice is decoded in place */
#define PAD         16           /* zeros after the slice: the bit reader reads ahead */
#define MAX_PENDING 2            /* slices given to the worker and not done yet */

typedef struct {
    int code;
    uint8_t * data;
} job_t;

static struct {
    mpeg2_decoder_t * state;     /* the worker's decoder state */
    int copied;                  /* state copied for the current picture */
    QueueHandle_t jobs, free_slots;
    volatile int pending;
    volatile TaskHandle_t waiter;
    uint32_t n_local, n_remote;
    volatile uint64_t us_worker;
} T;

static void worker (void * arg)
{
    job_t j;
    for (;;) {
	xQueueReceive (T.jobs, &j, portMAX_DELAY);
	int64_t t0 = esp_timer_get_time ();
	mpeg2_slice (T.state, j.code, j.data);
	T.us_worker += esp_timer_get_time () - t0;
	xQueueSend (T.free_slots, &j.data, 0);
	if (__atomic_sub_fetch (&T.pending, 1, __ATOMIC_SEQ_CST) == 0) {
	    TaskHandle_t w = T.waiter;
	    if (w)
		xTaskNotifyGive (w);
	}
    }
}

/** The worker's state: a copy of the decoder's, with the pointers into the decoder itself moved into the copy */
static void copy_state (const mpeg2_decoder_t * d)
{
    memcpy (T.state, d, sizeof (*d));
    for (int i = 0; i < 2; i++) {
	const uint8_t * p = (const uint8_t *) d->chroma_quantizer[i];
	if (p >= (const uint8_t *) d && p < (const uint8_t *) (d + 1))
	    T.state->chroma_quantizer[i] =
		(void *) ((uint8_t *) T.state + (p - (const uint8_t *) d));
    }
}

static void dispatch (mpeg2_decoder_t * d, int code, const uint8_t * buf, int len)
{
    uint8_t * slot;
    if (d->convert || len + PAD > SLOT_SIZE || T.pending >= MAX_PENDING ||
	xQueueReceive (T.free_slots, &slot, 0) != pdTRUE) {
	mpeg2_slice (d, code, buf);
	T.n_local++;
	return;
    }
    if (!T.copied) {
	copy_state (d);
	T.copied = 1;
    }
    memcpy (slot, buf, len);
    memset (slot + len, 0, PAD);
    __atomic_add_fetch (&T.pending, 1, __ATOMIC_SEQ_CST);
    job_t j = {code, slot};
    xQueueSend (T.jobs, &j, portMAX_DELAY);
    T.n_remote++;
}

void mpeg2_mt_sync (void)
{
    T.copied = 0; /* the next picture's state is copied again */
    if (!T.pending)
	return;
    T.waiter = xTaskGetCurrentTaskHandle ();
    while (__atomic_load_n (&T.pending, __ATOMIC_SEQ_CST))
	ulTaskNotifyTake (pdTRUE, pdMS_TO_TICKS (10));
    T.waiter = NULL;
}

int mpeg2_mt_init (int core, int priority)
{
    if (T.jobs)
	return 0;
    T.state = heap_caps_aligned_alloc (64, sizeof (mpeg2_decoder_t), MALLOC_CAP_SPIRAM);
    uint8_t * mem = heap_caps_malloc (SLOTS * SLOT_SIZE, MALLOC_CAP_SPIRAM);
    T.jobs = xQueueCreate (SLOTS, sizeof (job_t));
    T.free_slots = xQueueCreate (SLOTS, sizeof (uint8_t *));
    if (!T.state || !mem || !T.jobs || !T.free_slots)
	return -1;
    for (int i = 0; i < SLOTS; i++) {
	uint8_t * p = mem + i * SLOT_SIZE;
	xQueueSend (T.free_slots, &p, 0);
    }
    if (xTaskCreatePinnedToCoreWithCaps (worker, "vdec2", 4096, /* ~0.8 KB used */ NULL, priority, NULL, core,
					 MALLOC_CAP_SPIRAM) != pdPASS)
	return -1;
    return 0;
}

void mpeg2_mt_enable (int on)
{
    mpeg2_mt_sync ();
    mpeg2_slice_dispatch = on ? dispatch : NULL;
    mpeg2_slices_sync = on ? mpeg2_mt_sync : NULL;
}

void mpeg2_mt_stats (uint32_t * local, uint32_t * remote, uint64_t * us_worker)
{
    *local = T.n_local;
    *remote = T.n_remote;
    *us_worker = T.us_worker;
}
