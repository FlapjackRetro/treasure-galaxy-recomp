/* runtime16.h - host surface the lifted Treasure Galaxy! code calls into. */
#ifndef TGX_RUNTIME16_H
#define TGX_RUNTIME16_H
#include "cpu.h"

void    int_handler(CPU *cpu, int vec);
void    dos_int21(CPU *cpu);
void    bios_int10(CPU *cpu);
void    bios_int16(CPU *cpu);
void    mouse_int33(CPU *cpu);
uint8_t port_in8(CPU *cpu, uint16_t port);
void    port_out8(CPU *cpu, uint16_t port, uint8_t val);
uint16_t port_in16(CPU *cpu, uint16_t port);
void    port_out16(CPU *cpu, uint16_t port, uint16_t val);

int  recomp_dispatch(CPU *cpu, unsigned seg, unsigned off);   /* generated */
void dispatch_near(CPU *cpu, unsigned seg, unsigned off);
void dispatch_far(CPU *cpu, unsigned seg, unsigned off);
void recomp_dump_misses(const char *path);

void recomp_div0(const char *kind);

/* boot */
int  tgx_load_image(CPU *cpu, const char *exe_path);
void tgx_set_game_dir(const char *dir);
void tgx_run(CPU *cpu);                 /* runs the startup; returns at exit */
extern int tgx_exit_code;
extern volatile unsigned long g_stat_isrs, g_stat_calls;   /* timer ISRs run / recomp_tick calls so far */
void tgx_dump_frame(CPU *cpu, const char *ppm_path);

/* sound device the game is told to use (command tail): 0 = -SN off, 1 = -SI PC speaker, 2 = -SB Sound Blaster */
extern int tgx_sound_device;
/* guest speed cap in millions of instructions per second (0 = unlimited, the default: idle polls sleep instead) */
extern unsigned tgx_mhz;
#endif
