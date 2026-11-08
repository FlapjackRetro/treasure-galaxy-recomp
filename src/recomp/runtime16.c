/*
 * runtime16.c - DOS / BIOS / PC hardware model for the lifted TGX.EXE
 * (Treasure Galaxy!, Borland C++ 1991, large model, VGA mode 12h).
 *
 * Structure follows sp00nznet/dinopark's runtime (MIT), trimmed to what a
 * Turbo C 2.0 large-model program needs and written without that project's
 * debugging scaffolding. Image lives at linear 0 (load segment 0), so
 * `segment * 16 + offset` of the original program is the memory address.
 *
 * Environment variables:
 *   TGX_TRACE=1    log every DOS/BIOS call and dispatch miss
 *   TGX_SECONDS=n  watchdog; exit after n seconds (default 20)
 *   TGX_KEYS=...   scripted keystrokes, one ASCII char per key press
 */
#include "runtime16.h"
#include "image_id.h"
#include "x87.h"

#ifdef X87_SHARED
X87State g_x87 = { {0}, 0, 0, 0x037F };
#endif
#include "ega.h"
#include "frontend.h"
#include "audio.h"
#include "sb.h"
#include <ctype.h>
#include <math.h>
#include <dirent.h>
#include "portable.h"
#include <pthread.h>
#include <setjmp.h>
#ifndef _WIN32
#include <signal.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOADSEG   0x0000
#define DGROUP    0x2B33          /* TGX.EXE startup: mov dx, 2B33h */
#define PSP_SEG   0x9F00
#define ENV_SEG   0x9F10
#define TOP_SEG   0xA000
#define LOL_SEG   0x9E00          /* DOS List of Lists (only [-2] = first MCB is filled in) */
#define MCB_SEG   (PSP_SEG - 1)   /* one MCB: ours, the last ('Z'), owning itself like a shell */
#define MAX_FILES 32
static uint8_t g_kbd_latch;       /* last scan code the 'keyboard controller' delivered (port 60h) */
#define BIOS_SEG  0xF000          /* default vectors point at a ROM iret */
#define BIOS_IRET 0xFF53

int tgx_exit_code = 0;
static CPU *g_cpu;
static jmp_buf g_exit_jmp;
static int g_trace;
static char g_game_dir[260] = ".";
static FILE *g_files[MAX_FILES];

/* ---------- sound device ----------
 * What TGX.EXE is told on its command line: 2 = -SB (Sound Blaster, default), 1 = -SI
 * (PC speaker), 0 = -SN (off). The Sound Blaster itself is always present (BLASTER). */
int tgx_sound_device = 2;

static uint32_t mem_r32(CPU *c, uint32_t a) { return (uint32_t)c->mem[a] | (uint32_t)c->mem[a+1] << 8 | (uint32_t)c->mem[a+2] << 16 | (uint32_t)c->mem[a+3] << 24; }
static uint16_t g_dta_seg = PSP_SEG, g_dta_off = 0x80;
/* Interrupt vectors. The program image is loaded at linear 0, so the real IVT area is
 * program code/data (Borland keeps DGROUP at cs:0291h = vector A4h's slot); the table
 * lives here instead. The Sound Blaster library writes its IRQ handler straight into
 * 0000:(vector*4) with DS=0, so guest byte accesses to the hardware IRQ slots (vectors
 * 08h-0Fh at 20h-3Fh, 70h-77h at 1C0h-1DFh) are routed to this table by the memory hook. */
static uint16_t g_vec_seg[256], g_vec_off[256];
#define VEC_OFF(v) g_vec_off[(v) & 0xFF]
#define VEC_SEG(v) g_vec_seg[(v) & 0xFF]
static void set_vec(int v, uint16_t seg, uint16_t off) { g_vec_seg[v & 0xFF] = seg; g_vec_off[v & 0xFF] = off; }
static int ivt_slot(uint32_t a) { return (a >= 0x20 && a < 0x40) || (a >= 0x1C0 && a < 0x1E0); }
int tgx_ivt_write8(uint32_t a, uint8_t v)
{
    if (!ivt_slot(a)) return 0;
    uint16_t *w = (a & 2) ? &g_vec_seg[a >> 2] : &g_vec_off[a >> 2];
    *w = (a & 1) ? (uint16_t)((*w & 0x00FF) | v << 8) : (uint16_t)((*w & 0xFF00) | v);
    return 1;
}
int tgx_ivt_read8(uint32_t a, uint8_t *v)
{
    if (!ivt_slot(a)) return 0;
    uint16_t w = (a & 2) ? g_vec_seg[a >> 2] : g_vec_off[a >> 2];
    *v = (a & 1) ? (uint8_t)(w >> 8) : (uint8_t)w;
    return 1;
}
/* Conventional memory. The image sits at linear 0 and Borland's heap grows up from the end of
 * the stack (~39F5h) by resizing the PSP block (INT 21h/4Ah), so that block's top is the heap's
 * top. It must stop below the DOS structures at LOL_SEG (List of Lists, MCB, PSP, environment)
 * and VGA memory at A000h: a heap that ran on into them corrupted the PSP and spilled data into
 * the bit planes (Day Dock's problem setup crashed that way). Limit: 9E00h, ~400 KB of heap,
 * more than a 640 KB machine left the game. INT 21h/48h gets a small arena of its own between
 * the List of Lists and the MCB (the startup allocates and frees one paragraph there). */
#define HEAP_TOP   LOL_SEG
#define ARENA_LO   (LOL_SEG + 0x02)
#define ARENA_HI   MCB_SEG
static uint16_t g_alloc_seg = ARENA_LO;
static unsigned g_alloc_live;
static uint8_t  g_video_mode = 3;
static unsigned g_dos_calls;

static void trace(const char *fmt, ...)
{
    if (!g_trace) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

void recomp_div0(const char *kind)
{
    static int fired;
    if (fired++ < 6) fprintf(stderr, "[DIV0] guest %s by zero; registers left unchanged\n", kind);
}

void tgx_set_game_dir(const char *dir) { snprintf(g_game_dir, sizeof g_game_dir, "%s", dir); }

/* ---------- guest strings and files ---------- */

static void guest_str(CPU *cpu, uint16_t seg, uint16_t off, char *out, int max)
{
    uint32_t a = seg_off(seg, off); int i = 0;
    for (; i < max - 1 && cpu->mem[a + i]; i++) out[i] = (char)cpu->mem[a + i];
    out[i] = 0;
}

/* "A:\TLC\ON\NEP000.DAT" -> <game_dir>/NEP000.DAT, case-insensitive match. */
static FILE *open_game_file(const char *dosname, const char *mode)
{
    const char *base = dosname;
    for (const char *p = dosname; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
    char path[600];
    snprintf(path, sizeof path, "%s/%s", g_game_dir, base);
    FILE *f = fopen(path, mode);
    if (f) return f;
    DIR *d = opendir(g_game_dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) if (!strcasecmp(e->d_name, base)) {
            snprintf(path, sizeof path, "%s/%s", g_game_dir, e->d_name);
            closedir(d); return fopen(path, mode);
        }
        closedir(d);
    }
    return NULL;
}

static void dos_fail(CPU *cpu, uint16_t err) { cpu->ax = err; cpu->flags |= FLAG_CF; }
static void dos_ok(CPU *cpu) { cpu->flags &= (uint16_t)~FLAG_CF; }

/* ---------- time ---------- */

static uint64_t host_ms(void)     /* 64-bit: unsigned long is 32 bits on Windows */
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static uint64_t host_us(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* ---------- guest speed ----------
 * The guest runs at most tgx_mhz million (estimated) original instructions per second;
 * when it gets ahead of the wall clock it sleeps. 0 = unlimited. Game timing comes from
 * the timer interrupt either way; this only stops idle/polling loops from spinning a
 * host core flat out. */
unsigned tgx_mhz = 0;
unsigned long g_pace_behind;                 /* times the guest fell >50 ms behind its cap (cap too low if this climbs) */
uint64_t g_recomp_icount;
static void pace_guest(void)
{
    static uint64_t base_us, base_ic;
    if (!tgx_mhz) return;
    uint64_t now = host_us();
    if (!base_us) { base_us = now; base_ic = g_recomp_icount; return; }
    double due_us = (double)(g_recomp_icount - base_ic) / tgx_mhz;     /* when this many instructions are due */
    double ahead = due_us - (double)(now - base_us);
    if (ahead > 2000.0) {                                              /* sleep off anything over 2 ms */
        tgx_usleep((unsigned)(ahead > 50000.0 ? 50000.0 : ahead));
    } else if (ahead < -50000.0) {                                     /* behind (host stalled or slow code): don't bank credit */
        base_us = now; base_ic = g_recomp_icount; g_pace_behind++;
    }
}
/* ---------- idle polling ----------
 * The game's main loop asks "mouse moved? key ready?" (INT 33h/03h, INT 16h/01h) thousands
 * of times a second between timer ticks. A poll that finds nothing new is idle time: allow
 * at most one such poll per millisecond and sleep off the rest, so an idle game uses almost
 * no CPU while real work (decoding a scene) still runs at full host speed. */
extern int g_recomp_tick_budget;
static void idle_poll(void)
{
    static uint64_t last_us; static unsigned burst;
    uint64_t now = host_us();
    if (now - last_us < 1000) {
        if (++burst >= 2) {
            tgx_usleep((unsigned)(1000 - (now - last_us))); now = host_us(); burst = 0;
            g_recomp_tick_budget = 0;            /* time passed: run the timer/DMA/frame tick at the next back-edge */
        }
    } else burst = 0;
    last_us = now;
}
static unsigned long bios_ticks(void) { return (unsigned long)(host_ms() * 182u / 10000u); }   /* 18.2 Hz */


/* ---------- XMS (HIMEM.SYS) ----------
 * Treasure Galaxy! refuses to start without an extended memory manager and keeps its
 * graphics in extended memory blocks (EMBs). INT 2Fh 4300h/4310h report a driver whose
 * entry point is a magic far address (F000:FF60); dispatch_far routes a call there to
 * tgx_xms(). EMBs are host buffers; function 0Bh copies between them and conventional
 * memory (handle 0 = real-mode seg:off). */
#define XMS_TOTAL_KB 15360u                      /* 15 MB, like a 16 MB machine */
#define XMS_HANDLES  64
static struct { uint8_t *p; uint32_t kb; int used, locks; } g_emb[XMS_HANDLES + 1];
static uint32_t xms_used_kb(void) { uint32_t n = 0; for (int i = 1; i <= XMS_HANDLES; i++) if (g_emb[i].used) n += g_emb[i].kb; return n; }
static uint8_t *xms_ptr(CPU *cpu, uint16_t h, uint32_t off, uint32_t len)
{
    if (h == 0) { uint32_t a = (((off >> 16) & 0xFFFF) << 4) + (off & 0xFFFF); return a + len <= 0x110000 ? cpu->mem + a : NULL; }
    if (h > XMS_HANDLES || !g_emb[h].used || off + len > g_emb[h].kb * 1024u || off + len < off) return NULL;
    return g_emb[h].p + off;
}
void tgx_xms(CPU *cpu)
{
    uint8_t fn = cpu->ah;
    trace("[xms] ah=%02X dx=%04X\n", fn, cpu->dx);
    cpu->bl = 0;
    switch (fn) {
    case 0x00: cpu->ax = 0x0300; cpu->bx = 0x0350; cpu->dx = 1; break;          /* XMS 3.0, HMA present */
    case 0x01: case 0x02: cpu->ax = 0; cpu->bl = 0x91; break;                   /* HMA: in use */
    case 0x03: case 0x04: case 0x05: case 0x06: cpu->ax = 1; break;            /* A20 on/off: fine */
    case 0x07: cpu->ax = 1; break;                                               /* A20 is enabled */
    case 0x08: { uint32_t f = XMS_TOTAL_KB - xms_used_kb(); cpu->ax = (uint16_t)(f > 0xFFFF ? 0xFFFF : f); cpu->dx = cpu->ax; break; }
    case 0x09: {
        uint32_t kb = cpu->dx;
        if (kb > XMS_TOTAL_KB - xms_used_kb()) { cpu->ax = 0; cpu->bl = 0xA0; break; }
        int h = 0; for (int i = 1; i <= XMS_HANDLES; i++) if (!g_emb[i].used) { h = i; break; }
        if (!h) { cpu->ax = 0; cpu->bl = 0xA1; break; }
        g_emb[h].p = calloc(kb ? kb : 1, 1024); g_emb[h].kb = kb; g_emb[h].used = 1; g_emb[h].locks = 0;
        cpu->ax = 1; cpu->dx = (uint16_t)h; break; }
    case 0x0A: {
        uint16_t h = cpu->dx;
        if (!h || h > XMS_HANDLES || !g_emb[h].used) { cpu->ax = 0; cpu->bl = 0xA2; break; }
        free(g_emb[h].p); memset(&g_emb[h], 0, sizeof g_emb[h]); cpu->ax = 1; break; }
    case 0x0B: {
        uint32_t m = seg_off(cpu->ds, cpu->si);
        uint32_t len = mem_r32(cpu, m), so = mem_r32(cpu, m + 6), doff = mem_r32(cpu, m + 12);
        uint16_t sh = (uint16_t)(cpu->mem[m + 4] | cpu->mem[m + 5] << 8), dh = (uint16_t)(cpu->mem[m + 10] | cpu->mem[m + 11] << 8);
        uint8_t *src = xms_ptr(cpu, sh, so, len), *dst = xms_ptr(cpu, dh, doff, len);
        if (!src) { cpu->ax = 0; cpu->bl = sh ? 0xA3 : 0xA4; break; }
        if (!dst) { cpu->ax = 0; cpu->bl = dh ? 0xA5 : 0xA6; break; }
        memmove(dst, src, len); cpu->ax = 1; break; }
    case 0x0C: cpu->ax = 0; cpu->bl = 0xAD; break;                               /* lock: no linear addresses here */
    case 0x0D: cpu->ax = 1; break;
    case 0x0E: {
        uint16_t h = cpu->dx;
        if (!h || h > XMS_HANDLES || !g_emb[h].used) { cpu->ax = 0; cpu->bl = 0xA2; break; }
        int fr = 0; for (int i = 1; i <= XMS_HANDLES; i++) fr += !g_emb[i].used;
        cpu->ax = 1; cpu->bh = (uint8_t)g_emb[h].locks; cpu->bl = (uint8_t)fr; cpu->dx = (uint16_t)g_emb[h].kb; break; }
    case 0x0F: {
        uint16_t h = cpu->dx; uint32_t kb = cpu->bx;
        if (!h || h > XMS_HANDLES || !g_emb[h].used) { cpu->ax = 0; cpu->bl = 0xA2; break; }
        uint8_t *np = realloc(g_emb[h].p, (kb ? kb : 1) * 1024u);
        if (!np) { cpu->ax = 0; cpu->bl = 0xA0; break; }
        if (kb > g_emb[h].kb) memset(np + g_emb[h].kb * 1024u, 0, (kb - g_emb[h].kb) * 1024u);
        g_emb[h].p = np; g_emb[h].kb = kb; cpu->ax = 1; break; }
    case 0x10: cpu->ax = 0; cpu->bl = 0xB1; cpu->dx = 0; break;                  /* no UMBs */
    default: fprintf(stderr, "[xms] UNIMPLEMENTED ah=%02X\n", fn); cpu->ax = 0; cpu->bl = 0x80;
    }
}

/* ---------- INT 21h ---------- */

void dos_int21(CPU *cpu)
{
    char name[300];
    g_dos_calls++;
    trace("[21] ah=%02X ax=%04X bx=%04X cx=%04X dx=%04X ds=%04X\n",
          cpu->ah, cpu->ax, cpu->bx, cpu->cx, cpu->dx, cpu->ds);
    switch (cpu->ah) {
    case 0x02: fputc(cpu->dl, stdout); break;
    case 0x09: {
        uint32_t a = seg_off(cpu->ds, cpu->dx);
        while (cpu->mem[a] != '$') fputc(cpu->mem[a++], stdout);
        break; }
    case 0x0E: cpu->al = 4; break;                                   /* select drive: 4 drives */
    case 0x19: cpu->al = 2; break;                                   /* current drive C: (hard-disk install; A:/B: trigger the floppy-swap prompts) */
    case 0x0D: break;                                                /* disk reset */
    case 0x1B: case 0x1C:                                            /* allocation info: a hard disk (media byte F8 at F000:FFF8) */
        cpu->mem[0xFFFF8] = 0xF8; cpu->al = 8; cpu->cx = 512; cpu->dx = 0xFFF0; cpu->ds = 0xF000; cpu->bx = 0xFFF8; break;
    case 0x1A: g_dta_seg = cpu->ds; g_dta_off = cpu->dx; break;
    case 0x25: set_vec(cpu->al, cpu->ds, cpu->dx); break;
    case 0x2A: { time_t t = getenv("TGX_FIXTIME") ? (time_t)atol(getenv("TGX_FIXTIME")) : time(NULL); struct tm *tm = localtime(&t);   /* date */
                 cpu->cx = (uint16_t)(tm->tm_year + 1900); cpu->dh = (uint8_t)(tm->tm_mon + 1); cpu->dl = (uint8_t)tm->tm_mday; cpu->al = (uint8_t)tm->tm_wday; break; }
    case 0x2C: { time_t t = getenv("TGX_FIXTIME") ? (time_t)atol(getenv("TGX_FIXTIME")) : time(NULL); struct tm *tm = localtime(&t);   /* TGX_FIXTIME=epoch: repeatable random seed (debugging) */
                 cpu->ch = (uint8_t)tm->tm_hour; cpu->cl = (uint8_t)tm->tm_min;
                 cpu->dh = (uint8_t)tm->tm_sec; cpu->dl = 0; break; }
    case 0x2F: cpu->es = g_dta_seg; cpu->bx = g_dta_off; break;
    case 0x30: cpu->ax = 0x0005; cpu->bx = 0; cpu->cx = 0; break;       /* DOS 5.0 */
    case 0x33: cpu->dl = 0; break;                                   /* break flag */
    case 0x35: cpu->es = VEC_SEG(cpu->al); cpu->bx = VEC_OFF(cpu->al); break;
    case 0x3B: dos_ok(cpu); break;                                   /* chdir: accept */
    case 0x3C: case 0x3D: {
        guest_str(cpu, cpu->ds, cpu->dx, name, sizeof name);
        const char *mode = cpu->ah == 0x3C ? "w+b" : ((cpu->al & 3) ? "r+b" : "rb");
        FILE *f = open_game_file(name, mode);
        if (!f && cpu->ah == 0x3D && (cpu->al & 3)) f = open_game_file(name, "rb");
        int h = -1;
        if (f) for (int i = 5; i < MAX_FILES; i++) if (!g_files[i]) { g_files[i] = f; h = i; break; }
        trace("    open \"%s\" -> %d\n", name, h);
        if (h < 0) { if (f) fclose(f); dos_fail(cpu, 2); } else { cpu->ax = (uint16_t)h; dos_ok(cpu); }
        break; }
    case 0x3E: {
        if (cpu->bx < MAX_FILES && g_files[cpu->bx]) { fclose(g_files[cpu->bx]); g_files[cpu->bx] = NULL; dos_ok(cpu); }
        else if (cpu->bx < 5) dos_ok(cpu); else dos_fail(cpu, 6);
        break; }
    case 0x3F: {
        if (cpu->bx == 0) { cpu->ax = 0; dos_ok(cpu); break; }             /* stdin: EOF */
        if (cpu->bx >= MAX_FILES || !g_files[cpu->bx]) { dos_fail(cpu, 6); break; }
        uint32_t a = seg_off(cpu->ds, cpu->dx);
        size_t n = fread(&cpu->mem[a], 1, cpu->cx, g_files[cpu->bx]);
        if (n != cpu->cx) trace("[21] short read h=%u want=%u got=%zu\n", cpu->bx, cpu->cx, n);
        cpu->ax = (uint16_t)n; dos_ok(cpu); break; }
    case 0x40: {
        uint32_t a = seg_off(cpu->ds, cpu->dx);
        if (cpu->bx == 1 || cpu->bx == 2) { fwrite(&cpu->mem[a], 1, cpu->cx, cpu->bx == 1 ? stdout : stderr); cpu->ax = cpu->cx; dos_ok(cpu); break; }
        if (cpu->bx >= MAX_FILES || !g_files[cpu->bx]) { dos_fail(cpu, 6); break; }
        cpu->ax = (uint16_t)fwrite(&cpu->mem[a], 1, cpu->cx, g_files[cpu->bx]); dos_ok(cpu); break; }
    case 0x41: dos_fail(cpu, 2); break;
    case 0x42: {
        if (cpu->bx >= MAX_FILES || !g_files[cpu->bx]) { dos_fail(cpu, 6); break; }
        long off = (long)(int32_t)(((uint32_t)cpu->cx << 16) | cpu->dx);
        fseek(g_files[cpu->bx], off, cpu->al == 0 ? SEEK_SET : cpu->al == 1 ? SEEK_CUR : SEEK_END);
        long p = ftell(g_files[cpu->bx]);
        cpu->dx = (uint16_t)(p >> 16); cpu->ax = (uint16_t)p; dos_ok(cpu); break; }
    case 0x43: dos_ok(cpu); cpu->cx = 0x20; break;                   /* file attributes */
    case 0x44:                                                       /* IOCTL */
        if (cpu->al == 0) { cpu->dx = cpu->bx < 3 ? 0x80D3 : 0x0000; dos_ok(cpu); }
        else if (cpu->al == 1) dos_ok(cpu);
        else if (cpu->al == 8) { cpu->ax = 1; dos_ok(cpu); }        /* media fixed */
        else dos_fail(cpu, 1);
        break;
    case 0x47: cpu->mem[seg_off(cpu->ds, cpu->si)] = 0; dos_ok(cpu); break;   /* cwd: root */
    case 0x48: {                                                     /* allocate paragraphs (small arena) */
        if ((uint32_t)g_alloc_seg + cpu->bx > ARENA_HI) { cpu->bx = (uint16_t)(ARENA_HI - g_alloc_seg); dos_fail(cpu, 8);
                                                          fprintf(stderr, "[21] allocate %u paragraphs: no memory\n", cpu->bx); break; }
        cpu->ax = g_alloc_seg; g_alloc_seg = (uint16_t)(g_alloc_seg + cpu->bx); g_alloc_live++; dos_ok(cpu); break; }
    case 0x49: if (g_alloc_live && --g_alloc_live == 0) g_alloc_seg = ARENA_LO; dos_ok(cpu); break;
    case 0x4A:                                                       /* resize */
        if (cpu->es == PSP_SEG) {                                    /* the program's block: its top is the heap top */
            uint16_t top = (uint16_t)(PSP_SEG + cpu->bx);            /* wraps: the image is below the PSP */
            if (top > HEAP_TOP) {                                    /* would run into the DOS structures / VGA */
                static int said; if (!said++) fprintf(stderr, "[21] heap limit: program asked for memory up to %04X0h, limit %04X0h\n", top, HEAP_TOP);
                cpu->bx = (uint16_t)(HEAP_TOP - PSP_SEG); dos_fail(cpu, 8); break;
            }
        }
        dos_ok(cpu); break;
    case 0x58:                                                       /* allocation strategy / UMB link */
        if (cpu->al == 0 || cpu->al == 2) cpu->ax = 0;
        dos_ok(cpu); break;
    case 0x4B: dos_fail(cpu, 2); break;                              /* exec */
    case 0x4C: tgx_exit_code = cpu->al; cpu->halted = 1; longjmp(g_exit_jmp, 1);
    case 0x4D: cpu->ax = 0; break;
    case 0x4E: case 0x4F: dos_fail(cpu, 18); break;                  /* findfirst/next: nothing */
    case 0x62: cpu->bx = PSP_SEG; break;
    case 0x52:                                                       /* List of Lists: [BX-2] = first MCB. The Sound Blaster library walks */
        cpu->es = LOL_SEG; cpu->bx = 0x0010; break;                  /* the chain to the shell's PSP to read BLASTER from its environment */
    case 0x63: cpu->ds = 0; cpu->si = 0; dos_ok(cpu); break;
    default:
        fprintf(stderr, "[21] UNIMPLEMENTED ah=%02X al=%02X\n", cpu->ah, cpu->al);
        dos_fail(cpu, 1);
    }
}

/* ---------- BIOS ---------- */

void bios_int10(CPU *cpu)
{
    trace("[10] ax=%04X bx=%04X cx=%04X dx=%04X\n", cpu->ax, cpu->bx, cpu->cx, cpu->dx);
    switch (cpu->ah) {
    case 0x00: g_video_mode = cpu->al & 0x7F; ega_set_mode(g_video_mode, !(cpu->al & 0x80)); break;
    case 0x0F: cpu->al = g_video_mode; cpu->ah = 80; cpu->bh = 0; break;
    case 0x12: if (cpu->bl == 0x10) { cpu->bh = 0; cpu->bl = 3; cpu->cx = 0x0009; } break;   /* EGA info: 256K colour */
    case 0x1A: if (cpu->al == 0) { cpu->al = 0x1A; cpu->bl = 8; cpu->bh = 0; } break;   /* display combination: VGA colour */
    case 0x10:                                                       /* palette */
        if (cpu->al == 0) ega_set_palette_reg(cpu->bl, cpu->bh);
        else if (cpu->al == 2) for (int i = 0; i < 16; i++) ega_set_palette_reg(i, cpu->mem[seg_off(cpu->es, (uint16_t)(cpu->dx + i))]);
        else if (cpu->al == 0x10) ega_dac_set(cpu->bx, cpu->dh, cpu->ch, cpu->cl);
        else if (cpu->al == 0x07) cpu->bh = (uint8_t)ega_get_palette_reg(cpu->bl);
        else if (cpu->al == 0x09) { uint32_t a = seg_off(cpu->es, cpu->dx); for (int i = 0; i < 16; i++) cpu->mem[a + i] = (uint8_t)ega_get_palette_reg(i); cpu->mem[a + 16] = 0; }
        else if (cpu->al == 0x15) { int r, g, b; ega_dac_get(cpu->bx, &r, &g, &b); cpu->dh = (uint8_t)r; cpu->ch = (uint8_t)g; cpu->cl = (uint8_t)b; }
        else if (cpu->al == 0x17) for (int i = 0; i < cpu->cx; i++) { int r, g, b; uint32_t a = seg_off(cpu->es, (uint16_t)(cpu->dx + 3 * i));
            ega_dac_get(cpu->bx + i, &r, &g, &b); cpu->mem[a] = (uint8_t)r; cpu->mem[a + 1] = (uint8_t)g; cpu->mem[a + 2] = (uint8_t)b; }
        else if (cpu->al == 0x12) for (int i = 0; i < cpu->cx; i++) { uint32_t a = seg_off(cpu->es, (uint16_t)(cpu->dx + 3 * i));
            ega_dac_set(cpu->bx + i, cpu->mem[a], cpu->mem[a + 1], cpu->mem[a + 2]); }
        break;
    case 0x05: ega_set_page(cpu->al); break;
    case 0x01: case 0x02: case 0x06: case 0x07: case 0x09: case 0x0A:
    case 0x0B: case 0x0C: case 0x0E: case 0x11: case 0x13: break;
    case 0x03: cpu->ax = 0; cpu->cx = 0; cpu->dx = 0; break;
    case 0x08: cpu->ax = 0x0720; break;
    case 0x0D: cpu->al = 0; break;
    default: fprintf(stderr, "[10] UNIMPLEMENTED ah=%02X\n", cpu->ah);
    }
}

static const char *g_keys; static int g_key_pos;
static int g_pend = -1;                         /* key fetched by a peek, not yet consumed: (scan<<8)|ascii */
/* next key without consuming: scripted TGX_KEYS first, then the window's queue */
/* TGX_KEYSEQ="esc@4000,up@6000,enter@7000": named keys delivered once that many ms have passed */
static int g_seq_left;
static int seq_key(void)
{
    static const char *sp; static int init, done; static uint64_t t0;
    if (!init) { init = 1; sp = getenv("TGX_KEYSEQ"); t0 = host_ms(); }
    g_seq_left = (sp && *sp && !done);
    if (!sp || !*sp || done) return -1;
    static const struct { const char *n; int k; } K[] = { {"esc",0x011B},{"up",0x4800},{"down",0x5000},{"left",0x4B00},
        {"right",0x4D00},{"enter",0x1C0D},{"space",0x3920},{"f1",0x3B00},{"f2",0x3C00},{"f3",0x3D00},{"tab",0x0F09} };
    const char *at = strchr(sp, '@'); if (!at) { done = 1; return -1; }
    if (host_ms() - t0 < (uint64_t)atol(at + 1)) return -1;
    int k = -1; size_t n = (size_t)(at - sp);
    for (unsigned i = 0; i < sizeof K / sizeof *K; i++) if (strlen(K[i].n) == n && !strncmp(sp, K[i].n, n)) k = K[i].k;
    if (k < 0 && n == 1) k = (unsigned char)sp[0];
    const char *comma = strchr(at, ','); sp = comma ? comma + 1 : "";
    return k;
}
static int peek_key(void)
{
    if (g_pend >= 0) return g_pend;
    { int k = seq_key(); if (k >= 0) { g_pend = k; return k; } }
    if (!g_keys) { g_keys = getenv("TGX_KEYS"); if (!g_keys) g_keys = ""; }
    if (g_keys[g_key_pos]) g_pend = (unsigned char)g_keys[g_key_pos++];
    else g_pend = fe_pop_key();
    return g_pend;
}

void bios_int16(CPU *cpu)
{
    trace("[16] ah=%02X\n", cpu->ah);
    switch (cpu->ah) {
    case 0x00: case 0x10: {
        int k = peek_key();
        while (k < 0 && (fe_available() || getenv("TGX_KEYSEQ"))) {           /* wait for the window; the timer keeps running */
            recomp_tick(cpu); tgx_usleep(2000); k = peek_key();
        }
        if (k < 0) { fprintf(stderr, "[16] guest waits for a key and none is scripted; stopping\n");
                     { void *bt[12]; int n = backtrace(bt, 12); backtrace_symbols_fd(bt, n, 2); }
                     cpu->halted = 1; longjmp(g_exit_jmp, 2); }
        g_pend = -1; cpu->al = (uint8_t)(k & 0xFF); cpu->ah = (uint8_t)(k >> 8); break; }
    case 0x01: case 0x11: {
        int k = peek_key();
        if (k >= 0) { cpu->flags &= (uint16_t)~FLAG_ZF; cpu->al = (uint8_t)(k & 0xFF); cpu->ah = (uint8_t)(k >> 8); }
        else { cpu->flags |= FLAG_ZF; idle_poll(); }
        break; }
    case 0x02: cpu->al = 0; break;
    default: fprintf(stderr, "[16] UNIMPLEMENTED ah=%02X\n", cpu->ah);
    }
}

/* ---------- mouse (INT 33h, Microsoft driver) ----------
 * The game requires a mouse. Position comes from the window (fe_mouse, frame pixels),
 * scaled into the driver's virtual screen (640x200 in mode 13h, as the real driver
 * reports) and clamped to the game's range. Function 4 (set position) moves only the
 * driver's idea of the pointer: an offset is kept until the host pointer moves.
 * Function 0Ch installs an event handler, run from recomp_tick on movement/buttons. */
static struct {
    int x, y, btn, minx, maxx, miny, maxy, shown, mickx, micky, lastmx, lastmy;
    int press[3], rel[3], prx[3], pry[3], rlx[3], rly[3];
    int ox, oy, hostx, hosty;                     /* set-position offset; last host position */
    uint16_t mask, hseg, hoff;                    /* event handler */
    int rx, ry;                                   /* mickey ratios (per 8 pixels) */
} g_ms = { 320, 100, 0, 0, 639, 0, 199, -1, 0, 0, 0, 0, {0}, {0}, {0}, {0}, {0}, {0}, 0, 0, -1, -1, 0, 0, 0, 8, 16 };
static int g_ms_poll_events;                     /* condition bits since the last handler call */

static void mouse_update(void)
{
    int fx, fy, fb, fw, fh;
    static int scripted = -1; if (scripted < 0) scripted = getenv("TGX_MOUSESEQ") != NULL;
    if (scripted || !fe_mouse(&fx, &fy, &fb, &fw, &fh)) {     /* scripted TGX_MOUSESEQ="x,y,b@ms;..." (screen pixels), or headless */
        static const char *ms = (const char *)1; static uint64_t t0; static int pos;
        if (ms == (const char *)1) { ms = getenv("TGX_MOUSESEQ"); t0 = host_ms(); }
        static int sx = 160, sy = 100, sb = 0;
        if (ms && ms[pos]) { int x, y, b, n = 0; unsigned t;
            if (ms[pos] == 'Y' && sscanf(ms + pos + 1, ",%d@%u%n", &b, &t, &n) >= 2) {    /* debug: "Y,b@ms" = onto a yellow piece (right of x=440) */
                if (host_ms() - t0 >= t) {
                    static uint8_t fb3[640 * 480 * 3]; int w, h;
                    if (!ega_render_rgb(fb3, &w, &h)) for (int yy = 100; yy < 340 && h > 340; yy += 2) { int hit = 0;
                        for (int xx = 500; xx < w; xx += 2) { uint8_t *q = fb3 + (yy * w + xx) * 3;
                            if (q[0] > 200 && q[1] > 200 && q[2] < 80) { sx = xx + 4; sy = yy + 4; hit = 1; break; } }
                        if (hit) break; }
                    sb = b; pos += 1 + n; if (ms[pos] == ';') pos++;
                }
            } else if (sscanf(ms + pos, "%d,%d,%d@%u%n", &x, &y, &b, &t, &n) >= 4) { if (host_ms() - t0 >= t) { sx = x; sy = y; sb = b; pos += n; if (ms[pos] == ';') pos++; } } else pos = (int)strlen(ms); }
        int m = ega_mode();                       /* script coordinates are screen pixels */
        fx = sx; fy = sy; fb = sb; fw = (m == 0x13 || m == 0x0D) ? 320 : 640; fh = m >= 0x11 && m <= 0x12 ? 480 : m == 0x10 ? 350 : 200;
    }
    if (fw <= 0 || fh <= 0) return;
    int vh = ega_mode() == 0x12 || ega_mode() == 0x11 ? 480 : ega_mode() == 0x10 ? 350 : 200;
    int vx = fx * 640 / fw, vy = fy * vh / fh;     /* driver virtual screen (640 wide; x is doubled in 320-wide modes) */
    if (vx != g_ms.hostx || vy != g_ms.hosty) { if (g_ms.hostx >= 0) { g_ms.mickx += (vx - g_ms.hostx) * g_ms.rx / 8; g_ms.micky += (vy - g_ms.hosty) * g_ms.ry / 8; }
                                                g_ms.hostx = vx; g_ms.hosty = vy; g_ms.ox = g_ms.oy = 0; g_ms_poll_events |= 1; }
    int x = vx + g_ms.ox, y = vy + g_ms.oy;
    if (x < g_ms.minx) x = g_ms.minx; if (x > g_ms.maxx) x = g_ms.maxx;
    if (y < g_ms.miny) y = g_ms.miny; if (y > g_ms.maxy) y = g_ms.maxy;
    g_ms.x = x; g_ms.y = y;
    for (int b = 0; b < 3; b++) {
        int was = g_ms.btn >> b & 1, now = fb >> b & 1;
        if (now && !was) { g_ms.press[b]++; g_ms.prx[b] = x; g_ms.pry[b] = y; g_ms_poll_events |= 2 << (2 * b); }
        if (!now && was) { g_ms.rel[b]++; g_ms.rlx[b] = x; g_ms.rly[b] = y; g_ms_poll_events |= 4 << (2 * b); }
    }
    g_ms.btn = fb & 7;
    ega_set_cursor(g_ms.shown >= 0, (ega_mode() == 0x13 || ega_mode() == 0x0D) ? g_ms.x / 2 : g_ms.x, g_ms.y);
}

void mouse_int33(CPU *cpu)
{
    mouse_update();
    trace("[33] ax=%04X bx=%04X cx=%04X dx=%04X\n", cpu->ax, cpu->bx, cpu->cx, cpu->dx);
    switch (cpu->ax) {
    case 0x00: case 0x21:
        g_ms.shown = -1; g_ms.minx = 0; g_ms.maxx = 639; g_ms.miny = 0; g_ms.maxy = ega_mode() == 0x12 || ega_mode() == 0x11 ? 479 : 199; g_ms.mask = 0; g_ms.rx = 8; g_ms.ry = 16;
        g_ms.x = 320; g_ms.y = 100; memset(g_ms.press, 0, sizeof g_ms.press); memset(g_ms.rel, 0, sizeof g_ms.rel);
        cpu->ax = 0xFFFF; cpu->bx = 2; break;
    case 0x01: if (g_ms.shown < 0) g_ms.shown++; break;
    case 0x02: g_ms.shown--; break;
    case 0x03: {
        static int lx = -1, ly, lb;
        cpu->bx = (uint16_t)g_ms.btn; cpu->cx = (uint16_t)g_ms.x; cpu->dx = (uint16_t)g_ms.y;
        if (g_ms.x == lx && g_ms.y == ly && g_ms.btn == lb) idle_poll();
        lx = g_ms.x; ly = g_ms.y; lb = g_ms.btn; break; }
    case 0x04: {
        int x = (int16_t)cpu->cx, y = (int16_t)cpu->dx;
        g_ms.ox = x - g_ms.hostx; g_ms.oy = y - g_ms.hosty; mouse_update(); break; }
    case 0x05: case 0x06: {
        int b = cpu->bx < 3 ? cpu->bx : 0, pr = cpu->ax == 5;
        cpu->ax = (uint16_t)g_ms.btn;
        cpu->bx = (uint16_t)(pr ? g_ms.press[b] : g_ms.rel[b]);
        cpu->cx = (uint16_t)(pr ? g_ms.prx[b] : g_ms.rlx[b]); cpu->dx = (uint16_t)(pr ? g_ms.pry[b] : g_ms.rly[b]);
        if (pr) g_ms.press[b] = 0; else g_ms.rel[b] = 0;
        break; }
    case 0x07: g_ms.minx = (int16_t)(cpu->cx < cpu->dx ? cpu->cx : cpu->dx); g_ms.maxx = (int16_t)(cpu->cx < cpu->dx ? cpu->dx : cpu->cx); mouse_update(); break;
    case 0x08: g_ms.miny = (int16_t)(cpu->cx < cpu->dx ? cpu->cx : cpu->dx); g_ms.maxy = (int16_t)(cpu->cx < cpu->dx ? cpu->dx : cpu->cx); mouse_update(); break;
    case 0x09: {                                   /* graphics cursor: hotspot BX,CX; ES:DX = 16 AND words, 16 XOR words */
        uint16_t m[32]; uint32_t a = seg_off(cpu->es, cpu->dx);
        for (int i = 0; i < 32; i++) m[i] = (uint16_t)(cpu->mem[a + 2 * i] | cpu->mem[a + 2 * i + 1] << 8);
        ega_set_cursor_shape(m, (int16_t)cpu->bx, (int16_t)cpu->cx); break; }
    case 0x0A: break;                              /* text cursor */
    case 0x0B: cpu->cx = (uint16_t)g_ms.mickx; cpu->dx = (uint16_t)g_ms.micky; g_ms.mickx = g_ms.micky = 0; break;
    case 0x0C: g_ms.mask = cpu->cx; g_ms.hseg = cpu->es; g_ms.hoff = cpu->dx; break;
    case 0x0F: g_ms.rx = cpu->cx ? cpu->cx : 8; g_ms.ry = cpu->dx ? cpu->dx : 16; break;
    case 0x10: break;                              /* conditional off */
    case 0x13: break;                              /* double-speed threshold */
    case 0x14: { uint16_t m = g_ms.mask, sg = g_ms.hseg, of = g_ms.hoff;
        g_ms.mask = cpu->cx; g_ms.hseg = cpu->es; g_ms.hoff = cpu->dx; cpu->cx = m; cpu->es = sg; cpu->dx = of; break; }
    case 0x15: cpu->bx = 64; break;                /* state buffer size */
    case 0x16: case 0x17: break;                   /* save/restore state */
    case 0x1A: case 0x1C: case 0x1D: break;        /* sensitivity, rate, page */
    case 0x1B: cpu->bx = 50; cpu->cx = 50; cpu->dx = 50; break;
    case 0x24: cpu->bx = 0x0800; cpu->ch = 4; cpu->cl = 0; break;   /* driver 8.0, PS/2 mouse */
    default: trace("[33] unimplemented ax=%04X\n", cpu->ax);
    }
}

void int_handler(CPU *cpu, int vec)
{
    trace("[INT %02X] ax=%04X\n", vec, cpu->ax);
    switch (vec) {
    case 0x11: cpu->ax = 0x0021; break;                              /* EGA/VGA (video bits 00), 1 floppy, no 8087 */
    case 0x12: cpu->ax = 640; break;
    case 0x13:                                                       /* floppy: reset/verify succeed (the game verifies A: before saving) */
        if (cpu->ah == 0x00 || cpu->ah == 0x04 || cpu->ah == 0x01) { cpu->ah = 0; cpu->flags &= (uint16_t)~FLAG_CF; }
        else { cpu->ah = 0x80; cpu->flags |= FLAG_CF; }
        break;
    case 0x15: cpu->ah = 0x86; cpu->flags |= FLAG_CF; break;
    case 0x1A:
        if (cpu->ah == 0) { unsigned long t = bios_ticks(); cpu->cx = (uint16_t)(t >> 16); cpu->dx = (uint16_t)t; cpu->al = 0; }
        break;
    case 0x21: dos_int21(cpu); break;
    case 0x2F:                                                       /* multiplex: XMS driver present; no Windows */
        if (cpu->ax == 0x4300) cpu->al = 0x80;
        else if (cpu->ax == 0x4310) { cpu->es = BIOS_SEG; cpu->bx = 0xFF60; }
        else if (cpu->ax == 0x1600) cpu->al = 0;
        break;
    case 0x33: mouse_int33(cpu); break;
    case 0x02: case 0x03: break;                                     /* NMI / breakpoint: ignore */
    default:
        if (VEC_SEG(vec) != BIOS_SEG) {          /* a vector the game installed: run its handler */
            uint16_t cs = cpu->cs, fl = cpu->flags;
            push16(cpu, cpu->flags); push16(cpu, cs); push16(cpu, 0xFFFF);
            cpu->flags &= (uint16_t)~FLAG_IF;
            int ok = recomp_dispatch(cpu, VEC_SEG(vec), VEC_OFF(vec));
            cpu->sp += 6;                          /* lifted iret returns without popping its frame */
            cpu->cs = cs;
            cpu->flags = (uint16_t)((cpu->flags & ~FLAG_IF) | (fl & FLAG_IF));   /* iret restores IF */
            if (!ok) fprintf(stderr, "[INT %02X] handler %04X:%04X not lifted\n", vec, VEC_SEG(vec), VEC_OFF(vec));
            break;
        }
        fprintf(stderr, "[INT %02X] UNIMPLEMENTED ax=%04X\n", vec, cpu->ax);
    }
}

/* ---------- ports ---------- */

static uint8_t g_port61, g_retrace;
/* PIT channel 0: the game reprograms it (divisor 0x4000 = 72.8 Hz, 4x the BIOS rate), and the timer ISR
 * must fire at that rate or all of the game's tick-based pacing runs slow. */
static unsigned g_pit_div = 65536;          /* 0 means 65536 */
static int g_pit_ctl_ch0 = 0, g_pit_phase = 0; static unsigned g_pit_lo;
static int g_pit_rd_hi;
static void pit_write_ch0(uint8_t v)
{
    if (g_pit_phase == 0) { g_pit_lo = v; g_pit_phase = 1; }
    else { unsigned d = g_pit_lo | ((unsigned)v << 8); g_pit_div = d ? d : 65536; g_pit_phase = 0; }
}
static double pit_period_us(void) { return g_pit_div * 1000000.0 / 1193182.0; }
volatile unsigned g_stat_pit_div = 65536;

uint8_t port_in8(CPU *cpu, uint16_t port)
{
    (void)cpu;
    { uint8_t v; if (ega_port_in(port, &v)) return v; if (sb_port_in(port, &v)) return v; if (audio_port_in(port, &v)) return v; }
    switch (port) {
    case 0x61:  g_port61 ^= 0x10; return g_port61;                   /* refresh bit toggles */
    case 0x40: {                                                     /* down-counter, low then high byte */
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        double us = (double)(t.tv_sec % 1000) * 1e6 + t.tv_nsec / 1e3;
        unsigned cnt = g_pit_div - (unsigned)(fmod(us * 1.193182, (double)g_pit_div));
        g_pit_rd_hi ^= 1;
        return (uint8_t)(g_pit_rd_hi ? cnt & 0xFF : (cnt >> 8) & 0xFF); }
    case 0x60:  return g_kbd_latch;
    case 0x64:  return 0x14;
    default:    trace("[in %03X]\n", port); return 0xFF;
    }
}
void port_out8(CPU *cpu, uint16_t port, uint8_t val)
{
    (void)cpu;
    if (sb_port_out(port, val)) return;                              /* Sound Blaster DSP, DMA controller, PIC */
    if (audio_port_out(port, val)) return;                           /* AdLib, PIT channel 2 */
    if ((port >= 0x3C0 && port <= 0x3CF) || port == 0x3D4 || port == 0x3D5) ega_port_out(port, val);
    else if (port == 0x43) { if ((val >> 6) == 0 && ((val >> 4) & 3) == 3) { g_pit_ctl_ch0 = 1; g_pit_phase = 0; } else if ((val >> 6) == 0) g_pit_ctl_ch0 = 0; }
    else if (port == 0x40) { if (g_pit_ctl_ch0) { pit_write_ch0(val); g_stat_pit_div = g_pit_div; } }
    else if (port == 0x61) { g_port61 = (uint8_t)((g_port61 & 0x10) | (val & ~0x10)); audio_set_port61(val); }
    else trace("[out %03X] = %02X\n", port, val);
}
uint16_t port_in16(CPU *cpu, uint16_t port) { return (uint16_t)(port_in8(cpu, port) | (port_in8(cpu, (uint16_t)(port + 1)) << 8)); }
void port_out16(CPU *cpu, uint16_t port, uint16_t v) { port_out8(cpu, port, (uint8_t)v); port_out8(cpu, (uint16_t)(port + 1), (uint8_t)(v >> 8)); }

/* ---------- image loading ---------- */

int tgx_load_image(CPU *cpu, const char *path)
{
    g_cpu = cpu; g_vga_mem = cpu->mem; audio_init();
    for (int v = 0; v < 256; v++) set_vec(v, BIOS_SEG, BIOS_IRET);
    cpu->mem[0xFFF53] = 0xCF;                                        /* the ROM iret the default vectors point at */
    set_vec(0x33, BIOS_SEG, 0xFE00); cpu->mem[0xFFE00] = 0xEA;              /* INT 33h: a driver is installed (the game rejects a null/iret vector) */
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc((size_t)sz);
    if (fread(file, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(file); return -1; }
    fclose(f);
    if (file[0] != 'M' || file[1] != 'Z') { fprintf(stderr, "not an MZ executable\n"); free(file); return -1; }
    {   /* the lifted code only matches the image it was lifted from */
        long im = (long)(file[8] | file[9] << 8) * 16;
        uint32_t c = 0xFFFFFFFFu;
        for (long i = im; i < sz; i++) { c ^= file[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
        c = ~c;
        if (c != TGX_IMAGE_CRC32 || (unsigned long)(sz - im) != TGX_IMAGE_SIZE)
            fprintf(stderr, "WARNING: %s is not the TGX.EXE this build was lifted from (image crc %08X size %ld, expected %08X size %u).\n"
                            "         Re-run tools/build.py against this copy, or expect crashes.\n", path, c, sz - im, TGX_IMAGE_CRC32, TGX_IMAGE_SIZE);
    }

    uint16_t nrel = (uint16_t)(file[6] | file[7] << 8), hdr = (uint16_t)(file[8] | file[9] << 8);
    uint16_t ss = (uint16_t)(file[0x0E] | file[0x0F] << 8), sp = (uint16_t)(file[0x10] | file[0x11] << 8);
    uint16_t ip = (uint16_t)(file[0x14] | file[0x15] << 8), cs = (uint16_t)(file[0x16] | file[0x17] << 8);
    uint16_t reloff = (uint16_t)(file[0x18] | file[0x19] << 8);
    long img = (long)hdr * 16;
    memcpy(cpu->mem, file + img, (size_t)(sz - img));
    for (int i = 0; i < nrel; i++) {
        uint16_t ro = (uint16_t)(file[reloff + 4 * i] | file[reloff + 4 * i + 1] << 8);
        uint16_t rs = (uint16_t)(file[reloff + 4 * i + 2] | file[reloff + 4 * i + 3] << 8);
        uint32_t a = ((uint32_t)rs << 4) + ro;
        uint16_t w = (uint16_t)(cpu->mem[a] | cpu->mem[a + 1] << 8);
        w = (uint16_t)(w + LOADSEG);
        cpu->mem[a] = (uint8_t)w; cpu->mem[a + 1] = (uint8_t)(w >> 8);
    }
    free(file);

    /* PSP and environment above the image (Turbo C's startup scans the env) */
    uint32_t psp = seg_off(PSP_SEG, 0), env = seg_off(ENV_SEG, 0);
    cpu->mem[psp] = 0xCD; cpu->mem[psp + 1] = 0x20;
    cpu->mem[psp + 2] = TOP_SEG & 0xFF; cpu->mem[psp + 3] = TOP_SEG >> 8;
    cpu->mem[psp + 0x2C] = ENV_SEG & 0xFF; cpu->mem[psp + 0x2D] = ENV_SEG >> 8;
    {   /* command tail: TGX.BAT runs `TGX.EXE -SB -GV`; the sound switch follows --sb/--speaker/--nosound */
        char tail[64]; snprintf(tail, sizeof tail, " -GV %s", tgx_sound_device == 2 ? "-SB" : tgx_sound_device == 1 ? "-SI" : "-SN");
        size_t n = strlen(tail);
        cpu->mem[psp + 0x80] = (uint8_t)n; memcpy(&cpu->mem[psp + 0x81], tail, n); cpu->mem[psp + 0x81 + n] = 0x0D;
    }
    {   /* MCB chain for INT 21h/52h walkers: a single 'Z' block owned by our PSP */
        uint32_t m = seg_off(MCB_SEG, 0), l = seg_off(LOL_SEG, 0x10 - 2);
        cpu->mem[m] = 'Z'; cpu->mem[m + 1] = PSP_SEG & 0xFF; cpu->mem[m + 2] = PSP_SEG >> 8;
        cpu->mem[m + 3] = (TOP_SEG - PSP_SEG) & 0xFF; cpu->mem[m + 4] = (TOP_SEG - PSP_SEG) >> 8;
        cpu->mem[l] = MCB_SEG & 0xFF; cpu->mem[l + 1] = MCB_SEG >> 8;
    }
    static const char *const envv[] = {   /* BLASTER: the Sound Blaster library looks the card up here */ "COMSPEC=C:\\COMMAND.COM", "PATH=C:\\", "BLASTER=A220 I7 D1 T3" };
    sb_present = tgx_sound_device == 2;                              /* --speaker / --nosound: no card, no BLASTER */
    if (!tgx_sound_device) audio_mute(1);
    static const char prog[] = "C:\\TLC\\TGX\\TGX.EXE";
    memset(&cpu->mem[env], 0, 0x400);
    uint32_t e = env;
    for (size_t i = 0; i < sizeof envv / sizeof *envv - (sb_present ? 0 : 1); i++) { size_t n = strlen(envv[i]) + 1; memcpy(&cpu->mem[e], envv[i], n); e += n; }
    cpu->mem[e++] = 0; cpu->mem[e++] = 1; cpu->mem[e++] = 0;
    memcpy(&cpu->mem[e], prog, sizeof prog);

    cpu->cs = (uint16_t)(cs + LOADSEG); cpu->ip = ip;
    cpu->ss = (uint16_t)(ss + LOADSEG); cpu->sp = sp;
    cpu->ds = PSP_SEG; cpu->es = PSP_SEG;
    fprintf(stderr, "loaded %ld image bytes, %u relocs; entry %04X:%04X SS:SP %04X:%04X\n",
            sz - img, nrel, cpu->cs, cpu->ip, cpu->ss, cpu->sp);
    return 0;
}

/* ---------- timer interrupt ----------
 * Lifted code never gets interrupted, so the guest's INT 08h handler is run
 * from recomp_tick (called on loop back-edges) at 18.2 Hz of host time. The
 * handler runs on the guest stack with the whole CPU saved and restored, so
 * a handler that chains to a BIOS we do not have cannot unbalance anything. */
int g_recomp_tick_budget = 4000;
static unsigned long g_next_tick;
static int g_in_isr;

static void run_guest_isr(CPU *cpu, int vec)
{
    if (VEC_SEG(vec) == BIOS_SEG) return;            /* still the ROM handler */
    CPU saved = *cpu;
    cpu->flags &= (uint16_t)~FLAG_IF;
    push16(cpu, cpu->flags); push16(cpu, 0x0000); push16(cpu, 0xFFFF);
    g_in_isr = 1;
    static int n;
    int ok = recomp_dispatch(cpu, VEC_SEG(vec), VEC_OFF(vec));
    if (n++ < 3) trace("[isr %02X] %04X:%04X dispatched=%d\n", vec, VEC_SEG(vec), VEC_OFF(vec), ok);
    g_in_isr = 0;
    *cpu = saved;
}

volatile unsigned long g_stat_isrs, g_stat_calls;   /* read by the window for its title */
void recomp_tick(CPU *cpu)
{
    g_recomp_tick_budget = 4000;
    uint64_t now = host_ms();
    if (fe_available()) {
        static unsigned long next_present;
        if (fe_quit_requested()) { cpu->halted = 1; longjmp(g_exit_jmp, 3); }
        if (now >= next_present && g_ega_dirty) {      /* only a changed screen is converted and sent */
            static uint32_t buf[640 * 480]; int w, h;
            if (!ega_render_xrgb(buf, &w, &h)) fe_submit_frame(buf, w, h);
            next_present = now + 16;
        }
    }
    { static unsigned long next; const char *pat = getenv("TGX_FRAMES");   /* TGX_FRAMES=prefix, TGX_FRAMES_MS=interval */
      if (pat && now >= next) { static int k; char nm[300]; const char *ms = getenv("TGX_FRAMES_MS");
          snprintf(nm, sizeof nm, "%s%03d.ppm", pat, k++); ega_dump_ppm(nm); next = now + (ms ? (unsigned)atoi(ms) : 1000); } }
    {   /* BIOS tick count (0040:006C): the BIOS INT 08h counts at 18.2 Hz however the game reprograms
         * the PIT (it chains to the BIOS at that rate). The SB library times its probes with it. */
        static uint64_t t0; if (!t0) t0 = now;
        uint32_t t = (uint32_t)((now - t0) * 182u / 10000u);
        cpu->mem[0x46C] = (uint8_t)t; cpu->mem[0x46D] = (uint8_t)(t >> 8); cpu->mem[0x46E] = (uint8_t)(t >> 16); cpu->mem[0x46F] = (uint8_t)(t >> 24);
    }
    audio_wav_feed();
    pace_guest();
    { static int md = -1; static uint64_t t0; if (md < 0) { const char *e = getenv("TGX_MEMDUMP_MS"); md = e ? atoi(e) : 0; t0 = now; }   /* debug: TGX_MEMDUMP_MS=n dumps 1 MB to work/mem.bin once */
      if (md > 0 && now - t0 >= (uint64_t)md) { md = 0; FILE *f = fopen("work/mem.bin", "wb"); if (f) { fwrite(cpu->mem, 1, 0x100000, f); fclose(f); fprintf(stderr, "[memdump] work/mem.bin\n"); } } }
    if (g_in_isr) return;
    /* Like the CPU, take no interrupt while the guest has them disabled (cli): the game's
     * sound code rewrites shared voice state under cli, and a timer ISR running the music
     * player in the middle of that wrote voice registers for channels that do not exist.
     * Ticks missed meanwhile are delivered at the next back-edge with IF set. */
    if (!(cpu->flags & FLAG_IF)) return;
    /* PIT channel 0 at its default rate: 1193182 / 65536 = 18.2065 Hz (54.9254 ms). The ISR can only run
     * here, so when the guest spends a long time between loop back-edges ticks arrive late; run the
     * missed ones (a few at a time) so game time keeps pace with the wall clock. */
    static double next_us; static unsigned long isrs, calls; static uint64_t stat_ms;
    double now_us = (double)now * 1000.0;
    calls++; g_stat_calls = calls;
    if (next_us == 0) next_us = now_us;
    int burst = 0;
    while (now_us >= next_us && burst < 16) {
        next_us += pit_period_us(); burst++; isrs++; g_stat_isrs = isrs;
        run_guest_isr(cpu, 0x08);
    }
    {   /* mouse: poll the window; run the game's INT 33h/0Ch event handler on a matching event */
        static uint64_t next_ms; if (now >= next_ms) { next_ms = now + 8; mouse_update();
        int ev = g_ms_poll_events & g_ms.mask;
        if (ev && g_ms.hseg | g_ms.hoff) {
            g_ms_poll_events = 0;
            CPU saved = *cpu;
            cpu->ax = (uint16_t)ev; cpu->bx = (uint16_t)g_ms.btn; cpu->cx = (uint16_t)g_ms.x; cpu->dx = (uint16_t)g_ms.y;
            cpu->si = (uint16_t)g_ms.mickx; cpu->di = (uint16_t)g_ms.micky;
            cpu->flags &= (uint16_t)~FLAG_IF;
            push16(cpu, 0x0000); push16(cpu, 0xFFFF);  /* far return frame */
            g_in_isr = 1; recomp_dispatch(cpu, g_ms.hseg, g_ms.hoff); g_in_isr = 0;
            *cpu = saved;
        } else if (!g_ms.mask) g_ms_poll_events = 0; }
    }
    {   /* Sound Blaster DMA; its end-of-block IRQ */
        int v = sb_tick(cpu->mem);
        if (v >= 0) run_guest_isr(cpu, v);
    }
    if (VEC_SEG(9) != BIOS_SEG) {                      /* the game owns IRQ1: feed it raw make/break codes (arrow keys etc.) */
        int rc = fe_pop_raw();
        { static const char *rs = (const char *)1; static uint64_t t0; static int pos;       /* TGX_RAWSEQ="4D@9000,CD@9600": hex scan code @ ms */
          if (rs == (const char *)1) { rs = getenv("TGX_RAWSEQ"); t0 = now; }
          if (rc < 0 && rs && rs[pos]) { unsigned c, ms; int n = 0;
              if (sscanf(rs + pos, "%x@%u%n", &c, &ms, &n) >= 2 && now - t0 >= ms) { rc = (int)c; pos += n; if (rs[pos] == ',') pos++; } } }
        if (rc >= 0) { g_kbd_latch = (uint8_t)rc; run_guest_isr(cpu, 0x09); }
    }
    if (now_us > next_us + 1000000.0) next_us = now_us + pit_period_us();    /* never replay a long stall */
    { static int stat = -1; if (stat < 0) stat = getenv("TGX_STAT") != NULL;
      if (stat && now >= stat_ms + 1000) { { static uint64_t lic; fprintf(stderr, "[stat] %llu isr/s=%lu tick-calls/s=%lu guest-Minstr/s=%.1f\n", (unsigned long long)now / 1000, isrs, calls, (double)(g_recomp_icount - lic) / 1e6); lic = g_recomp_icount; } isrs = calls = 0; stat_ms = now; } }
}

/* ---------- function entry census (TGX_CENSUS=file) ---------- */
#define CENSUS_N 4096
static struct { const char *name; unsigned long n; } g_census[CENSUS_N];
static int g_census_on;
const char *g_last_fn;
/* Recently entered functions (trace builds: -DTGX_TRACE=ON / build.py --trace), printed when the
 * guest calls an address that has no lifted function (recomp_miss_report). */
#define RING_N 48
static const char *g_ring[RING_N]; static uint16_t g_ring_sp[RING_N]; static unsigned g_ring_pos;
void recomp_enter(const char *fn)
{
    g_last_fn = fn;
    g_ring[g_ring_pos % RING_N] = fn; g_ring_sp[g_ring_pos % RING_N] = g_cpu ? g_cpu->sp : 0; g_ring_pos++;
    if (!g_census_on) return;
    unsigned h = (unsigned)(((uintptr_t)fn >> 3) * 2654435761u) % CENSUS_N;
    for (int i = 0; i < CENSUS_N; i++, h = (h + 1) % CENSUS_N) {
        if (g_census[h].name == fn) { g_census[h].n++; return; }
        if (!g_census[h].name) { g_census[h].name = fn; g_census[h].n = 1; return; }
    }
}
/* Called by the generated dispatcher when a call/jump target has no lifted function. */
void recomp_miss_report(CPU *cpu, unsigned seg, unsigned off)
{
    static int n;
    if (seg == 0 && off == 0xFFFF) return;                 /* the harmless _INIT_ table entry */
    if (n++ >= 3) return;
    fprintf(stderr, "[miss] call to %04X:%04X with no lifted function: cs=%04X ds=%04X es=%04X ss:sp=%04X:%04X bp=%04X ax=%04X bx=%04X cx=%04X dx=%04X si=%04X di=%04X\n",
            seg, off, cpu->cs, cpu->ds, cpu->es, cpu->ss, cpu->sp, cpu->bp, cpu->ax, cpu->bx, cpu->cx, cpu->dx, cpu->si, cpu->di);
    fprintf(stderr, "[miss] stack:");
    for (int i = 0; i < 24; i++) fprintf(stderr, " %04X", mem_read16(cpu, cpu->ss, (uint16_t)(cpu->sp + 2 * i)));
    fprintf(stderr, "\n");
    if (g_ring_pos) {
        fprintf(stderr, "[miss] last functions entered (oldest first):");
        for (unsigned i = g_ring_pos > RING_N ? g_ring_pos - RING_N : 0; i < g_ring_pos; i++) fprintf(stderr, " %s@%04X", g_ring[i % RING_N], g_ring_sp[i % RING_N]);
        fprintf(stderr, "\n");
    } else fprintf(stderr, "[miss] (build with tools/build.py --trace to see the functions that led here)\n");
}

static void census_dump(const char *path)
{
    FILE *f = fopen(path, "w"); if (!f) return;
    for (int i = 0; i < CENSUS_N; i++) if (g_census[i].name) fprintf(f, "%s %lu\n", g_census[i].name, g_census[i].n);
    fclose(f);
}

/* ---------- running ---------- */

extern void fn_00000(CPU *cpu);

#ifndef _WIN32
static pthread_t g_run_thread;
static void on_usr1(int sig)
{
    (void)sig;
    void *bt[48]; int n = backtrace(bt, 48);
    fprintf(stderr, "[watchdog] guest call stack (innermost first):\n");
    backtrace_symbols_fd(bt, n, 2);
    _exit(3);
}
#endif
static void census_dump(const char *path);
static void watchdog_report(void)
{

    audio_wav_close();
    fprintf(stderr, "\n[watchdog] time limit reached: cs=%04X ds=%04X ss:sp=%04X:%04X, %u DOS calls\n",
            g_cpu->cs, g_cpu->ds, g_cpu->ss, g_cpu->sp, g_dos_calls); fprintf(stderr, "[speed] %.1f M guest instructions, fell behind the cap %lu times\n", (double)g_recomp_icount / 1e6, g_pace_behind);
    recomp_dump_misses("work/tgx_misses_new.txt");
    { const char *o = getenv("TGX_FRAME"); if (o) ega_dump_ppm(o); }
    { const char *o = getenv("TGX_FRAME32"); static uint32_t b[640 * 480]; int w, h;    /* the window's XRGB frame, as PPM */
      if (o && !ega_render_xrgb(b, &w, &h)) { FILE *f = fopen(o, "wb"); if (f) { fprintf(f, "P6\n%d %d\n255\n", w, h);
          for (int i = 0; i < w * h; i++) { fputc((int)(b[i] >> 16 & 255), f); fputc((int)(b[i] >> 8 & 255), f); fputc((int)(b[i] & 255), f); } fclose(f); } } }
    if (getenv("TGX_TEXT")) for (int r = 0; r < 25; r++) { char ln[81]; for (int c = 0; c < 80; c++) { uint8_t ch = g_cpu->mem[0xB8000 + (r * 80 + c) * 2]; ln[c] = ch >= 32 && ch < 127 ? (char)ch : ' '; } ln[80] = 0; fprintf(stderr, "|%s\n", ln); }
    ega_stats();
    { const char *o = getenv("TGX_CENSUS"); if (o) census_dump(o); }
    { const char *o = getenv("TGX_PLANES"); if (o) ega_dump_planes(o); }
}
#ifndef _WIN32
static void on_alarm(int sig)
{
    (void)sig;
    watchdog_report();
    pthread_kill(g_run_thread, SIGUSR1);        /* backtrace from the guest thread */
    sleep(2);
    _exit(3);
}
#else
static unsigned g_wd_seconds;
static void *wd_thread(void *arg) { (void)arg; Sleep(g_wd_seconds * 1000u); watchdog_report(); fflush(stderr); _exit(3); return NULL; }
#endif

void tgx_run(CPU *cpu)
{
    g_trace = getenv("TGX_TRACE") != NULL;
    g_census_on = getenv("TGX_CENSUS") != NULL;
    const char *s = getenv("TGX_SECONDS");
    /* Watchdog: always when headless (default 20 s); with a window only if TGX_SECONDS is set. */
    unsigned wd = s ? (unsigned)atoi(s) : (fe_available() ? 0 : 20);
#ifndef _WIN32
    g_run_thread = pthread_self();
    signal(SIGUSR1, on_usr1);
    signal(SIGALRM, on_alarm); if (wd) alarm(wd);
#else
    if (wd) { pthread_t t; g_wd_seconds = wd; pthread_create(&t, NULL, wd_thread, NULL); }
#endif
    { const char *w = getenv("TGX_WAV"); if (w) audio_wav_open(w, 44100); }
    cpu->flags |= FLAG_IF;
    if (setjmp(g_exit_jmp) == 0) fn_00000(cpu);
    audio_wav_close();
    recomp_dump_misses("work/tgx_misses_new.txt");
    { const char *o = getenv("TGX_FRAME"); if (o) ega_dump_ppm(o); }
    fprintf(stderr, "[exit] code %d after %u DOS calls\n", tgx_exit_code, g_dos_calls);
}

void tgx_dump_frame(CPU *cpu, const char *ppm_path) { (void)cpu; ega_dump_ppm(ppm_path); }
