/* Entry point: boot the recompiled game. */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef __PS4__
void rt_mark(const char *text);
#define MARK(t) rt_mark(t)
#else
#define MARK(t) ((void)0)
#endif

#ifdef __PS4__
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <orbis/SystemService.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/mman.h>
int pthread_attr_get_np(pthread_t, pthread_attr_t *); /* declared only under _GNU_SOURCE */
static int real_main(int argc, char **argv);
/* bounds of the game thread's stack, for crash reports (platform_ps4.c rt_coro_stack) */
u8 *g_main_stack_lo, *g_main_stack_hi;
static void *main_thread(void *arg) {
    pthread_attr_t a;
    void *lo = NULL;
    size_t size = 0;
    (void)arg;
    rt_thread_role(RT_THREAD_GAME);
    if (pthread_attr_init(&a) == 0 && pthread_attr_get_np(pthread_self(), &a) == 0 && pthread_attr_getstack(&a, &lo, &size) == 0 && lo) {
        g_main_stack_lo = (u8 *)lo;
        g_main_stack_hi = (u8 *)lo + size;
    }
    printf("[ps4] game thread stack %p..%p (%zu KiB)\n", (void *)g_main_stack_lo, (void *)g_main_stack_hi, size >> 10);
    real_main(0, NULL);
    return NULL;
}

/* Written straight to the file descriptor: survives any crash that follows. */
void rt_mark(const char *text) { printf("[mark] %s\n", text); }

/* Entry point of the module, called by the launcher (ps4_loader/loader.c) with the path it was loaded
 * from.  Everything printed goes to /data/psorecomp/log.txt.  The game runs on a thread with a large
 * stack (recompiled code recurses deeply; the default main stack is small). */
__attribute__((visibility("default"))) int game_main(const char *module_path) {
    pthread_t t;
    pthread_attr_t attr;
    rt_log_open(1);
    printf("[ps4] psorecomp module %s, built " __DATE__ " " __TIME__ ", game_main at %p\n", module_path, (void *)game_main);
    chdir("/data/psorecomp");
    pthread_attr_init(&attr);
    {   /* A stack we allocate ourselves: a size request alone is not reliably honoured on the console, and
         * the old thread ran out of stack (crash on destroying a crate in Forest 1, host fault on a push). */
        size_t size = 64u << 20;
        void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        int rc = stack == MAP_FAILED ? -1 : pthread_attr_setstack(&attr, stack, size);
        if (rc != 0) {
            rc = pthread_attr_setstacksize(&attr, size);
            printf("[ps4] own game thread stack not used; stack size request: %d\n", rc);
        } else {
            g_main_stack_lo = (u8 *)stack; /* replaced by what the thread reports about itself */
            g_main_stack_hi = (u8 *)stack + size;
        }
    }
    if (pthread_create(&t, &attr, main_thread, NULL) != 0) { printf("[ps4] cannot start the game thread\n"); return 1; }
    pthread_join(t, NULL);
    rt_mark("game thread ended");
    return 0;
}
static int real_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
#ifdef __PS4__
    /* Game data: inside the package, or (for a package built without it) copied to /data. */
    const char *disc = "/data/psorecomp/disc";
    {
        FILE *probe = fopen("/app0/disc/files/PsoV3.dol", "rb");
        if (probe) {
            fclose(probe);
            disc = "/app0/disc";
        } else {
            DIR *d = opendir("/app0");
            struct dirent *e;
            printf("[ps4] /app0/disc/files/PsoV3.dol: errno %d; /app0 holds:", errno);
            while (d && (e = readdir(d)) != NULL) printf(" %s", e->d_name);
            printf("\n");
            if (d) closedir(d);
        }
    }
    g_save_dir = "/data/psorecomp/save";
    (void)argc;
    (void)argv;
#else
    const char *disc = argc > 1 ? argv[1] : "disc";
#endif
    char path[1024];
    u32 entry;

#ifdef __PS4__
    printf("[ps4] game data: %s\n", disc);
#endif
    rt_platform_init();
    MARK("memory ready");
#ifdef PPC_WATCH
    {
        extern u32 g_watch_lo, g_watch_len;
        const char *w = getenv("PSO_WATCH");
        if (w) sscanf(w, "%x:%x", &g_watch_lo, &g_watch_len);
    }
#endif
    rt_init_functions();
    MARK("function table ready");

    snprintf(path, sizeof path, "%s/files/PsoV3.dol", disc);
    entry = rt_load_dol(path);
    snprintf(path, sizeof path, "%s/sys", disc);
    rt_setup_lowmem(path);
    rt_dvd_init(disc);
    MARK("game image loaded");

    printf("[rt] booting PsoV3.dol, entry %08X (%s)\n", entry, rt_func_name(entry));
    fflush(stdout);
    ppc_call(&g_cpu, entry);
    printf("[rt] guest entry returned\n");
    return 0;
}
