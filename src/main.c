/* Treasure Galaxy! recomp: host entry point.
 *
 *   tgx [game-dir]             game-dir holds TGX.EXE and TG001..TG003.DAT
 *   tgx TGX.EXE [game-dir]     explicit executable
 *
 * With no arguments the game folder is the current directory, else its parent
 * (the recomp folder normally sits inside the game folder).
 */
#include "recomp/runtime16.h"
#include "recomp/frontend.h"
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char g_exe[1024], g_dir[1024];
static int g_log;                     /* --log / TGX_LOG=1 / any debug variable: keep the console output */

/* Quiet by default: the runtime's diagnostics (stderr) and whatever the game writes to DOS
 * standard output go nowhere unless logging was asked for. Usage and "TGX.EXE not found"
 * errors are printed before this. */
static void quiet_console(void)
{
    static const char *const dbg[] = { "TGX_LOG", "TGX_TRACE", "TGX_SBLOG", "TGX_STAT", "TGX_AUDIOLOG",
                                       "TGX_CENSUS", "TGX_EGABT", "TGX_SECONDS", NULL };
    for (int i = 0; dbg[i]; i++) { const char *e = getenv(dbg[i]); if (e && *e && strcmp(e, "0")) g_log = 1; }
    if (g_log) return;
#ifdef _WIN32
    const char *nul = "NUL";
#else
    const char *nul = "/dev/null";
#endif
    if (!freopen(nul, "w", stderr)) return;
    if (!freopen(nul, "w", stdout)) return;
}
static int g_rc;
static volatile int g_done;
static pthread_t g_thread;

static void *run(void *arg)
{
    (void)arg;
    CPU cpu; cpu_init(&cpu);
    if (cpu_alloc_mem(&cpu) || tgx_load_image(&cpu, g_exe)) { g_rc = 1; g_done = 1; return NULL; }
    tgx_run(&cpu);
    g_rc = tgx_exit_code;
    g_done = 1;
    return NULL;
}

static void start_guest(void)
{
    /* lifted code nests C calls as deeply as the guest nests calls: big stack */
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, (size_t)512 << 20);
    if (pthread_create(&g_thread, &at, run, NULL)) { perror("pthread_create"); exit(1); }
}

/* <dir>/TGX.EXE, matched case-insensitively; 0 if found */
static int find_exe(const char *dir, char *out, size_t n)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e; int ok = -1;
    while ((e = readdir(d))) if (!strcasecmp(e->d_name, "TGX.EXE")) { snprintf(out, n, "%s/%s", dir, e->d_name); ok = 0; break; }
    closedir(d);
    return ok;
}

static int ends_with_exe(const char *s)
{
    size_t n = strlen(s);
    return n > 4 && !strcasecmp(s + n - 4, ".exe");
}

int main(int argc, char **argv)
{
    {   /* sound device: --sb / --speaker / --nosound (or TGX_SOUND=sb|speaker|off); strip from argv */
        const char *e = getenv("TGX_SOUND");
        const char *mz = getenv("TGX_MHZ"); if (mz) tgx_mhz = (unsigned)atoi(mz);
        if (e) tgx_sound_device = (e[0] == 's' && e[1] == 'b') || e[0] == 'S' ? 2 : (e[0] == 's' || e[0] == 'p' || e[0] == 'P') ? 1 : 0;
        int o = 1;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--sb")) tgx_sound_device = 2;
            else if (!strcmp(argv[i], "--speaker")) tgx_sound_device = 1;
            else if (!strcmp(argv[i], "--nosound")) tgx_sound_device = 0;
            else if (!strncmp(argv[i], "--mhz=", 6)) tgx_mhz = (unsigned)atoi(argv[i] + 6);
            else if (!strcmp(argv[i], "--log")) g_log = 1;
            else argv[o++] = argv[i];
        }
        argc = o; argv[argc] = NULL;
    }
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        fprintf(stderr, "usage: %s [options] [game-dir]\n       %s [options] TGX.EXE [game-dir]\n"
                        "  --sb       Sound Blaster digital sound + FM music (default)\n  --speaker  PC speaker\n  --nosound  no sound\n"
                        "  --mhz=N    guest speed cap, million instructions/s (default 0 = no cap)\n"
                        "  --log      print diagnostics to the console (also TGX_LOG=1)\n", argv[0], argv[0]);
        return 2;
    }
    if (argc > 1 && ends_with_exe(argv[1])) {
        snprintf(g_exe, sizeof g_exe, "%s", argv[1]);
        if (argc > 2) snprintf(g_dir, sizeof g_dir, "%s", argv[2]);
        else {                                       /* data beside the exe */
            snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
            char *s = strrchr(g_dir, '/'), *b = strrchr(g_dir, '\\');
            if (b > s) s = b;
            if (s) *s = 0; else strcpy(g_dir, ".");
        }
    } else {
        const char *cands[2] = { argc > 1 ? argv[1] : ".", argc > 1 ? NULL : ".." };
        for (int i = 0; i < 2 && cands[i]; i++)
            if (!find_exe(cands[i], g_exe, sizeof g_exe)) { snprintf(g_dir, sizeof g_dir, "%s", cands[i]); break; }
        if (!g_exe[0]) {
            fprintf(stderr, "TGX.EXE not found in %s. Pass the game folder: %s <game-dir>\n",
                    argc > 1 ? argv[1] : ". or ..", argv[0]);
            return 2;
        }
    }
    tgx_set_game_dir(g_dir);
    quiet_console();
    fe_run(start_guest, &g_done);
    pthread_join(g_thread, NULL);
    return g_rc;
}
