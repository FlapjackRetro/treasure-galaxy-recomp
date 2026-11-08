/* Audio: AdLib (YM3812 via ymfm) on ports 388/389, PC speaker from PIT channel 2 + port 61h.
 * audio_render() is called from the SDL audio thread (or from recomp_tick for TGX_WAV); everything
 * is behind one mutex because the guest thread writes the ports. */
#ifndef TGX_AUDIO_H
#define TGX_AUDIO_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void    audio_init(void);
int     audio_port_out(uint16_t port, uint8_t v);          /* 1 = handled */
int     audio_port_in(uint16_t port, uint8_t *v);          /* 1 = handled */
void    audio_set_port61(uint8_t v);                       /* speaker gate/data bits */
void    audio_set_tandy(int on);
/* Sound Blaster DAC: 8-bit unsigned samples, the first due at host time t_us (CLOCK_MONOTONIC us) */
void    audio_sb_samples(const uint8_t *s, int n, double t_us, double rate);
void    audio_sb_direct(uint8_t v, double t_us);                  /* DSP 10h: one sample, held */
void    audio_sb_speaker(int on);
void    audio_mute(int on);                                       /* --nosound: render silence */                                 /* DSP D1h / D3h */                             /* Tandy audio mux on port 61h bits 5-6 */
int     audio_take_peak(unsigned long *rendered);              /* peak |sample| since last call */
void    audio_render(int16_t *stereo, int frames, int rate);
void    audio_wav_open(const char *path, int rate);
void    audio_wav_feed(void);                              /* append audio for the host time elapsed */
void    audio_wav_close(void);
#ifdef __cplusplus
}
#endif
#endif
