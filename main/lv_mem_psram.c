/*
 * LVGL's memory allocator (LV_STDLIB_CUSTOM, selected for the P4 in sdkconfig.defaults.esp32p4): PSRAM first
 *
 * With the C library's malloc, every LVGL object, style and string (all < 4 KB, CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
 * went to internal RAM, scattered over the DMA-capable part. Building the title list of a DVD with 57 titles took
 * ~600 small blocks (~21 KB) there: what was left was too fragmented for the USB host to re-claim the drive after a
 * disc change. LVGL's objects don't need internal RAM; the display's draw buffers (which the LCD DMA reads) are
 * allocated by esp_lvgl_port with explicit capabilities, not here. The display object itself must stay internal:
 * the DSI interrupt writes to it (also while the cache is off for a flash write), and the panel driver refuses a
 * callback context outside internal RAM. ui.c asks for internal RAM while the display is created
 * (lv_mem_prefer_internal); a reallocation keeps a block in the memory it is in.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include "lvgl.h"
#include "src/stdlib/lv_mem.h"

#if LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM

#include "esp_heap_caps.h"
#include "esp_memory_utils.h"

static volatile bool s_internal;

void lv_mem_prefer_internal(bool on)
{
    s_internal = on;
}

void lv_mem_init(void)
{
}

void lv_mem_deinit(void)
{
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL; /* not supported */
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    LV_UNUSED(pool);
}

void *lv_malloc_core(size_t size)
{
    if (s_internal) {
        return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    if (s_internal || (p && esp_ptr_internal(p))) {
        return heap_caps_realloc(p, new_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return heap_caps_realloc_prefer(p, new_size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT);
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    LV_UNUSED(mon_p); /* not supported */
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}

#endif
