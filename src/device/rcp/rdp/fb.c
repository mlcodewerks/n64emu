
#include "fb.h"
#include "rdp_timing.h"

#include "core/types.h"
#include "core/log.h"
#include "device/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/r4300/fastmem.h"
#include "device/rdram.h"
#include "osal/preproc.h"
#include "core/backend.h"

#include <string.h>

static osal_inline size_t fb_buffer_size(const core_framebuffer_info* fb_info)
{
    return fb_info->width * fb_info->height * fb_info->size;
}

static osal_inline void framebuffer_guard_changed(struct fb* fb, uint32_t address, uint32_t bytes)
{
    if (fb->mem && fb->mem->cpu_fastmem)
        r4300_fastmem_notification_changed(fb->mem, address, bytes);
}

/* Internal ownership bit: timing-only regions also need mapped store handlers.
 * Fast-page queries still check the live proof, so a CPU store can release it
 * immediately even before the next GPU protection update. */
enum { FB_PAGE_TIMING = 8 };
static void framebuffer_timing_pages(const struct fb* fb, unsigned char* pages)
{
    if (!fb->timing) return;
    for (unsigned i = 0; i < 8; ++i) {
        const struct rdp_uniform_depth* u = &fb->timing->uniform[i];
        const uint64_t bytes = (uint64_t)u->width * u->height * 2;
        if (u->valid && bytes && (uint64_t)u->address + bytes <= fb->rdram->dram_size)
            core_framebuffer_mark_pages(pages, FB_DIRTY_PAGES_COUNT, u->address, bytes, FB_PAGE_TIMING);
    }
}

static void framebuffer_read_completed(struct fb* fb, unsigned read_page)
{
    fb->native_refresh_pending = 1;
    unsigned char pages[FB_DIRTY_PAGES_COUNT];
    memset(pages, 0, sizeof(pages));
    if (!renderer_framebuffer_pages(pages, FB_DIRTY_PAGES_COUNT)) {
        fb->dirty_page[read_page] = 0;
        framebuffer_guard_changed(fb, read_page << CORE_FB_PAGE_SHIFT, 1u << CORE_FB_PAGE_SHIFT);
        return;
    }
    framebuffer_timing_pages(fb, pages);
    unsigned run = FB_DIRTY_PAGES_COUNT;
    for (unsigned page = 0; page < FB_DIRTY_PAGES_COUNT; ++page) {
        const unsigned old_dirty = fb->dirty_page[page];
        const unsigned old_flags = fb->native_pages[page];
        fb->native_pages[page] = pages[page];
        // A callback can materialize an entire color/depth owner. Release all
        // of its clean pages, not just the first CPU address that triggered it.
        // Do not rearm already-read pages until the next GPU protection epoch.
        if (!(pages[page] & CORE_FB_PAGE_READ) || page == read_page)
            fb->dirty_page[page] = 0;
        if (old_dirty != fb->dirty_page[page] || old_flags != pages[page]) {
            if (run == FB_DIRTY_PAGES_COUNT) run = page;
        } else if (run != FB_DIRTY_PAGES_COUNT) {
            framebuffer_guard_changed(fb, run << CORE_FB_PAGE_SHIFT, (page - run) << CORE_FB_PAGE_SHIFT);
            run = FB_DIRTY_PAGES_COUNT;
        }
    }
    if (run != FB_DIRTY_PAGES_COUNT)
        framebuffer_guard_changed(fb, run << CORE_FB_PAGE_SHIFT,
            (FB_DIRTY_PAGES_COUNT - run) << CORE_FB_PAGE_SHIFT);
}

/* Only pure RAM pages may bypass a notification handler. Active GPU ownership
 * and depth timing proofs stay guarded; the shared physical slots cover all
 * KSEG/TLB aliases on both Windows VEH and Linux SIGSEGV paths. */
static int framebuffer_fast_page(void* opaque, uint32_t address, int query)
{
    const struct fb* fb = opaque;
    unsigned page = address >> 12;
    if (page >= FB_DIRTY_PAGES_COUNT) return 0;
    if (query == MEMORY_NOTIFICATION_READ_RELEASES_PAGE) {
        if (!fb->dirty_page[page]) return 0;
        if (fb->native_notifications) return 1;
        for (unsigned i = 0; i < FB_INFOS_COUNT; ++i) {
            const core_framebuffer_info* info = &fb->infos[i];
            if (info->addr && address >= info->addr &&
                (uint64_t)address < (uint64_t)info->addr + fb_buffer_size(info)) return 1;
        }
        return 0;
    }
    int write = query == MEMORY_NOTIFICATION_FAST_WRITE_PAGE;
    uint64_t begin = (uint64_t)page << 12, end = begin + 4096;
    if (fb->pending.bytes && begin < fb->pending.address + fb->pending.bytes &&
        end > fb->pending.address) return 0;
    if (write && fb->timing) for (unsigned i = 0; i < 8; ++i) {
        const struct rdp_uniform_depth* u = &fb->timing->uniform[i];
        uint64_t last = (uint64_t)u->address + (uint64_t)u->width * u->height * 2;
        if (u->valid && begin < last && end > u->address) return 0;
    }
    if (fb->native_notifications)
        return write ? !(fb->native_pages[page] & (CORE_FB_PAGE_WRITE | CORE_FB_PAGE_INVALIDATE)) : !fb->dirty_page[page];
    if (!fb->infos[0].addr || (!write && !fb->dirty_page[page])) return 1;
    for (unsigned i = 0; i < FB_INFOS_COUNT; ++i) {
        const core_framebuffer_info* info = &fb->infos[i];
        if (info->addr && begin < (uint64_t)info->addr + fb_buffer_size(info) && end > info->addr)
            return 0;
    }
    return 1;
}

void pre_framebuffer_read(struct fb* fb, uint32_t address)
{
    if (fb->native_notifications) {
        unsigned page = address >> CORE_FB_PAGE_SHIFT;
        if (page < FB_DIRTY_PAGES_COUNT && fb->dirty_page[page]) {
            // Resolve every image/depth owner on this page before clearing it.
            // A second image sharing the page must not lose its notification.
            renderer_framebuffer_read_range(page << CORE_FB_PAGE_SHIFT, 1u << CORE_FB_PAGE_SHIFT);
            framebuffer_read_completed(fb, page);
        }
        return;
    }
    if (!fb->infos[0].addr) {
        return;
    }

    size_t i;

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* if address in within a fb and its page is dirty,
         * notify GFX plugin and mark page as not dirty */
        uint32_t begin = fb->infos[i].addr;
        uint32_t end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;

        if ((address >= begin) && (address <= end) && (fb->dirty_page[address >> 12])) {
            renderer_framebuffer_read(address);
            fb->dirty_page[address >> 12] = 0;
            framebuffer_guard_changed(fb, address & ~UINT32_C(4095), 4096);
        }
    }
}

void pre_framebuffer_read_range(struct fb* fb, uint32_t address, uint32_t length)
{
    if (fb->native_notifications) {
        uint64_t end = (uint64_t)address + length;
        const uint64_t limit = (uint64_t)FB_DIRTY_PAGES_COUNT << CORE_FB_PAGE_SHIFT;
        if (end > limit) end = limit;
        for (uint64_t at = address; at < end; at = (at & ~UINT64_C(4095)) + 4096)
            pre_framebuffer_read(fb, (uint32_t)at);
        return;
    }
    if (!length || !fb->infos[0].addr) return;
    const uint64_t limit = (uint64_t)FB_DIRTY_PAGES_COUNT << 12;
    const uint64_t read_end = (uint64_t)address + length;
    for (size_t i = 0; i < FB_INFOS_COUNT; ++i) {
        if (!fb->infos[i].addr) continue;
        const uint64_t begin = fb->infos[i].addr;
        const uint64_t end = begin + fb_buffer_size(&fb->infos[i]);
        uint64_t at = address > begin ? address : begin;
        uint64_t last = read_end < end ? read_end : end;
        if (last > limit) last = limit;
        // A transfer can begin before an image or cross several dirty pages.
        // Synchronize each intersecting page before copying any DMA words.
        while (at < last) {
            pre_framebuffer_read(fb, (uint32_t)at);
            at = (at & ~UINT64_C(4095)) + 4096;
        }
    }
}

static void framebuffer_write_notification(struct fb* fb, uint32_t address, uint32_t length)
{
    if (fb->pending.bytes && address < fb->pending.address + fb->pending.bytes &&
        (uint64_t)address + length > fb->pending.address) fb->pending.bytes = 0;
    if (fb->timing && length) rdp_timing_invalidate_range(fb->timing, address, length);
    if (fb->native_notifications) {
        const uint64_t limit = (uint64_t)FB_DIRTY_PAGES_COUNT << CORE_FB_PAGE_SHIFT;
        uint64_t end = (uint64_t)address + length;
        if (end > limit) end = limit;
        if (!length || address >= end) return;
        const unsigned first = address >> CORE_FB_PAGE_SHIFT, last = (unsigned)((end - 1) >> CORE_FB_PAGE_SHIFT);
        unsigned touched = 0;
        for (unsigned page = first; page <= last; ++page) {
            touched |= fb->native_pages[page];
            if (fb->native_pages[page] & FB_PAGE_TIMING)
                fb->native_refresh_regions[page >> 4] = 1;
        }
        // Unrelated RAM DMA leaves the cached GPU guards unchanged.
        if (touched & (CORE_FB_PAGE_WRITE | CORE_FB_PAGE_INVALIDATE | FB_PAGE_TIMING))
            fb->native_refresh_pending = 1;
        for (unsigned page = first; page <= last; ++page)
            if (fb->native_pages[page] & CORE_FB_PAGE_WRITE) {
                renderer_framebuffer_write(address, (uint32_t)(end - address));
                return;
            }
        // Clean cached views only need one invalidation per page. There are
        // no pending GPU bytes on these pages to protect with exact stores.
        for (unsigned page = first; page <= last; ++page)
            if (fb->native_pages[page] & CORE_FB_PAGE_INVALIDATE) {
                fb->native_pages[page] &= ~CORE_FB_PAGE_INVALIDATE;
                renderer_framebuffer_write(page << CORE_FB_PAGE_SHIFT, 1u << CORE_FB_PAGE_SHIFT);
            }
        return;
    }
    if (!fb->infos[0].addr) {
        return;
    }

    size_t i;
    if (!length) return;
    const uint64_t write_end = (uint64_t)address + length;

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        const uint64_t begin = fb->infos[i].addr;
        const uint64_t end = begin + fb_buffer_size(&fb->infos[i]);
        if ((uint64_t)address < end && write_end > begin) {
            /* DMA has already committed the entire range. A renderer may
             * flush pending GPU depth inside this callback, so splitting it
             * into word notifications would overwrite later same-value DMA
             * bytes before their notifications arrive. Notify the complete
             * write once, also when it crosses an image boundary. */
            renderer_framebuffer_write(address, length);
            return;
        }
    }
}

void post_framebuffer_write(struct fb* fb, uint32_t address, uint32_t length)
{
    framebuffer_write_notification(fb, address, length);
    /* The callback can clear one-shot invalidation or discard a timing proof.
     * Reclassify afterwards, while preserving outstanding SMC write guards. */
    framebuffer_guard_changed(fb, address, length);
}


void init_fb(struct fb* fb,
             struct memory* mem,
             struct rdram* rdram,
             struct r4300_core* r4300)
{
    fb->timing = NULL;
    fb->mem = mem;
    fb->rdram = rdram;
    fb->r4300 = r4300;
    fb->mem->cpu_notification = (struct mem_handler){fb, read_rdram_fb, write_rdram_fb};
    fb->mem->cpu_notification_query = framebuffer_fast_page;
}

void poweron_fb(struct fb* fb)
{
    memset(fb->native_pages, 0, sizeof(fb->native_pages));
    memset(fb->native_regions, 0, sizeof(fb->native_regions));
    memset(fb->native_refresh_regions, 0, sizeof(fb->native_refresh_regions));
    fb->native_refresh_pending = 0;
    fb->native_notifications = 0;
    memset(fb->dirty_page, 0, FB_DIRTY_PAGES_COUNT*sizeof(fb->dirty_page[0]));
    memset(fb->infos, 0, FB_INFOS_COUNT*sizeof(fb->infos[0]));
    fb->once = 1;
    memset(fb->timing_bytes, 0, sizeof(fb->timing_bytes));
    fb->pending.bytes = 0;
    framebuffer_guard_changed(fb, 0, RDRAM_MAX_SIZE);
}

void read_rdram_fb(void* opaque, uint32_t address, uint32_t* value)
{
    struct fb* fb = (struct fb*)opaque;
    pre_framebuffer_read(fb, address);
    uint32_t offset = address - fb->pending.address;
    if (offset < fb->pending.bytes) {
        unsigned rows = fb->pending.bytes / fb->pending.stride;
        unsigned row = offset / fb->pending.stride;
        int64_t release = fb->pending.begin +
            (fb->pending.end - fb->pending.begin) * (row + 1) / rows;
        if (fb->r4300->cp0.count_clock * 4 < release) {
            *value = fb->pending.words[offset / 4];
            return;
        }
    }
    read_rdram_dram(fb->rdram, address, value);
}

void write_rdram_fb(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct fb* fb = (struct fb*)opaque;
    /* Masked unaligned stores can select no bytes. In particular, WDC uses
     * these while updating CPU framebuffers. Do not invalidate GPU pixels
     * or report a four-byte CPU write when RDRAM was left untouched. */
    if (!mask)
        return;
    write_rdram_dram(fb->rdram, address, value, mask);

    /* Plugin notifications use N64 addresses, like PI/RSP DMA callbacks.
     * The host byte swap is already handled by write_rdram_dram; applying
     * S8/S16 here marks a different byte as CPU-written in GPU framebuffers. */
    uint32_t addr = address & ~0x3;
    size_t size = 4;

    switch(mask)
    {
    case 0x000000ff:
        addr += 3;
        size = 1;
        break;

    case 0x0000ff00:
        addr += 2;
        size = 1;
        break;

    case 0x00ff0000:
        addr += 1;
        size = 1;
        break;

    case 0xff000000:
        addr += 0;
        size = 1;
        break;

    case 0x0000ffff:
        addr += 2;
        size = 2;
        break;

    case 0xffff0000:
        addr += 0;
        size = 2;
        break;

    case 0xffffff00:
        addr += 0;
        size = 3;
        break;

    case 0x00ffffff:
        addr += 1;
        size = 3;
        break;

    case 0xffffffff:
        addr += 0;
        size = 4;
        break;

    default:
        core_log(CORE_LOG_WARNING, "Unknown mask %08x !!!", mask);
    }

    post_framebuffer_write(fb, addr, size);
}


#define R(x) read_ ## x
#define W(x) write_ ## x
#define RW(x) R(x), W(x)

static void unprotect_timing_ranges(struct fb *fb)
{
    struct mem_mapping mapping = {0, 0, CORE_MEMORY_RDRAM, {fb->rdram, RW(rdram_dram)}};
    for (unsigned i = 0; i < 9; ++i) if (fb->timing_bytes[i]) {
        mapping.begin = fb->timing_address[i];
        mapping.end = mapping.begin + fb->timing_bytes[i] - 1;
        apply_mem_mapping(fb->mem, &mapping);
        fb->timing_bytes[i] = 0;
    }
}

void protect_framebuffers(struct fb* fb)
{
    size_t i, j;
    struct mem_mapping fb_mapping = { 0, 0, CORE_MEMORY_RDRAM, { fb, RW(rdram_fb) } };

    unsigned char pages[FB_DIRTY_PAGES_COUNT] = {0};
    const int native = renderer_framebuffer_pages(pages, FB_DIRTY_PAGES_COUNT);
    if (native) {
        unsigned char previous_pages[FB_DIRTY_PAGES_COUNT], previous_dirty[FB_DIRTY_PAGES_COUNT];
        if (!fb->native_notifications) unprotect_framebuffers(fb);
        framebuffer_timing_pages(fb, pages);
        // Most FIFO fragments leave ownership unchanged. CPU reads, stores
        // and explicit unprotect mark the cached guards for another update.
        if (fb->native_notifications && !fb->native_refresh_pending &&
            !memcmp(pages, fb->native_pages, sizeof(pages)))
            return;
        memcpy(previous_pages, fb->native_pages, sizeof(previous_pages));
        memcpy(previous_dirty, fb->dirty_page, sizeof(previous_dirty));
        memcpy(fb->native_pages, pages, sizeof(pages));
        fb->native_notifications = 1;
        memset(fb->timing_bytes, 0, sizeof(fb->timing_bytes));
        memset(fb->infos, 0, sizeof(fb->infos));
        for (unsigned page = 0; page < FB_DIRTY_PAGES_COUNT; ++page)
            fb->dirty_page[page] = (fb->native_pages[page] & CORE_FB_PAGE_READ) != 0;
        // Memory handlers cover 64 KiB regions; ownership remains at 4 KiB.
        for (unsigned region = 0; region < sizeof(fb->native_regions); ++region) {
            unsigned flags = 0;
            for (unsigned page = region * 16; page < (region + 1) * 16; ++page)
                flags |= fb->native_pages[page];
            const int was_mapped = fb->native_regions[region] != 0;
            const int mapped = flags != 0;
            fb->native_regions[region] = mapped;
            fb_mapping.begin = region << 16;
            fb_mapping.end = fb_mapping.begin + 65535;
            if (mapped != was_mapped) {
                if (mapped) apply_mem_mapping(fb->mem, &fb_mapping);
                else {
                    const struct mem_mapping ram = {fb_mapping.begin, fb_mapping.end,
                        CORE_MEMORY_RDRAM, {fb->rdram, RW(rdram_dram)}};
                    apply_mem_mapping(fb->mem, &ram);
                }
            } else if (mapped &&
                       (((flags & FB_PAGE_TIMING) && fb->native_refresh_regions[region]) ||
                        memcmp(previous_pages + region * 16, fb->native_pages + region * 16, 16) ||
                        memcmp(previous_dirty + region * 16, fb->dirty_page + region * 16, 16))) {
                framebuffer_guard_changed(fb, fb_mapping.begin, 65536);
            }
            if (mapped && fb->once) {
                fb->once = 0;
                if (!fb->mem->cpu_fastmem) invalidate_r4300_cached_code(fb->r4300, 0, 0);
            }
        }
        memset(fb->native_refresh_regions, 0, sizeof(fb->native_refresh_regions));
        fb->native_refresh_pending = 0;
    } else {
        if (fb->native_notifications) unprotect_framebuffers(fb);
        fb->native_notifications = 0;
        unprotect_timing_ranges(fb);
        memset(fb->native_pages, 0, sizeof(fb->native_pages));
        if (renderer_framebuffer_info && renderer_framebuffer_read && renderer_framebuffer_write)
            renderer_framebuffer_info(fb->infos);
        else
            memset(fb->infos, 0, sizeof(fb->infos));

        for (i = 0; i < FB_INFOS_COUNT; ++i) {

            /* skip empty fb info */
            if (fb->infos[i].addr == 0) {
                continue;
            }

            /* map fb rw handlers */
            fb_mapping.begin = fb->infos[i].addr;
            fb_mapping.end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;
            apply_mem_mapping(fb->mem, &fb_mapping);

            /* mark all pages that are within a fb as dirty */
            for (j = fb_mapping.begin >> 12; j <= (fb_mapping.end >> 12); ++j) {
                fb->dirty_page[j] = 1;
            }
            framebuffer_guard_changed(fb, fb_mapping.begin, (uint32_t)fb_buffer_size(&fb->infos[i]));

            /* disable dynarec "fast memory" code generation to avoid direct memory accesses */
            if (fb->once) {
                fb->once = 0;

                /* also need to invalidate cached code to regen non fast memory code path */
                if (!fb->mem->cpu_fastmem) invalidate_r4300_cached_code(fb->r4300, 0, 0);
            }
        }
    }
    if (fb->pending.bytes && fb->r4300->cp0.count_clock * 4 >= fb->pending.end)
        fb->pending.bytes = 0;
    if (!fb->native_notifications && fb->pending.bytes) {
        fb_mapping.begin = fb->timing_address[8] = fb->pending.address;
        fb->timing_bytes[8] = fb->pending.bytes;
        fb_mapping.end = fb_mapping.begin + fb->pending.bytes - 1;
        apply_mem_mapping(fb->mem, &fb_mapping);
    }
    /* Timing proofs need CPU store notifications even on backends without
     * FBInfo. Preserve the mapped ranges separately: a CPU store can discard
     * its proof before the following unprotect, and must not strand a mapping. */
    if (!fb->native_notifications && fb->timing) for (unsigned n = 0; n < 8; ++n) {
        const struct rdp_uniform_depth *u = &fb->timing->uniform[n];
        uint64_t bytes = (uint64_t)u->width * u->height * 2;
        if (!u->valid || !bytes || (uint64_t)u->address + bytes > fb->rdram->dram_size) continue;
        fb->timing_address[n] = u->address;
        fb->timing_bytes[n] = (uint32_t)bytes;
        fb_mapping.begin = u->address;
        fb_mapping.end = u->address + (uint32_t)bytes - 1;
        apply_mem_mapping(fb->mem, &fb_mapping);
        if (fb->once) {
            fb->once = 0;
            if (!fb->mem->cpu_fastmem) invalidate_r4300_cached_code(fb->r4300, 0, 0);
        }
    }

}

void unprotect_framebuffers(struct fb* fb)
{
    size_t i;
    struct mem_mapping ram_mapping = { 0, 0, CORE_MEMORY_RDRAM, { fb->rdram, RW(rdram_dram) } };

    unprotect_timing_ranges(fb);

    if (fb->native_notifications) {
        fb->native_refresh_pending = 1;
        memset(fb->native_refresh_regions, 0, sizeof(fb->native_refresh_regions));
        for (unsigned region = 0; region < sizeof(fb->native_regions); ++region) {
            if (!fb->native_regions[region]) continue;
            ram_mapping.begin = region << 16;
            ram_mapping.end = ram_mapping.begin + 65535;
            apply_mem_mapping(fb->mem, &ram_mapping);
            fb->native_regions[region] = 0;
        }
        return;
    }

    /* return early if FB info is not supported or empty */
    if (!fb->infos[0].addr) {
        return;
    }

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* restore ram rw handlers */
        ram_mapping.begin = fb->infos[i].addr;
        ram_mapping.end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;
        apply_mem_mapping(fb->mem, &ram_mapping);
    }
}
