/*
 * sb.c - Sound Blaster 2.0 DSP, 8237 DMA controller and 8259 PIC mask, for the
 * lifted TGX.EXE.
 *
 * Treasure Galaxy! finds the card from BLASTER (A220 I7 D1, set in the
 * environment by the loader), checks it with DSP reset / E0h / E1h, probes the
 * IRQ with F2h and the DMA channel with a one-byte 24h (ADC) transfer, then
 * plays 8-bit mono through auto-init DMA: 40h (time constant), 48h (block
 * size, 2000 bytes), 1Ch (start), D0h (halt), D1h/D3h (speaker on/off). Every
 * finished block raises IRQ 7; the game's handler refills the half it just
 * played.
 *
 * The DMA engine runs on the guest thread from recomp_tick: it moves the bytes
 * that are due by host time out of guest memory into the audio mixer (with the
 * host time each sample is due), counts the DMA channel down like the real
 * 8237, and raises the IRQ at the end of each block. Reading guest memory only
 * on the guest thread keeps the audio thread away from guest state.
 */
#include "sb.h"
#include "audio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>   /* MinGW-w64: clock_gettime comes with winpthreads (pthread_time.h) */
#include <time.h>

#define SB_BASE 0x220
#define SB_IRQ  7
#define SB_DMA  1

static double host_us(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}
static int g_log = -1;
#define LOG(...) do { if (g_log) fprintf(stderr, __VA_ARGS__); } while (0)

/* ---------- 8237 DMA (channels 0-3) ---------- */
static struct { uint16_t base_addr, base_cnt, addr, cnt; uint8_t page, mode, masked; } g_dma[4];
static int g_dma_ff;                 /* byte-pointer flip-flop */
static uint8_t g_dma_status;         /* TC bits 0-3 */
static const uint16_t page_port[4] = { 0x87, 0x83, 0x81, 0x82 };

/* ---------- 8259 PIC ---------- */
static uint8_t g_pic_mask = 0xB8;    /* BIOS default: IRQ 3,4,5,7 masked */
static int g_irq_pending;

/* ---------- DSP ---------- */
static uint8_t g_out[16]; static int g_nout, g_rout;      /* DSP read FIFO */
static int g_reset_hi;
static uint8_t g_cmd; static int g_need, g_have; static uint8_t g_arg[3];
static unsigned g_tc = 0xA6;         /* time constant -> rate = 1e6 / (256 - tc) */
static unsigned g_block = 0x7FF;     /* auto-init block size - 1 */
static int g_speaker;
static struct {
    int active, autoinit, adc, paused;
    unsigned len;                     /* bytes per block */
    unsigned done;                    /* bytes of the current block transferred */
    double t0, rate;                  /* host time of byte 0 of the current block; bytes/s */
} g_x;

static void out_push(uint8_t v) { if (g_nout - g_rout < 16) g_out[g_nout++ & 15] = v; }

static double rate_of_tc(void) { return 1e6 / (double)(256 - (g_tc & 0xFF)); }

static void xfer_start(unsigned len, int autoinit, int adc)
{
    g_x.active = 1; g_x.autoinit = autoinit; g_x.adc = adc; g_x.paused = 0;
    g_x.len = len ? len : 1; g_x.done = 0; g_x.rate = rate_of_tc(); g_x.t0 = host_us();
    LOG("[sb] start %s%s len=%u rate=%.0f dma addr=%05X cnt=%u\n", adc ? "ADC" : "DAC", autoinit ? " auto-init" : "",
        g_x.len, g_x.rate, ((unsigned)g_dma[SB_DMA].page << 16) | g_dma[SB_DMA].addr, g_dma[SB_DMA].cnt + 1u);
}

static void dsp_command(uint8_t v)
{
    if (g_need) {                     /* argument byte */
        g_arg[g_have++] = v;
        if (g_have < g_need) return;
        g_need = 0;
        switch (g_cmd) {
        case 0x10: audio_sb_direct(g_arg[0], host_us()); break;
        case 0x14: xfer_start((unsigned)(g_arg[0] | g_arg[1] << 8) + 1, 0, 0); break;
        case 0x24: xfer_start((unsigned)(g_arg[0] | g_arg[1] << 8) + 1, 0, 1); break;
        case 0x40: g_tc = g_arg[0]; break;
        case 0x48: g_block = (unsigned)(g_arg[0] | g_arg[1] << 8); break;
        case 0xE0: out_push((uint8_t)~g_arg[0]); break;
        case 0xE4: break;
        }
        return;
    }
    g_cmd = v; g_have = 0;
    switch (v) {
    case 0x10: g_need = 1; break;
    case 0x14: case 0x24: case 0x48: g_need = 2; break;
    case 0x40: case 0xE0: case 0xE4: g_need = 1; break;
    case 0x1C: xfer_start(g_block + 1, 1, 0); break;
    case 0x2C: xfer_start(g_block + 1, 1, 1); break;
    case 0x20: out_push(0x80); break;                  /* direct ADC: silence */
    case 0xD0: if (g_x.active && !g_x.paused) { g_x.paused = 1; LOG("[sb] halt\n"); } break;
    case 0xD4: if (g_x.active && g_x.paused) { g_x.paused = 0; g_x.t0 = host_us() - g_x.done * 1e6 / g_x.rate; } break;
    case 0xD1: g_speaker = 1; audio_sb_speaker(1); break;
    case 0xD3: g_speaker = 0; audio_sb_speaker(0); break;
    case 0xD8: out_push(g_speaker ? 0xFF : 0x00); break;
    case 0xDA: g_x.autoinit = 0; break;                /* finish the current block, then stop */
    case 0xE1: out_push(0x02); out_push(0x01); break;  /* DSP 2.01: auto-init DMA */
    case 0xE8: out_push(0); break;
    case 0xF2: g_irq_pending = 1; LOG("[sb] F2: IRQ %d requested\n", SB_IRQ); break;
    default: LOG("[sb] DSP command %02X ignored\n", v);
    }
}

int sb_present = 1;                  /* 0: no card (--speaker / --nosound): DSP ports float, no BLASTER */
int sb_port_in(uint16_t port, uint8_t *v)
{
    if (!sb_present && port >= SB_BASE && port < SB_BASE + 0x10) return 0;
    if (g_log < 0) g_log = getenv("TGX_SBLOG") != NULL;
    if (port >= SB_BASE && port < SB_BASE + 0x10) {
        switch (port - SB_BASE) {
        case 0x0A: *v = g_rout < g_nout ? g_out[g_rout++ & 15] : 0xFF; if (g_rout == g_nout) g_rout = g_nout = 0; return 1;
        case 0x0C: *v = 0x7F; return 1;                         /* write buffer ready */
        case 0x0E: *v = g_rout < g_nout ? 0xFF : 0x7F; return 1; /* data available; also acknowledges the 8-bit IRQ */
        case 0x06: *v = 0xFF; return 1;
        case 0x08: case 0x09: return 0;                         /* OPL: the mixer's FM chip */
        default: *v = 0xFF; return 1;
        }
    }
    if (port <= 0x0F) {
        int ch = (port >> 1) & 3;
        if (port < 8) {
            uint16_t r = (port & 1) ? g_dma[ch].cnt : g_dma[ch].addr;
            *v = (uint8_t)(g_dma_ff ? r >> 8 : r); g_dma_ff ^= 1; return 1;
        }
        if (port == 0x08) { *v = g_dma_status; g_dma_status &= 0xF0; return 1; }
        *v = 0xFF; return 1;
    }
    for (int ch = 0; ch < 4; ch++) if (port == page_port[ch]) { *v = g_dma[ch].page; return 1; }
    if (port == 0x21) { *v = g_pic_mask; return 1; }
    return 0;
}

int sb_port_out(uint16_t port, uint8_t v)
{
    if (g_log < 0) { const char *e = getenv("TGX_SBLOG"); g_log = e ? atoi(e) : 0; if (e && !g_log) g_log = 1; }
    if (g_log >= 2 && ((port >= SB_BASE && port < SB_BASE + 0x10 && port != SB_BASE + 8 && port != SB_BASE + 9) || port <= 0x0F || port == 0x83 || port == 0x21))
        fprintf(stderr, "[sbio] %.3f out %03X = %02X\n", host_us() / 1e6, port, v);
    if (!sb_present && port >= SB_BASE && port < SB_BASE + 0x10) return 0;
    if (port >= SB_BASE && port < SB_BASE + 0x10) {
        switch (port - SB_BASE) {
        case 0x06:
            if (v & 1) g_reset_hi = 1;
            else if (g_reset_hi) {                              /* reset: AAh to read, transfers stop */
                g_reset_hi = 0; g_nout = g_rout = 0; out_push(0xAA); g_need = 0;
                g_x.active = 0; g_speaker = 0; audio_sb_speaker(0); g_tc = 0xA6;
            }
            return 1;
        case 0x0C: dsp_command(v); return 1;
        case 0x08: case 0x09: return 0;                         /* OPL */
        default: return 1;
        }
    }
    if (port <= 0x0F) {
        int ch = (port >> 1) & 3;
        if (port < 8) {
            uint16_t *b = (port & 1) ? &g_dma[ch].base_cnt : &g_dma[ch].base_addr;
            *b = g_dma_ff ? (uint16_t)((*b & 0x00FF) | v << 8) : (uint16_t)((*b & 0xFF00) | v);
            if (port & 1) g_dma[ch].cnt = g_dma[ch].base_cnt; else g_dma[ch].addr = g_dma[ch].base_addr;
            g_dma_ff ^= 1; return 1;
        }
        switch (port) {
        case 0x0A: g_dma[v & 3].masked = (v >> 2) & 1; return 1;
        case 0x0B: g_dma[v & 3].mode = v; return 1;
        case 0x0C: g_dma_ff = 0; return 1;
        case 0x0D: for (int c = 0; c < 4; c++) g_dma[c].masked = 1; g_dma_ff = 0; return 1;
        case 0x0E: for (int c = 0; c < 4; c++) g_dma[c].masked = 0; return 1;
        case 0x0F: for (int c = 0; c < 4; c++) g_dma[c].masked = (v >> c) & 1; return 1;
        default: return 1;
        }
    }
    for (int ch = 0; ch < 4; ch++) if (port == page_port[ch]) { g_dma[ch].page = v; return 1; }
    if (port == 0x21) { g_pic_mask = v; return 1; }
    if (port == 0x20) return 1;                                 /* EOI */
    return 0;
}

/* Move one byte through DMA channel SB_DMA. Returns 0 when the channel cannot transfer. */
static int dma_byte(uint8_t *mem, uint8_t *val, int to_mem)
{
    __typeof__(g_dma[0]) *d = &g_dma[SB_DMA];
    if (d->masked) return 0;
    uint32_t a = ((uint32_t)d->page << 16) | d->addr;
    if (to_mem) mem[a & 0xFFFFF] = *val; else *val = mem[a & 0xFFFFF];
    d->addr = (d->mode & 0x20) ? (uint16_t)(d->addr - 1) : (uint16_t)(d->addr + 1);
    if (d->cnt-- == 0) {                                        /* terminal count */
        g_dma_status |= (uint8_t)(1 << SB_DMA);
        if (d->mode & 0x10) { d->addr = d->base_addr; d->cnt = d->base_cnt; }
        else { d->masked = 1; d->cnt = 0xFFFF; }
    }
    return 1;
}

int sb_tick(uint8_t *mem)
{
    if (g_x.active && !g_x.paused) {
        double now = host_us();
        double due = (now - g_x.t0) * g_x.rate / 1e6;              /* bytes of this block due by now */
        if (due > g_x.len) due = g_x.len;
        uint8_t buf[4096]; unsigned n = 0, first = g_x.done;
        while (g_x.done < (unsigned)due && n < sizeof buf) {
            uint8_t b = 0x80;
            if (!dma_byte(mem, &b, g_x.adc)) break;
            buf[n++] = b; g_x.done++;
        }
        if (n && !g_x.adc) audio_sb_samples(buf, (int)n, g_x.t0 + first * 1e6 / g_x.rate, g_x.rate);
        if (g_log >= 3 && n) {                               /* level per second: peak |sample - 80h| */
            static double sec; static int pk; for (unsigned i = 0; i < n; i++) { int d = buf[i] - 128; if (d < 0) d = -d; if (d > pk) pk = d; }
            if (now - sec > 1e6) { fprintf(stderr, "[sblvl] %.0f peak %d\n", now / 1e6, pk); pk = 0; sec = now; } }
        if (g_x.done >= g_x.len) {                              /* block finished: IRQ */
            g_irq_pending = 1;
            if (g_x.autoinit) { g_x.t0 += g_x.len * 1e6 / g_x.rate; g_x.done = 0;
                                if (now - g_x.t0 > 200000.0) g_x.t0 = now; }   /* never replay a long stall */
            else g_x.active = 0;
        } else if (n == 0 && g_dma[SB_DMA].masked && now - g_x.t0 > g_x.len * 1e6 / g_x.rate + 100000.0) {
            g_x.active = 0;                                     /* DMA never unmasked: give up on this block */
        }
    }
    if (g_irq_pending && !(g_pic_mask & (1 << SB_IRQ))) { g_irq_pending = 0;
        if (g_log >= 3) fprintf(stderr, "[sbirq] %.3f IRQ%d dma addr=%04X cnt=%04X\n", host_us() / 1e6, SB_IRQ, g_dma[SB_DMA].addr, g_dma[SB_DMA].cnt);
        return 8 + SB_IRQ; }
    return -1;
}
