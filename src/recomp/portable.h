/* Small shims so the runtime builds with MinGW-w64 (no execinfo, no POSIX signals). */
#ifndef TGX_PORTABLE_H
#define TGX_PORTABLE_H
#ifdef _WIN32
#include <windows.h>
#include <unistd.h>      /* MinGW provides usleep */
static inline int backtrace(void **b, int n) { (void)b; (void)n; return 0; }
static inline void backtrace_symbols_fd(void *const *b, int n, int fd) { (void)b; (void)n; (void)fd; }
/* MinGW's usleep is Sleep(us / 1000): anything under 1 ms becomes Sleep(0) and spins.
 * Sleep at least 1 ms (SDL sets the 1 ms timer resolution on Windows). */
static inline void tgx_usleep(unsigned us) { Sleep(us < 1000 ? 1 : (us + 500) / 1000); }
#else
#include <execinfo.h>
#include <unistd.h>
static inline void tgx_usleep(unsigned us) { usleep(us); }
#endif
#endif
