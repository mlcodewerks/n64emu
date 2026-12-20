/* Exercise real register/DMA devices, with strict mocks only at CPU,
 * renderer and Joybus boundaries. CPU IRQ delivery has its own real suite. */
#include "support.h"
#include "core/audio.h"
#include "core/backend.h"
#include "device/device.h"
#include "device/r4300/interrupt.h"
#include "device/dd_controller.h"
static int event_type;static unsigned event_delay,event_count,invalidations,status_changes,width_changes,pif_processes,pif_updates,dma_calls,fetch_delay;
core_controller Controls[4];
static unsigned pi_event_count;
static unsigned vi_line_count, vi_presentations, vi_callbacks;
static bool vi_line_pending;
void cp0_update_count(struct r4300_core* r){(void)r;}
void native_rsp_set_pc(uint32_t pc){(void)pc;assert(!"unexpected SP PC write");}
int64_t* r4300_cp0_cycle_count(struct cp0* c){return &c->cycle_count;}
void dd_update_bm(void* p){(void)p;assert(!"unexpected DD block manager");}
void r4300_check_interrupt(struct r4300_core* r,uint32_t mask,int set){if(set)r->cp0.regs[CP0_CAUSE_REG]|=mask;else r->cp0.regs[CP0_CAUSE_REG]&=~mask;}
void raise_maskable_interrupt(struct r4300_core* r,uint32_t mask){r4300_check_interrupt(r,mask,1);}
void gen_interrupt(struct r4300_core* r){(void)r;assert(!"unexpected immediate CPU interrupt");}
void add_interrupt_event(struct cp0* c,int type,unsigned delay){if(type==AI_FETCH_EVT){fetch_delay=delay;return;}if(type==VI_LINE_EVT){assert(!vi_line_pending);vi_line_count=c->regs[CP0_COUNT_REG]+delay;vi_line_pending=true;return;}if(type==PI_INT)pi_event_count=c->regs[CP0_COUNT_REG]+delay;event_type=type;event_delay=delay;++event_count;}
void add_interrupt_event_count(struct cp0* c,int type,unsigned count){add_interrupt_event(c,type,count-c->regs[CP0_COUNT_REG]);}
unsigned* get_event(const struct interrupt_queue* q,int type){(void)q;if(type==VI_LINE_EVT)return vi_line_pending ? &vi_line_count : NULL;return event_type==type ? (type==PI_INT ? &pi_event_count : &event_delay) : NULL;}
int get_next_event_type(const struct interrupt_queue* q){(void)q;return event_type;}
void remove_event(struct interrupt_queue* q,int type){(void)q;if(type==AI_FETCH_EVT){fetch_delay=0;return;}if(type==VI_LINE_EVT){vi_line_pending=false;return;}assert(type==PI_INT || type==AI_INT || type==RSP_DMA_EVT || type==VI_INT);if(event_type==type)event_type=0;}
void remove_interrupt_event(struct cp0* c){(void)c;event_type=0;}
unsigned add_random_interrupt_time(struct r4300_core* r){(void)r;return 0;}
void invalidate_r4300_cached_code(struct r4300_core* r,uint32_t address,size_t size){(void)r;assert(address<1024 && size<=64);++invalidations;}
void pre_framebuffer_read_range(struct fb* f,uint32_t address,uint32_t size){(void)f;assert((address==0x100 && (size==16 || size==64 || size==128)) || (address==0x180 && size==16));}
static unsigned si_write_beats;
void post_framebuffer_write(struct fb* f, uint32_t address, uint32_t size)
{
    (void)f;
    if (size == 8) {
        assert(si_write_beats < 8 && address == 0x100 + si_write_beats * 8);
        ++si_write_beats;
    } else assert(address == 0x100 && (size == 16 || size == 64));
}
void renderer_vi_status_changed(void){++status_changes;}
void renderer_vi_width_changed(void){++width_changes;}
void renderer_present(void){++vi_presentations;}
void new_vi(void){++vi_callbacks;}
void process_pif_ram(struct pif* p){assert(p->ram);++pif_processes;}
void update_pif_ram(struct pif* p){assert(p->ram);++pif_updates;}
void dd_on_pi_cart_addr_write(struct dd_controller* d,uint32_t a){(void)d;(void)a;assert(!"unexpected DD mapping");}
static unsigned cart_read(void* p,const uint8_t* dram,uint32_t da,uint32_t ca,uint32_t n){(void)p;assert(da==0x100 && ca==0x10000000 && n==16);for(unsigned i=0;i<n;++i)assert(dram[(da+i)^S8]==(uint8_t)i);++dma_calls;return 0;}
static unsigned cart_write(void* p,uint8_t* dram,uint32_t da,uint32_t ca,uint32_t n,uint32_t offset){(void)p;assert(da==0x100 && ca==0x10000000 && n==16 && !offset);for(unsigned i=0;i<n;++i)dram[(da+i)^S8]=(uint8_t)i;++dma_calls;return 0;}
static const struct pi_dma_handler cart_io={cart_read,cart_write};
static void get_cart(struct cart* c,struct dd_controller* d,uint32_t a,void** p,const struct pi_dma_handler** h){(void)c;assert(!d && a==0x10000000);*p=NULL;*h=&cart_io;}

static void get_timing_cart(struct cart *cart, struct dd_controller *dd,
                            uint32_t addr, void **opaque, const struct pi_dma_handler **handler)
{
    (void)cart;
    (void)dd;
    (void)addr;
    *opaque = NULL;
    *handler = &cart_io;
}

static void check_pi_schedule(struct mi_controller *mi, struct ri_controller *ri, struct rdp_core *dp)
{
    static const struct {
        uint32_t cart, dram, bytes;
        unsigned ticks;
    } cases[] = {
        {0x100000a0, 0x1780,   1,   96},
        {0x100000a0, 0x1780,   2,   96},
        {0x100000a0, 0x1780,   8,  147},
        {0x100000a0, 0x17fe,   8,  171},
        {0x100000a0, 0x1700, 126, 1170},
        {0x100000a0, 0x1700, 128, 1188},
        {0x100000a0, 0x1700, 130, 1221},
        {0x100000a0, 0x1780, 130, 1230},
        {0x100001fe, 0x1780,   8,  207},
        {0x08000002, 0x1780,   8,  124},
    };
    struct pi_controller pi;
    init_pi(&pi, get_timing_cart, NULL, NULL, mi, ri, dp);
    poweron_pi(&pi);
    write_pi_regs(&pi, PI_BSD_DOM1_LAT_REG * 4, 0x40, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM1_PWD_REG * 4, 0x12, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM1_PGS_REG * 4, 7, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM1_RLS_REG * 4, 3, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM2_LAT_REG * 4, 0x11, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM2_PWD_REG * 4, 0x08, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM2_PGS_REG * 4, 0, UINT32_MAX);
    write_pi_regs(&pi, PI_BSD_DOM2_RLS_REG * 4, 1, UINT32_MAX);

    /* These destinations are beyond the mock RAM, so only the PI bus is exercised. */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        write_pi_regs(&pi, PI_STATUS_REG * 4, PI_STATUS_RESET, UINT32_MAX);
        write_pi_regs(&pi, PI_CART_ADDR_REG * 4, cases[i].cart, UINT32_MAX);
        write_pi_regs(&pi, PI_DRAM_ADDR_REG * 4, cases[i].dram, UINT32_MAX);
        write_pi_regs(&pi, PI_WR_LEN_REG * 4, cases[i].bytes - 1, UINT32_MAX);
        if (event_delay != cases[i].ticks)
            fprintf(stderr, "PI delay for case %zu: expected %u ticks, got %u\n",
                    i, cases[i].ticks, event_delay);
        assert(event_type == PI_INT && event_delay == cases[i].ticks);
        assert(pi.regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY);
    }
    write_pi_regs(&pi, PI_STATUS_REG * 4, PI_STATUS_RESET, UINT32_MAX);
    write_pi_regs(&pi, PI_CART_ADDR_REG * 4, 0x100000a0, UINT32_MAX);
    write_pi_regs(&pi, PI_DRAM_ADDR_REG * 4, 0x1700, UINT32_MAX);
    write_pi_regs(&pi, PI_WR_LEN_REG * 4, 129, UINT32_MAX);
    uint32_t rd, wr;
    read_pi_regs(&pi, PI_RD_LEN_REG * 4, &rd);
    read_pi_regs(&pi, PI_WR_LEN_REG * 4, &wr);
    assert(rd == 127 && wr == rd);
    mi->r4300->cp0.regs[CP0_COUNT_REG] += 1188; /* The first 128-byte chunk has retired. */
    read_pi_regs(&pi, PI_RD_LEN_REG * 4, &rd);
    read_pi_regs(&pi, PI_WR_LEN_REG * 4, &wr);
    assert(rd == 1 && wr == rd);
    mi->r4300->cp0.regs[CP0_COUNT_REG] -= 1188;
    write_pi_regs(&pi, PI_STATUS_REG * 4, PI_STATUS_RESET, UINT32_MAX);
}

struct audio_capture {
    unsigned rate;
    size_t bytes;
    const void *last_buffer;
    uint32_t first_sample;
    uint32_t output[32];
};

static void audio_format(void *opaque, unsigned rate)
{
    ((struct audio_capture *)opaque)->rate = rate;
}

static void audio_play(void *opaque, const void *samples, size_t bytes)
{
    struct audio_capture *capture = opaque;
    if (capture->bytes + bytes <= sizeof(capture->output))
        memcpy((unsigned char*)capture->output + capture->bytes, samples, bytes);
    capture->bytes += bytes;
    capture->last_buffer = samples;
    if (bytes >= sizeof(capture->first_sample))
        memcpy(&capture->first_sample, samples, sizeof(capture->first_sample));
}

static void check_ai_divider(struct mi_controller *mi, struct ri_controller *ri)
{
    static const struct audio_out_backend_interface backend = {audio_format, audio_play, NULL};
    struct audio_capture capture = {0};
    struct ai_controller ai = {0};
    struct vi_controller vi = {.clock = 46875000};
    struct cp0 *cp0 = &mi->r4300->cp0;
    cp0->count_clock = 0;
    init_ai(&ai, mi, ri, &vi, &capture, &backend);
    poweron_ai(&ai);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 15, UINT32_MAX);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 1, UINT32_MAX);
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 999, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 40, UINT32_MAX);
    assert(event_type == AI_INT && event_delay == 10000 && capture.rate == 46875);
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 998, UINT32_MAX);
    assert(ai.regs[AI_DACRATE_REG] == 998 && ai.fifo[0].duration == 10000);
    assert(event_type == AI_INT && event_delay == 10000 && capture.rate == 46875);
    assert(ai_dac_period(1519) == 1520 && ai_dac_period(1520) == 1522);
    assert(ai_dac_period(1521) == 1522 && ai_dac_period(1522) == 1524);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 32, UINT32_MAX);

    cp0->count_clock = 4000;
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 1999, UINT32_MAX);
    assert(capture.bytes == 16 && ai.last_read == 24 && capture.rate == 23437);
    assert(event_type == AI_INT && event_delay == 12000 && !(mi->regs[MI_INTR_REG] & MI_INTR_AI));
    cp0->count_clock = 6000;
    ai_flush_samples(&ai);
    assert(capture.bytes == 20 && ai.last_read == 20);

    cp0->count_clock = 16000;
    ai_end_of_dma_event(&ai);
    assert(capture.bytes == 40 && ai.last_read == 32);
    assert(event_type == AI_INT && event_delay == 16000 && (mi->regs[MI_INTR_REG] & MI_INTR_AI));
    cp0->count_clock = 32000;
    ai_end_of_dma_event(&ai);
    assert(capture.bytes == 72 && capture.last_buffer == ai.samples);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
}

static void check_ai_control(struct mi_controller *mi, struct ri_controller *ri)
{
    static const struct audio_out_backend_interface backend = {audio_format, audio_play, NULL};
    struct audio_capture capture = {0};
    struct ai_controller ai = {0};
    struct vi_controller vi = {.clock = 46875000};
    struct cp0 *cp0 = &mi->r4300->cp0;
    cp0->count_clock = 0;
    init_ai(&ai, mi, ri, &vi, &capture, &backend);
    poweron_ai(&ai);
    /* Some boot routines submit two buffers before programming the
     * divider. Both requests are acknowledged without filling the FIFO. */
    for (unsigned i = 0; i < 2; ++i) {
        write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
        assert(!(mi->regs[MI_INTR_REG] & MI_INTR_AI));
        write_ai_regs(&ai, AI_LEN_REG * 4, 0x2000, UINT32_MAX);
        assert(mi->regs[MI_INTR_REG] & MI_INTR_AI);
        uint32_t status, length;
        read_ai_regs(&ai, AI_STATUS_REG * 4, &status);
        read_ai_regs(&ai, AI_LEN_REG * 4, &length);
        assert(status == 0x01100000 && !length && !event_type && !fetch_delay);
    }
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 15, UINT32_MAX);
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 0xffffc3e7, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 0xfffc0007, UINT32_MAX);
    assert(event_type == 0 && !(ai.regs[AI_STATUS_REG] & 0x40000000u));
    write_ai_regs(&ai, AI_LEN_REG * 4, 0xfffc001f, UINT32_MAX);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 16, UINT32_MAX);
    assert(event_type == 0 && capture.rate == 46875);
    uint32_t value;
    read_ai_regs(&ai, AI_STATUS_REG * 4, &value);
    assert(value == 0xc1100001u);
    cp0->count_clock = 3000;
    ai_flush_samples(&ai);
    read_ai_regs(&ai, AI_LEN_REG * 4, &value);
    assert(capture.bytes == 0 && value == 24);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 1, UINT32_MAX);
    assert(event_type == AI_INT && event_delay == 6000);

    cp0->count_clock = 5500;
    read_ai_regs(&ai, AI_DRAM_ADDR_REG * 4 + 0x20, &value);
    assert(capture.bytes == 8 && value == 16);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 0, UINT32_MAX);
    assert(event_type == 0);
    cp0->count_clock = 9000;
    read_ai_regs(&ai, AI_LEN_REG * 4, &value);
    assert(capture.bytes == 8 && value == 16);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 1, UINT32_MAX);
    assert(event_type == AI_INT && event_delay == 4000);
    cp0->count_clock = 13000;
    ai_end_of_dma_event(&ai);
    assert(capture.bytes == 24 && event_delay == 4000 && (mi->regs[MI_INTR_REG] & MI_INTR_AI));
    read_ai_regs(&ai, AI_LEN_REG * 4, &value);
    assert(value == 16);
    cp0->count_clock = 17000;
    ai_end_of_dma_event(&ai);
    assert(capture.bytes == 40);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
}

static void check_ai_fetch_visibility(struct mi_controller *mi, struct ri_controller *ri)
{
    static const struct audio_out_backend_interface backend = {audio_format, audio_play, NULL};
    struct audio_capture capture = {0};
    struct ai_controller ai = {0};
    struct vi_controller vi = {.clock = 46875000};
    struct cp0 *cp0 = &mi->r4300->cp0;
    cp0->count_clock = 0;
    init_ai(&ai, mi, ri, &vi, &capture, &backend);
    poweron_ai(&ai);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 0xfffffff1, UINT32_MAX);
    assert(ai.regs[AI_BITRATE_REG] == 1);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 1, UINT32_MAX);
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 999, UINT32_MAX);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
    ri->rdram->dram[0x100 / 4] = 0x11223344;
    write_ai_regs(&ai, AI_LEN_REG * 4, 32, UINT32_MAX);
    assert(fetch_delay == 1000);
    uint32_t remaining;
    read_ai_regs(&ai, AI_LEN_REG * 4, &remaining);
    assert(remaining == 32 && ai.fetched == 16);
    read_ai_regs(&ai, AI_STATUS_REG * 4, &remaining);
    assert(remaining == 0x43f00000);
    ri->rdram->dram[0x100 / 4] = 0x55667788;
    ri->rdram->dram[0x110 / 4] = 0xaabbccdd;
    cp0->count_clock = 1000;
    ai_fetch_event(&ai);
    assert(ai.last_read == 28 && capture.bytes == 0);
    read_ai_regs(&ai, AI_STATUS_REG * 4, &remaining);
    assert(remaining == 0x43d00000);
    read_ai_regs(&ai, AI_LEN_REG * 4, &remaining);
    assert(remaining == 24 && ai.last_read == 28 && ai.fetched == 16);
    cp0->count_clock = 2000;
    ai_fetch_event(&ai);
    read_ai_regs(&ai, AI_LEN_REG * 4, &remaining);
    assert(remaining == 24 && ai.fetched == 24);
    ri->rdram->dram[0x110 / 4] = 0x12345678;
    cp0->count_clock = 5000;
    ai_flush_samples(&ai);
    assert(capture.bytes == 20 && capture.output[0] == 0x11223344 &&
           capture.output[4] == 0xaabbccdd);

    write_ai_regs(&ai, AI_LEN_REG * 4, 16, UINT32_MAX);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 0x10, UINT32_MAX);
    read_ai_regs(&ai, AI_STATUS_REG * 4, &remaining);
    assert(remaining == 0x03100000 && (mi->regs[MI_INTR_REG] & MI_INTR_AI));
    read_ai_regs(&ai, AI_LEN_REG * 4, &remaining);
    assert(!remaining && !fetch_delay && event_type != AI_INT);
    cp0->count_clock += 10000;
    ai_flush_samples(&ai);
    assert(capture.bytes == 20);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 1, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 8, UINT32_MAX);
    assert(event_type == AI_INT && event_delay == 2000);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 0, UINT32_MAX);
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 0, UINT32_MAX);
    read_ai_regs(&ai, AI_STATUS_REG * 4, &remaining);
    assert(remaining == 0x01100000);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);

    /* Promotion frees the descriptor as soon as its tail is buffered.
     * The next sample is still due after the complete first buffer. */
    poweron_ai(&ai);
    capture.bytes = 0;
    cp0->count_clock = 0;
    write_ai_regs(&ai, AI_BITRATE_REG * 4, 1, UINT32_MAX);
    write_ai_regs(&ai, AI_CONTROL_REG * 4, 1, UINT32_MAX);
    write_ai_regs(&ai, AI_DACRATE_REG * 4, 999, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 32, UINT32_MAX);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
    write_ai_regs(&ai, AI_LEN_REG * 4, 32, UINT32_MAX);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
    cp0->count_clock = 3000;
    ai_fetch_event(&ai);
    assert(ai.regs[AI_STATUS_REG] & UINT32_C(0x80000000));
    cp0->count_clock = 4000;
    ai_fetch_event(&ai);
    assert(!(ai.regs[AI_STATUS_REG] & UINT32_C(0x80000000)));
    assert((mi->regs[MI_INTR_REG] & MI_INTR_AI) && ai.fifo[0].address == 0x100);
    assert(ai.dma_start_clock == 8000 && capture.bytes == 32);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
    /* The final sample is still playing when software sees an empty
     * slot. A new write must not leave FULL set behind that sample. */
    cp0->count_clock = 15000;
    read_ai_regs(&ai, AI_LEN_REG * 4, &remaining);
    assert(!remaining && ai.last_read == 4);
    read_ai_regs(&ai, AI_STATUS_REG * 4, &remaining);
    assert(!(remaining & 0xc0000000u));
    write_ai_regs(&ai, AI_LEN_REG * 4, 32, UINT32_MAX);
    assert((ai.regs[AI_STATUS_REG] & 0xc0000000u) == 0x40000000u);
    assert(ai.dma_start_clock == 16000 && ai.last_read == 32);
    write_ai_regs(&ai, AI_STATUS_REG * 4, 0, UINT32_MAX);
}

static void check_shared_sp_dma(struct mi_controller *mi, struct ri_controller *ri, struct rdp_core *dp)
{
    uint32_t spmem[SP_MEM_SIZE / sizeof(uint32_t)] = {0};
    struct rsp_core sp = {.mi = mi, .ri = ri, .dp = dp, .mem = spmem, .cycle_timing = 1};
    mi->r4300->cp0.count_clock = 0;
    ri->rdram->dram[0x100 / 4] = 0x11223344;
    write_rsp_regs(&sp, SP_MEM_ADDR_REG*4, 0x80, UINT32_MAX);
    write_rsp_regs(&sp, SP_DRAM_ADDR_REG*4, 0x100, UINT32_MAX);
    assert(!sp.regs[SP_MEM_ADDR_REG] && !sp.regs[SP_DRAM_ADDR_REG]);
    assert(!rsp_queue_native_dma(&sp, SP_RD_LEN_REG, 15));
    rsp_track_native_dma(&sp, 0, 10);
    assert(event_type == RSP_DMA_EVT && event_delay == 8 && sp.regs[SP_DMA_BUSY_REG]);

    assert(rsp_queue_native_dma(&sp, SP_RD_LEN_REG, 15));
    assert(sp.regs[SP_DMA_FULL_REG] && spmem[0x80 / 4] == 0);
    assert(rsp_queue_native_dma(&sp, SP_RD_LEN_REG, 31));
    assert(!rsp_sync_native_dma(&sp, 9) && sp.regs[SP_DMA_FULL_REG]);
    assert(!rsp_sync_native_dma(&sp, 10) && !sp.regs[SP_DMA_FULL_REG]);
    assert(sp.regs[SP_DMA_BUSY_REG] && spmem[0x80 / 4] == 0x11223344);
    assert(sp.regs[SP_MEM_ADDR_REG] == 0x80);
    assert(!rsp_sync_native_dma(&sp, 20) && !sp.regs[SP_DMA_BUSY_REG]);

    uint32_t value;
    ri->rdram->dram[0x180 / 4] = 0x55667788;
    write_rsp_regs(&sp, SP_RD_LEN_REG*4, 143, UINT32_MAX);
    assert(spmem[0x100 / 4] == 0);
    assert(!rsp_sync_native_dma(&sp, 36));
    assert(sp.regs[SP_MEM_ADDR_REG] == 0x80);
    assert(!rsp_sync_native_dma(&sp, 37));
    read_rsp_regs(&sp, SP_DRAM_ADDR_REG*4, &value);
    assert(value == 0x180 && sp.regs[SP_MEM_ADDR_REG] == 0x100);
    assert(sp.regs[SP_RD_LEN_REG] == 8 && sp.regs[SP_WR_LEN_REG] == 8);
    assert(spmem[0x100 / 4] == 0);
    ri->rdram->dram[0x180 / 4] = 0x99aabbcc;
    assert(!rsp_sync_native_dma(&sp, 39));
    assert(spmem[0x100 / 4] == 0x99aabbcc && !sp.regs[SP_DMA_BUSY_REG]);

    /* A new DMEM grant must move only unretired command slots. The
     * two decoded slots straddle the SP request and the third is raw. */
    struct rdp_core busy = {.instruction_timing = 1, .command_decoded = 2,
        .command_count = 3, .command_release = {100, 360, 0x12345678}};
    busy.timing.deadline = 200;
    sp.dp = &busy;
    sp.slice_start_clock = 40;
    mi->r4300->cache_timing = 1;
    assert(!rsp_queue_native_dma(&sp, SP_RD_LEN_REG, 15));
    rsp_track_native_dma(&sp, 0, 10);
    assert(busy.timing.deadline > 200 && busy.command_release[0] == 100);
    assert(busy.command_release[1] == 360 + 4 * (busy.timing.deadline - 200));
    assert(busy.command_release[2] == 0x12345678);
    assert(!rsp_sync_native_dma(&sp, 64) && !sp.regs[SP_DMA_BUSY_REG]);
    sp.dp = dp;
    mi->r4300->cache_timing = 0;

    write_rsp_regs2(&sp, SP_IBIST_REG * 4, 4, UINT32_MAX);
    write_rsp_regs2(&sp, SP_IBIST_REG * 4, 1, UINT32_MAX);
    mi->r4300->cp0.count_clock += 24575;
    read_rsp_regs2(&sp, SP_IBIST_REG * 4, &value);
    assert(value == 1);
    ++mi->r4300->cp0.count_clock;
    read_rsp_regs2(&sp, SP_IBIST_REG * 4, &value);
    assert(value == 0x7d);
    write_rsp_regs2(&sp, SP_IBIST_REG * 4, 4, UINT32_MAX);
    mi->r4300->cp0.count_clock += 24576;
    read_rsp_regs2(&sp, SP_IBIST_REG * 4, &value);
    assert(value == 0x7c);
    write_rsp_regs2(&sp, SP_IBIST_REG * 4, 6, UINT32_MAX);
    mi->r4300->cp0.count_clock += 184320;
    read_rsp_regs2(&sp, SP_IBIST_REG * 4, &value);
    assert(value == 6);
}

static void check_rcp_registers(struct mi_controller* mi, struct ri_controller* ri)
{
    uint32_t value;
    read_mi_regs(mi, 0x0430fff4, &value);
    assert(value == 0x02020102);
    mi->ique = 1;
    read_mi_regs(mi, 0x04300038, &value);
    assert(value == (mi->regs[MI_INTR_REG] | 0x02000000));
    mi->ique = 0;

    assert(ri->regs[RI_MODE_REG] == 14 && ri->regs[RI_LATENCY_REG] == 15);
    static const unsigned expected[] = {15, 127, 30, 255, 0x7fffff, 15, 0, 0xff};
    for (unsigned i = 0; i < RI_REGS_COUNT; ++i)
        write_ri_regs(ri, i * 4, UINT32_MAX, UINT32_MAX);
    for (unsigned i = 0; i < RI_REGS_COUNT; ++i) {
        read_ri_regs(ri, 0x04700020 + i * 4, &value);
        assert(value == expected[i]);
    }
    write_ri_regs(ri, RI_CONFIG_REG * 4, 0, 0x0f);
    assert(ri->regs[RI_CONFIG_REG] == 0x70 && !ri->regs[RI_CURRENT_LOAD_REG]);
    ri_access_bank(ri, 0x1000, 1, 0);
    ri_access_bank(ri, 0x101000, 1, 0);
    ri_access_bank(ri, 0x17fc, 0, 0);
    assert(ri->regs[RI_WERROR_REG] == 0x3ff);
    ri_access_bank(ri, 0x1800, 0, 0);
    assert(ri->regs[RI_WERROR_REG] == 0x2ff);
    ri_access_bank(ri, 0x100000, 0, 0);
    assert(ri->regs[RI_WERROR_REG] == 0xff);

    struct vi_controller vi = {0};
    init_vi(&vi, 48681812, 60, mi, NULL);
    poweron_vi(&vi);
    write_vi_regs(&vi, 0x04400044, 0xfeedbeef, UINT32_MAX);
    read_vi_regs(&vi, VI_ORIGIN_REG * 4, &value);
    assert(value == 0xedbeef);
    vi.regs[VI_STATUS_REG] = 0x80;
    for (unsigned i = 0; i < 4; ++i) {
        write_vi_regs(&vi, VI_TEST_ADDR_REG * 4, 0xfffffffc + i, UINT32_MAX);
        assert(vi.test_addr == 124 + i);
        write_vi_regs(&vi, VI_TEST_DATA_REG * 4, 0xabc00012 + i, UINT32_MAX);
    }
    static const uint32_t words[] = {0xabc00012, 0xabc00013, 0x14, 0};
    for (unsigned i = 0; i < 4; ++i) {
        write_vi_regs(&vi, VI_TEST_ADDR_REG * 4, 124 + i, UINT32_MAX);
        read_vi_regs(&vi, VI_TEST_DATA_REG * 4, &value);
        assert(value == words[i]);
    }
}

static void check_vi_line_interrupt(void)
{
    static struct r4300_core cpu;
    struct mi_controller mi = {.r4300 = &cpu};
    struct rdp_core dp = {0};
    struct vi_controller vi;
    init_vi(&vi, 46875000, 60, &mi, &dp);
    poweron_vi(&vi);
    assert(vi.regs[VI_V_INTR_REG] == 0x3ff);
    write_vi_regs(&vi, VI_H_SYNC_REG * 4, 199, UINT32_MAX);
    write_vi_regs(&vi, VI_V_SYNC_REG * 4, 9, UINT32_MAX);
    write_vi_regs(&vi, VI_STATUS_REG * 4, 0x42, UINT32_MAX);
    assert(event_type == VI_INT && event_delay == 1000 && !vi_line_pending);

    write_vi_regs(&vi, VI_V_INTR_REG * 4, 3, UINT32_MAX);
    assert(vi_line_pending && vi_line_count == 304 && !(mi.regs[MI_INTR_REG] & MI_INTR_VI));
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 304;
    vi_line_pending = false;
    vi_line_interrupt_event(&vi);
    assert(mi.regs[MI_INTR_REG] & MI_INTR_VI);
    assert(!vi_presentations && !vi_callbacks && event_type == VI_INT);
    write_vi_regs(&vi, VI_CURRENT_REG * 4, 0, UINT32_MAX);
    write_vi_regs(&vi, VI_V_INTR_REG * 4, 3, UINT32_MAX);
    assert(!(mi.regs[MI_INTR_REG] & MI_INTR_VI) && !vi_line_pending);

    write_vi_regs(&vi, VI_V_INTR_REG * 4, 2, UINT32_MAX); /* Already passed. */
    assert(!vi_line_pending);
    write_vi_regs(&vi, VI_V_INTR_REG * 4, 3, UINT32_MAX); /* Match on the current half-line. */
    assert(vi_line_pending && vi_line_count == 308);
    write_vi_regs(&vi, VI_V_INTR_REG * 4, 2, UINT32_MAX);
    assert(!vi_line_pending);

    struct node boundary = {.data = {.type = VI_INT, .deadline = 1000}};
    cpu.cp0.q.first = &boundary;
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1003; /* Late host service. */
    vi.regs[VI_CURRENT_REG] = 1; /* Stale parity from a previous CPU read. */
    vi_vertical_interrupt_event(&vi);
    assert((vi.regs[VI_CURRENT_REG] & 1u) == 0);
    assert(vi.field == 1 && vi.field_start_count_clock == 1000);
    assert(vi_presentations == 1 && vi_callbacks == 1 && event_delay == 997);
    assert(vi_line_pending && vi_line_count == 1204 && !(mi.regs[MI_INTR_REG] & MI_INTR_VI));
    vi_line_pending = false;
    vi_restore_line_interrupt(&vi);
    assert(vi_line_pending && vi_line_count == 1204);
    write_vi_regs(&vi, VI_V_INTR_REG * 4, 0x3ff, UINT32_MAX);
    assert(!vi_line_pending && event_type == VI_INT);
    /* The renderer must receive the other field without a VI_CURRENT read. */
    boundary.data.deadline = 2000;
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 2003;
    vi_vertical_interrupt_event(&vi);
    assert((vi.regs[VI_CURRENT_REG] & 1u) == 1 && vi.field == 0);
    write_vi_regs(&vi, VI_STATUS_REG * 4, 0, UINT32_MAX);
    uint32_t current;
    read_vi_regs(&vi, VI_CURRENT_REG * 4, &current);
    assert(current & 1u); /* The preceding field is still visible during sync. */
    write_vi_regs(&vi, VI_V_INTR_REG * 4, 0, UINT32_MAX);
    assert(vi_line_pending && vi_line_count == 2007);
    vi_line_pending = false;
    event_type = 0;
    status_changes = 0;
}

int main(void)
{
    unit_headless();static struct r4300_core cpu;struct mi_controller mi;uint32_t value;cpu.cp0.cycle_count=-100000;
    init_mi(&mi,&cpu);poweron_mi(&mi);read_mi_regs(&mi,MI_VERSION_REG*4,&value);assert(value==0x02020102);
    for(unsigned bit=0;bit<6;++bit){
        uint32_t irq=1u<<bit;signal_rcp_interrupt(&mi,irq);assert(!(cpu.cp0.regs[CP0_CAUSE_REG]&CP0_CAUSE_IP2));
        write_mi_regs(&mi,MI_INTR_MASK_REG*4,2u<<(2*bit),UINT32_MAX);assert(mi.regs[MI_INTR_MASK_REG]==irq && (cpu.cp0.regs[CP0_CAUSE_REG]&CP0_CAUSE_IP2));
        write_mi_regs(&mi,MI_INTR_MASK_REG*4,3u<<(2*bit),UINT32_MAX);assert(mi.regs[MI_INTR_MASK_REG]==irq);
        clear_rcp_interrupt(&mi,irq);assert(!mi.regs[MI_INTR_REG] && !(cpu.cp0.regs[CP0_CAUSE_REG]&CP0_CAUSE_IP2));
        write_mi_regs(&mi,MI_INTR_MASK_REG*4,1u<<(2*bit),UINT32_MAX);assert(!mi.regs[MI_INTR_MASK_REG]);
    }
    write_mi_regs(&mi,MI_INIT_MODE_REG*4,0x10f,UINT32_MAX);
    write_mi_regs(&mi,MI_INIT_MODE_REG*4,0x187,UINT32_MAX);
    assert(mi.regs[MI_INIT_MODE_REG]==0x8f);
    write_mi_regs(&mi,MI_INIT_MODE_REG*4,0x083,UINT32_MAX);
    assert(mi.regs[MI_INIT_MODE_REG]==0x0f);
    uint32_t dram[256]={0};struct rdram ram={0};ram.dram=dram;ram.dram_size=sizeof(dram);struct ri_controller ri;init_ri(&ri,&ram);poweron_ri(&ri);
    check_rcp_registers(&mi, &ri);
    check_ai_divider(&mi, &ri);
    event_type = 0;
    check_ai_control(&mi, &ri);
    check_ai_fetch_visibility(&mi, &ri);
    for(unsigned bits=0;bits<8;++bits){ri.regs[RI_ERROR_REG]=bits&1;ri.regs[RI_MODE_REG]=(bits&2)?8:0;ri.regs[RI_SELECT_REG]=(bits&4)?16:0;read_ri_regs(&ri,RI_CURRENT_LOAD_REG*4,&value);assert(value==(6|(bits&1)|((bits&2)?8:0)|((bits&4)?16:0)));}
    check_vi_line_interrupt();
    struct vi_controller vi;init_vi(&vi,48681812,60,&mi,NULL);poweron_vi(&vi);vi.regs[VI_V_SYNC_REG]=524;vi.regs[VI_H_SYNC_REG]=3093;vi.regs[VI_STATUS_REG]=2;
    uint64_t sum=0,numerator=UINT64_C(46875000)*525*3094,denominator=UINT64_C(48681812)*2;
    for(unsigned field=1;field<=1000;++field){vi_schedule_vertical_interrupt(&vi);assert(event_type==VI_INT && event_delay==vi.field_ticks);sum+=event_delay;assert(sum==numerator*field/denominator);cpu.cp0.count_clock+=event_delay;}
    vi.field_ticks=1000;vi.field_start_count_clock=0;vi.regs[VI_V_SYNC_REG]=9;cpu.cp0.count_clock=500;read_vi_regs(&vi,VI_CURRENT_REG*4,&value);assert(value==4);cpu.cp0.regs[CP0_COUNT_REG]=UINT32_MAX;read_vi_regs(&vi,VI_CURRENT_REG*4,&value);assert(value==4);
    write_vi_regs(&vi,VI_STATUS_REG*4,3,UINT32_MAX);write_vi_regs(&vi,VI_STATUS_REG*4,3,UINT32_MAX);write_vi_regs(&vi,VI_WIDTH_REG*4,320,UINT32_MAX);assert(status_changes==1 && width_changes==1);
    write_vi_regs(&vi,VI_WIDTH_REG*4,0xab000140,UINT32_MAX);assert(width_changes==1);
    write_vi_regs(&vi,VI_ORIGIN_REG*4,0xab123456,UINT32_MAX);read_vi_regs(&vi,VI_ORIGIN_REG*4,&value);assert(value==0x123456);
    write_vi_regs(&vi,VI_X_SCALE_REG*4,UINT32_MAX,UINT32_MAX);read_vi_regs(&vi,VI_X_SCALE_REG*4,&value);assert(value==0x0fff0fff);
    cpu.cp0.count_clock=607;read_vi_regs(&vi,VI_CURRENT_REG*4,&value);assert(value==4);
    cpu.cp0.count_clock=608;read_vi_regs(&vi,VI_CURRENT_REG*4,&value);assert(value==6);
    cpu.cp0.count_clock = 820;
    write_vi_regs(&vi, VI_STATUS_REG * 4, 0, 3);
    cpu.cp0.count_clock += 8;
    read_vi_regs(&vi, VI_CURRENT_REG * 4, &value);
    assert(value == 8); /* Sampled on blanking, not the last CPU read. */
    cpu.cp0.count_clock += 8;
    read_vi_regs(&vi, VI_CURRENT_REG * 4, &value);
    assert(value == 0);
    struct rdp_core dp={0};struct pi_controller pi;init_pi(&pi,get_cart,NULL,NULL,&mi,&ri,&dp);poweron_pi(&pi);
    for(unsigned direction=0;direction<2;++direction){
        write_pi_regs(&pi,PI_STATUS_REG*4,PI_STATUS_RESET,UINT32_MAX);
        assert(pi.short_dma_clock == 0);
        write_pi_regs(&pi,PI_DRAM_ADDR_REG*4,0x101,UINT32_MAX);write_pi_regs(&pi,PI_CART_ADDR_REG*4,0x10000001,UINT32_MAX);
        unsigned before=dma_calls;write_pi_regs(&pi,(direction?PI_RD_LEN_REG:PI_WR_LEN_REG)*4,15,UINT32_MAX);
        assert(dma_calls==before && event_type==PI_INT && event_delay>0 && (pi.regs[PI_STATUS_REG]&PI_STATUS_DMA_BUSY));
        assert(pi.regs[PI_DRAM_ADDR_REG]==0x100 && pi.regs[PI_CART_ADDR_REG]==0x10000000);
        write_pi_regs(&pi,PI_WR_LEN_REG*4,15,UINT32_MAX);assert(dma_calls==before && (pi.regs[PI_STATUS_REG]&PI_STATUS_ERROR));
        pi_end_of_dma_event(&pi);assert(!(pi.regs[PI_STATUS_REG]&PI_STATUS_DMA_BUSY) && (mi.regs[MI_INTR_REG]&MI_INTR_PI));
        assert(dma_calls==before+1 && pi.regs[PI_DRAM_ADDR_REG]==0x110 && pi.regs[PI_CART_ADDR_REG]==0x10000010);
        write_pi_regs(&pi,PI_STATUS_REG*4,PI_STATUS_CLR_INTR,UINT32_MAX);assert(!(mi.regs[MI_INTR_REG]&MI_INTR_PI));
        assert(pi.short_dma_clock == (direction ? 0 : cpu.cp0.count_clock));
    }
    check_pi_schedule(&mi, &ri, &dp);
    pi.regs[PI_STATUS_REG] = PI_STATUS_IO_BUSY;
    assert(!validate_pi_request(&pi));
    assert(pi.regs[PI_STATUS_REG] & PI_STATUS_ERROR);
    pi_end_of_dma_event(&pi);
    assert(pi.regs[PI_STATUS_REG] == PI_STATUS_ERROR && !(mi.regs[MI_INTR_REG] & MI_INTR_PI));
    write_pi_regs(&pi, PI_STATUS_REG * 4, PI_STATUS_RESET, UINT32_MAX);
    const unsigned before_reset = dma_calls;
    write_pi_regs(&pi,PI_CART_ADDR_REG*4,0x10000000,UINT32_MAX);
    write_pi_regs(&pi,PI_DRAM_ADDR_REG*4,0x100,UINT32_MAX);
    write_pi_regs(&pi,PI_WR_LEN_REG*4,15,UINT32_MAX);
    write_pi_regs(&pi,PI_STATUS_REG*4,PI_STATUS_RESET,UINT32_MAX);
    assert(event_type == 0 && dma_calls == before_reset && pi.pending_dma == PI_NO_DMA);
    uint32_t pif_mem[(PIF_ROM_SIZE + PIF_RAM_SIZE) / 4] = {0};
    uint32_t* pif_words = pif_mem + PIF_ROM_SIZE / 4;
    struct pif pif={.base=(uint8_t*)pif_mem, .ram=(uint8_t*)pif_words};struct si_controller si;init_si(&si,1234,&mi,&pif,&ri,&dp);poweron_si(&si);
    for(unsigned i=0;i<16;++i)dram[64+i]=0x10203000+i;
    write_si_regs(&si,SI_DRAM_ADDR_REG*4,0x103,UINT32_MAX);write_si_regs(&si,SI_PIF_ADDR_WR64B_REG*4,0x1fc007c0,UINT32_MAX);
    assert(event_type==SI_INT && event_delay==1234 && !pif_processes && pif_words[0]==0);
    assert(!(si.regs[SI_STATUS_REG] & SI_STATUS_DMA_ERROR));
    write_si_regs(&si,SI_DRAM_ADDR_REG*4,0x200,UINT32_MAX);
    assert(si.regs[SI_DRAM_ADDR_REG] == 0x100 && (si.regs[SI_STATUS_REG] & SI_STATUS_DMA_ERROR));
    unsigned before=event_count;write_si_regs(&si,SI_PIF_ADDR_WR64B_REG*4,0,UINT32_MAX);
    assert(event_count==before && si.regs[SI_PIF_ADDR_WR64B_REG] == 0x7c0);
    si_end_of_dma_event(&si);assert(pif_processes==1 && (mi.regs[MI_INTR_REG]&MI_INTR_SI));for(unsigned i=0;i<16;++i)assert(pif_words[i]==fromhl(dram[64+i]));
    read_si_regs(&si, SI_DRAM_ADDR_REG * 4, &value);assert(value == 0x138);
    read_si_regs(&si, SI_PIF_ADDR_RD64B_REG * 4, &value);assert(value == 0x7c0);
    read_si_regs(&si, SI_IO_READ_REG * 4, &value);assert(value == 0x1020300f);
    write_si_regs(&si,SI_STATUS_REG*4,0,UINT32_MAX);assert(!(mi.regs[MI_INTR_REG]&MI_INTR_SI));
    memset(dram+64,0,64);
    write_si_regs(&si,SI_DRAM_ADDR_REG*4,0x100,UINT32_MAX);
    write_si_regs(&si,SI_PIF_ADDR_RD64B_REG*4,0x1fc007c0,UINT32_MAX);
    write_si_regs(&si,SI_DRAM_ADDR_REG*4,0x200,UINT32_MAX);
    si_end_of_dma_event(&si);
    for(unsigned i=0;i<16;++i)assert(dram[64+i]==0x10203000+i);assert(pif_updates==1 && invalidations==2);
    pif_mem[PIF_ROM_SIZE / 4 - 1] = 0x89abcdef;
    write_si_regs(&si, SI_DRAM_ADDR_REG * 4, 0x105, UINT32_MAX);
    read_si_regs(&si, SI_DRAM_ADDR_REG * 4, &value);assert(value == 0x104);
    write_si_regs(&si, SI_PIF_ADDR_RD64B_REG * 4, 0x1fc007bd, UINT32_MAX);
    read_si_regs(&si, SI_PIF_ADDR_WR64B_REG * 4, &value);assert(value == 0x7bc);
    si_end_of_dma_event(&si);
    assert(dram[64] == 0x89abcdef);
    for (unsigned i=1; i<16; ++i) assert(dram[64+i] == 0x10203000+i-1);
    read_si_regs(&si, SI_DRAM_ADDR_REG * 4, &value);assert(value == 0x13c);
    read_si_regs(&si, SI_IO_WRITE_REG * 4, &value);assert(value == 0x1020300e);
    check_shared_sp_dma(&mi, &ri, &dp);

    /* Horizontal sync continues while the screen is blank. COUNT writes
     * must not affect the refresh bank, nor may it change when disabled. */
    ram.r4300 = &cpu;
    cpu.vi = &vi;
    vi.clock = 46875000;
    vi.regs[VI_H_SYNC_REG] = 1023;
    vi.regs[VI_STATUS_REG] = 0;
    cpu.cp0.count_clock = 0;
    write_ri_regs(&ri, RI_REFRESH_REG * 4, 0x20000, UINT32_MAX);
    cpu.cp0.count_clock = 1024;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x30000);
    cpu.cp0.regs[CP0_COUNT_REG] = 0;
    write_ri_regs(&ri, RI_REFRESH_REG * 4, 0, 0x20000);
    cpu.cp0.count_clock = 2048;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x10000);

    /* Sustained reads crossing HSYNC occupy the refresh register port.
     * A second read in that line cannot cancel the same edge twice. */
    cpu.cache_timing = 1;
    write_ri_regs(&ri, RI_REFRESH_REG * 4, 0x63634, UINT32_MAX);
    cpu.cp0.count_clock = 3052;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x63634);
    cpu.cp0.count_clock = 3073;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x63634);
    cpu.cp0.count_clock = 3074;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x63634);
    cpu.cp0.count_clock = 4076;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x63634);
    cpu.cp0.count_clock = 4097;
    read_ri_regs(&ri, RI_REFRESH_REG * 4, &value);
    assert(value == 0x73634);
    cpu.cache_timing = 0;
    cpu.cp0.count_clock = 2048;

    const uint8_t read_pad[] = { 0xff, 1, 4, 1, 0, 0, 0, 0, 0xfe };
    si.dma_duration = 0;
    for (unsigned connected = 0; connected < 2; ++connected) {
        Controls[0].Present = connected;
        memcpy(pif.ram, read_pad, sizeof(read_pad));
        write_si_regs(&si, SI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
        write_si_regs(&si, SI_PIF_ADDR_RD64B_REG * 4, 0x1fc007c0, UINT32_MAX);
        assert(event_type == SI_INT);
        if (connected) assert(event_delay >= 28000 && event_delay < 29000);
        else assert(event_delay >= 26000 && event_delay < 27000);
        si_end_of_dma_event(&si);
    }
    /* PIF processing can proceed after WR64B. An early RD64B overlaps
     * the gap, a late RD64B still owes the entire reply transfer. */
    unsigned immediate = event_delay;
    for (unsigned i = 0; i < 16; ++i) dram[64 + i] = fromhl(pif_words[i]);
    dram[79] = 1;
    const unsigned gaps[] = {0, 2048, 100000};
    for (unsigned i = 0; i < 3; ++i) {
        write_si_regs(&si, SI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
        write_si_regs(&si, SI_PIF_ADDR_WR64B_REG * 4, 0x1fc007c0, UINT32_MAX);
        cpu.cp0.count_clock += event_delay;
        si_end_of_dma_event(&si);
        cpu.cp0.count_clock += gaps[i];
        write_si_regs(&si, SI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
        write_si_regs(&si, SI_PIF_ADDR_RD64B_REG * 4, 0x1fc007c0, UINT32_MAX);
        if (i == 0) assert(event_delay == immediate);
        else if (i == 1) assert(event_delay == immediate - (gaps[i] - 128));
        else assert(event_delay < immediate - 2048 && event_delay > 20000);
        assert(!si.command_clock);
        si_end_of_dma_event(&si);
    }
    /* The timed SI exposes one doubleword at a time. The controller is
     * sampled once and the interrupt is held until after the final beat. */
    cpu.cache_timing = 1;
    write_si_regs(&si, SI_STATUS_REG * 4, 0, UINT32_MAX);
    for (unsigned i = 0; i < 16; ++i) {
        pif_words[i] = fromhl(0x55660000u + i);
        dram[64 + i] = 0;
    }
    unsigned updates = pif_updates;
    write_si_regs(&si, SI_DRAM_ADDR_REG * 4, 0x100, UINT32_MAX);
    write_si_regs(&si, SI_PIF_ADDR_RD64B_REG * 4, 0x1fc007c0, UINT32_MAX);
    uint64_t deadline = si.read_end_clock;
    for (unsigned beat = 1; beat <= 8; ++beat) {
        assert(si.read_beat == beat && event_type == SI_INT && event_delay);
        if (beat > 1) assert(event_delay == 192);
        cpu.cp0.count_clock += event_delay;
        cpu.cp0.regs[CP0_COUNT_REG] += event_delay;
        si_end_of_dma_event(&si);
        assert(si_write_beats == beat);
        assert(pif_updates == updates + 1 && !(mi.regs[MI_INTR_REG] & MI_INTR_SI));
        assert(si.regs[SI_STATUS_REG] & SI_STATUS_DMA_BUSY);
        assert(si.regs[SI_DRAM_ADDR_REG] == 0x100 + 8 * (beat < 8 ? beat : 7));
        for (unsigned i = 0; i < 16; ++i)
            assert(dram[64 + i] == (i < 2 * beat ? 0x55660000u + i : 0));
    }
    assert(event_delay && cpu.cp0.count_clock + event_delay == deadline);
    cpu.cp0.count_clock += event_delay;
    cpu.cp0.regs[CP0_COUNT_REG] += event_delay;
    si_end_of_dma_event(&si);
    assert(!si.read_beat && !(si.regs[SI_STATUS_REG] & SI_STATUS_DMA_BUSY));
    assert(pif_updates == updates + 1 && (mi.regs[MI_INTR_REG] & MI_INTR_SI));
    puts("RCP: MI IRQ masks, RI status, AI FIFO, VI field and half-line timing, PI and SI DMA passed.");return 0;
}
