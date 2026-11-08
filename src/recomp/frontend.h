/* Host window / keyboard front end. Real SDL2 build (TGX_SDL) or a no-op stub.
 * Threading: the guest runs on its own big-stack thread, so SDL (which wants
 * the main thread) is driven from main(); the two exchange frames and keys
 * through the functions below, all of which are thread-safe. */
#ifndef TGX_FRONTEND_H
#define TGX_FRONTEND_H
#include <stdint.h>
int  fe_available(void);                               /* 1 = a real window exists */
int  fe_run(void (*start_guest)(void), volatile int *guest_done);   /* main thread loop; returns at quit */
void fe_submit_frame(const uint32_t *xrgb, int w, int h); /* guest thread: newest screen, XRGB8888 */
int  fe_pop_key(void);                                  /* guest thread: (scan << 8) | ascii, or -1 */
int  fe_pop_raw(void);                                  /* guest thread: next set-1 scan code (bit 7 = release), or -1 */
void fe_push_raw(int code);
int  fe_quit_requested(void);
/* pointer in frame pixels (x of fw, y of fh) and buttons (1 = left, 2 = right, 4 = middle); 0 = no window */
int  fe_mouse(int *x, int *y, int *buttons, int *fw, int *fh);
void fe_push_key(int scan_ascii);                       /* used by the SDL event code and tests */
#endif
