/*
 * ega.c - planar EGA model: four 64K planes behind A000:0000, sequencer map
 * mask, graphics-controller write modes 0-3, read modes 0/1, latches, bit
 * mask, rotate/function, palette registers. Enough for a 1991 EGA game
 * (mode 0Dh 320x200 and 0Eh 640x200, 16 colours).
 */
#include "cpu.h"
#include "ega.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "portable.h"

static uint8_t plane[4][65536];
static uint8_t latch[4];
static uint8_t seq_idx, seq_map = 0x0F;
static uint8_t gc_idx, gc[9] = { 0, 0, 0, 0, 0, 0, 0x05, 0x0F, 0xFF };
static uint8_t crtc_idx, crtc[32];
static uint8_t attr_idx, attr_flip, attr_pal[16] = { 0,1,2,3,4,5,0x14,7,0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F };
static int g_mode = 3;
volatile int g_ega_dirty = 1;              /* screen may have changed since the last render */
/* VGA DAC: 256 x 6-bit RGB. Entries 0..63 start as the EGA rgbRGB table. */
static uint8_t dac[256][3];
static int dac_wr_idx, dac_rd_idx, dac_phase;
static int dac_init_done;
static void dac_init(void)
{
    if (dac_init_done) return; dac_init_done = 1;
    for (int c = 0; c < 64; c++) {
        dac[c][0] = (uint8_t)(((c >> 2 & 1) * 0x2A) + ((c >> 5 & 1) * 0x15));
        dac[c][1] = (uint8_t)(((c >> 1 & 1) * 0x2A) + ((c >> 4 & 1) * 0x15));
        dac[c][2] = (uint8_t)(((c & 1) * 0x2A) + ((c >> 3 & 1) * 0x15));
    }
}
void ega_dac_set(int i, int r, int g, int b) { dac_init(); g_ega_dirty = 1; dac[i & 255][0] = r & 63; dac[i & 255][1] = g & 63; dac[i & 255][2] = b & 63; }
void ega_dac_get(int i, int *r, int *g, int *b) { dac_init(); *r = dac[i & 255][0]; *g = dac[i & 255][1]; *b = dac[i & 255][2]; }
uint16_t g_ega_start;

void ega_set_palette_reg(int i, int v) { if (i >= 0 && i < 16) { attr_pal[i] = (uint8_t)(v & 0x3F); g_ega_dirty = 1; } }
int  ega_get_palette_reg(int i) { return i >= 0 && i < 16 ? attr_pal[i] : 0; }
void ega_set_page(int page)
{
    int sz = g_mode == 0x0D ? 0x2000 : g_mode == 0x0E ? 0x4000 : g_mode >= 0x11 ? 0xA000 : 0x8000;
    g_ega_start = (uint16_t)(page * sz);
}
int ega_graphics(void) { return (g_mode >= 0x0D && g_mode <= 0x10) || g_mode == 0x11 || g_mode == 0x12; }
int ega_mode(void) { return g_mode; }

extern uint8_t *g_vga_mem;
void ega_set_mode(int mode, int clear)
{
    g_mode = mode; g_ega_dirty = 1;
    if (mode == 0x13 && clear && g_vga_mem) memset(g_vga_mem + 0xA0000, 0, 64000);
    if (clear) memset(plane, 0, sizeof plane);
    seq_map = 0x0F; memset(gc, 0, sizeof gc); gc[6] = 0x05; gc[7] = 0x0F; gc[8] = 0xFF;
    g_ega_start = 0;
}

void ega_port_out(uint16_t port, uint8_t v)
{
    if (port == 0x3C0 || port == 0x3C9 || port == 0x3D5) g_ega_dirty = 1;
    switch (port) {
    case 0x3C0:
        if (!attr_flip) attr_idx = v & 0x1F; else if (attr_idx < 16) attr_pal[attr_idx] = v & 0x3F;
        attr_flip ^= 1; break;
    case 0x3C7: dac_rd_idx = v; dac_phase = 0; break;
    case 0x3C8: dac_wr_idx = v; dac_phase = 0; break;
    case 0x3C9: dac_init(); dac[dac_wr_idx & 255][dac_phase++] = v & 63;
                if (dac_phase == 3) { dac_phase = 0; dac_wr_idx++; } break;
    case 0x3C4: seq_idx = v & 7; break;
    case 0x3C5: if (seq_idx == 2) seq_map = v & 0x0F; break;
    case 0x3CE: gc_idx = v & 0x0F; break;
    case 0x3CF: if (gc_idx < 9) gc[gc_idx] = v; break;
    case 0x3D4: crtc_idx = v & 0x1F; break;
    case 0x3D5: crtc[crtc_idx] = v;
                g_ega_start = (uint16_t)((crtc[0x0C] << 8) | crtc[0x0D]); break;
    }
}

int ega_port_in(uint16_t port, uint8_t *v)
{
    switch (port) {
    case 0x3DA: attr_flip = 0; { static uint8_t t; t ^= 0x09; *v = t; } return 1;
    case 0x3C9: dac_init(); *v = dac[dac_rd_idx & 255][dac_phase++];
                if (dac_phase == 3) { dac_phase = 0; dac_rd_idx++; } return 1;
    case 0x3C5: *v = seq_idx == 2 ? seq_map : 0; return 1;
    case 0x3CF: *v = gc_idx < 9 ? gc[gc_idx] : 0; return 1;
    }
    return 0;
}

static inline int in_window(uint32_t a) { return ega_graphics() && a >= 0xA0000 && a < 0xB0000; }

static uint8_t rotr8(uint8_t v, int n) { n &= 7; return (uint8_t)((v >> n) | (v << (8 - n))); }

static unsigned g_wstat[4][4][2][4];   /* write mode, function, enable-set/reset?, map-mask class */
void ega_stats(void)
{
    for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (int c = 0; c < 2; c++) for (int d = 0; d < 4; d++)
        if (g_wstat[a][b][c][d]) fprintf(stderr, "  ega writes: mode %d fn %d setreset %d mapmask %s = %u\n", a, b, c,
            d == 0 ? "none" : d == 1 ? "one-plane" : d == 2 ? "all" : "some", g_wstat[a][b][c][d]);
}
int tgx_ivt_write8(uint32_t a, uint8_t v);    /* runtime16.c: hardware IRQ vector slots */
int tgx_ivt_read8(uint32_t a, uint8_t *v);
int recomp_mem_write8(CPU *cpu, uint32_t addr, uint8_t val)
{
    (void)cpu;
    if (addr < 0x200) return tgx_ivt_write8(addr, val);
    if (!in_window(addr)) return 0;
    { int m = seq_map, pc = __builtin_popcount(m); g_wstat[gc[5] & 3][(gc[3] >> 3) & 3][gc[1] ? 1 : 0][pc == 0 ? 0 : pc == 1 ? 1 : pc == 4 ? 2 : 3]++; }
    uint16_t off = (uint16_t)(addr - 0xA0000);
    {   /* debug: TGX_EGABT=n prints who makes write number n (and the 3 after it) */
        static long nth = -2, cnt; if (nth == -2) { const char *e = getenv("TGX_EGABT"); nth = e ? atol(e) : -1; }
        if (nth >= 0 && cnt >= nth && cnt < nth + 4) { fprintf(stderr, "[egabt] write %ld at A000:%04X = %02X wm=%d map=%X bm=%02X\n", cnt, off, val, gc[5] & 3, seq_map, gc[8]);
            void *bt[6]; int n = backtrace(bt, 6); backtrace_symbols_fd(bt + 1, n - 1, 2); }
        cnt++;
    }
    int wm = gc[5] & 3, fn = (gc[3] >> 3) & 3;
    uint8_t out[4];
    for (int p = 0; p < 4; p++) {
        uint8_t d;
        switch (wm) {
        case 0: d = (gc[1] >> p & 1) ? ((gc[0] >> p & 1) ? 0xFF : 0x00) : rotr8(val, gc[3]); break;
        case 1: d = latch[p]; break;
        case 2: d = (val >> p & 1) ? 0xFF : 0x00; break;
        default: d = (gc[0] >> p & 1) ? 0xFF : 0x00; break;
        }
        uint8_t bm = gc[8];
        if (wm == 3) bm &= rotr8(val, gc[3]);
        if (wm != 1) {
            switch (fn) { case 1: d &= latch[p]; break; case 2: d |= latch[p]; break; case 3: d ^= latch[p]; break; }
        }
        out[p] = wm == 1 ? d : (uint8_t)((d & bm) | (latch[p] & ~bm));
    }
    for (int p = 0; p < 4; p++) if (seq_map >> p & 1) plane[p][off] = out[p];
    g_ega_dirty = 1;
    return 1;
}

int recomp_mem_read8(CPU *cpu, uint32_t addr, uint8_t *outv)
{
    (void)cpu;
    if (addr < 0x200) return tgx_ivt_read8(addr, outv);
    if (!in_window(addr)) return 0;
    uint16_t off = (uint16_t)(addr - 0xA0000);
    for (int p = 0; p < 4; p++) latch[p] = plane[p][off];
    if (!(gc[5] & 8)) { *outv = latch[gc[4] & 3]; return 1; }      /* read mode 0 */
    uint8_t r = 0xFF;                                               /* read mode 1: colour compare */
    for (int p = 0; p < 4; p++) if (gc[7] >> p & 1) {
        uint8_t want = (gc[2] >> p & 1) ? 0xFF : 0x00;
        r &= (uint8_t)~(latch[p] ^ want);
    }
    *outv = r; return 1;
}

#define DAC8(v) ((uint8_t)(((v) << 2) | ((v) >> 4)))   /* 6-bit DAC -> 8-bit, as VGA hardware/DOSBox do */
static void rgb(int c, uint8_t *o)
{
    o[0] = (uint8_t)(((c >> 2 & 1) * 0xAA) + ((c >> 5 & 1) * 0x55));
    o[1] = (uint8_t)(((c >> 1 & 1) * 0xAA) + ((c >> 4 & 1) * 0x55));
    o[2] = (uint8_t)(((c & 1) * 0xAA) + ((c >> 3 & 1) * 0x55));
}

uint8_t *g_vga_mem;                     /* guest memory, for mode 13h (linear A000:0) */

/* Mouse pointer, drawn by the "driver" into the composed frame only (never into guest
 * video memory): result = (pixel AND screen mask) XOR cursor mask, per pixel. Default
 * shape is the Microsoft driver's arrow. */
static volatile int cur_vis, cur_x, cur_y, cur_hx, cur_hy;
static uint16_t cur_m[32] = {
    0x3FFF,0x1FFF,0x0FFF,0x07FF,0x03FF,0x01FF,0x00FF,0x007F,0x003F,0x001F,0x01FF,0x10FF,0x30FF,0xF87F,0xF87F,0xFC7F,
    0x0000,0x4000,0x6000,0x7000,0x7800,0x7C00,0x7E00,0x7F00,0x7F80,0x7C00,0x6C00,0x4600,0x0600,0x0300,0x0300,0x0000 };
void ega_set_cursor(int v, int x, int y) { if (v != cur_vis || (v && (x != cur_x || y != cur_y))) g_ega_dirty = 1; cur_vis = v; cur_x = x; cur_y = y; }
void ega_set_cursor_shape(const uint16_t m[32], int hx, int hy) { memcpy(cur_m, m, sizeof cur_m); cur_hx = hx; cur_hy = hy; g_ega_dirty = 1; }
static void draw_cursor(uint8_t *idx, int w, int h)
{
    if (!cur_vis) return;
    for (int r = 0; r < 16; r++) for (int c = 0; c < 16; c++) {
        int x = cur_x - cur_hx + c, y = cur_y - cur_hy + r;
        if (x < 0 || y < 0 || x >= w || y >= h) continue;
        int am = cur_m[r] >> (15 - c) & 1, xm = cur_m[16 + r] >> (15 - c) & 1;
        uint8_t *p = idx + y * w + x;
        *p = (uint8_t)((am ? *p : 0) ^ (xm ? 0x0F : 0));
    }
}

/* Compose the visible screen into out: RGB24 (>= 640*480*3), or XRGB8888 words when
 * g_out32 is set (ega_render_xrgb, >= 640*480*4). 0 on success. */
static int g_out32;
int ega_render_rgb(uint8_t *out, int *pw, int *ph)
{
    dac_init();
    g_ega_dirty = 0;
    if (g_mode == 0x13 && g_vga_mem) {        /* 320x200x256, straight DAC lookup */
        g_ega_dirty = 1;                       /* mode 13h writes bypass the hook: always re-render */
        *pw = 320; *ph = 200;
        static uint8_t idx[64000];
        memcpy(idx, g_vga_mem + 0xA0000, 64000); draw_cursor(idx, 320, 200);
        for (int i = 0; i < 64000; i++) { uint8_t *d = dac[idx[i]];
            if (g_out32) ((uint32_t *)out)[i] = 0xFF000000u | (uint32_t)DAC8(d[0]) << 16 | (uint32_t)DAC8(d[1]) << 8 | DAC8(d[2]);
            else { out[i * 3] = DAC8(d[0]); out[i * 3 + 1] = DAC8(d[1]); out[i * 3 + 2] = DAC8(d[2]); } }
        return 0;
    }
    if (!ega_graphics()) return -1;
    int w = g_mode == 0x0D ? 320 : 640, h = g_mode == 0x10 ? 350 : g_mode >= 0x11 ? 480 : 200;
    *pw = w; *ph = h;
    int bpl = w / 8;
    static uint8_t idx[640 * 480];
    static uint64_t spread[256];                 /* byte -> 8 pixels, bit 0 of each, MSB first */
    if (!spread[1]) for (int b = 0; b < 256; b++) { uint64_t v = 0; for (int k = 0; k < 8; k++) if (b >> (7 - k) & 1) v |= (uint64_t)1 << (8 * k); spread[b] = v; }
    for (int y = 0; y < h; y++) {
        uint16_t o = (uint16_t)(g_ega_start + y * bpl);
        uint8_t *row = idx + y * w;
        for (int xb = 0; xb < bpl; xb++, o++, row += 8) {
            uint64_t v = spread[plane[0][o]] | spread[plane[1][o]] << 1 | spread[plane[2][o]] << 2 | spread[plane[3][o]] << 3;
            memcpy(row, &v, 8);                  /* little-endian: byte k = pixel k */
        }
    }
    draw_cursor(idx, w, h);
    uint8_t lut[16][3];                                    /* attribute palette -> DAC -> RGB, once per frame */
    for (int c = 0; c < 16; c++) { uint8_t *d = dac[attr_pal[c]]; lut[c][0] = DAC8(d[0]); lut[c][1] = DAC8(d[1]); lut[c][2] = DAC8(d[2]); }
    if (g_out32) {                                         /* XRGB8888 for the window: no conversion in SDL */
        uint32_t l32[16]; for (int c = 0; c < 16; c++) l32[c] = 0xFF000000u | (uint32_t)lut[c][0] << 16 | (uint32_t)lut[c][1] << 8 | lut[c][2];
        uint32_t *o32 = (uint32_t *)out;
        for (int i = 0; i < w * h; i++) o32[i] = l32[idx[i]];
    } else
        for (int i = 0; i < w * h; i++) { uint8_t *l = lut[idx[i]]; out[i * 3] = l[0]; out[i * 3 + 1] = l[1]; out[i * 3 + 2] = l[2]; }
    return 0;
}

int ega_render_xrgb(uint32_t *out, int *w, int *h) { g_out32 = 1; int r = ega_render_rgb((uint8_t *)out, w, h); g_out32 = 0; return r; }

int ega_dump_ppm(const char *path)
{
    static uint8_t buf[640 * 480 * 3]; int w, h;
    if (ega_render_rgb(buf, &w, &h)) return -1;
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h); fwrite(buf, 3, (size_t)w * h, f);
    fclose(f); return 0;
}

/* debug: dump the raw planes (4 x 64K) for offline inspection */
int ega_dump_planes(const char *path)
{
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    fwrite(plane, 1, sizeof plane, f); fclose(f); return 0;
}
