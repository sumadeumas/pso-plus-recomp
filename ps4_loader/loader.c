/* PS4 launcher (eboot.bin).
 *
 * The game itself is a module, psorecomp.prx, inside the package.  The launcher
 * loads it and calls its game_main; what happens goes to /data/psorecomp/loader.txt. */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <orbis/libkernel.h>

static FILE *g_note;

static void note(const char *what, const char *path, unsigned value) {
    if (!g_note) g_note = fopen("/data/psorecomp/loader.txt", "w");
    if (!g_note) return;
    fprintf(g_note, "%s %s %08X\n", what, path, value);
    fflush(g_note);
}

static int try_module(const char *path) {
    int (*game_main)(const char *) = NULL;
    FILE *probe = fopen(path, "rb");
    int handle, rc;
    if (!probe) return 0;
    fclose(probe);
    handle = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    note("load", path, (unsigned)handle);
    if (handle <= 0) return 0;
    rc = sceKernelDlsym(handle, "game_main", (void **)&game_main);
    note("game_main", path, (unsigned)rc);
    if (rc != 0 || !game_main) return 0;
    if (g_note) { fclose(g_note); g_note = NULL; }
    game_main(path);
    return 1;
}

int main(void) {
    mkdir("/data/psorecomp", 0777);
    mkdir("/data/psorecomp/save", 0777);
    if (try_module("/app0/psorecomp.prx")) return 0;
    note("no usable module", "", 0);
    if (g_note) fclose(g_note);
    return 1;
}
