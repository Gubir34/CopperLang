/* Loads the gui plugin (libcopper_gui.so) on `import gui`, so that copper and the
   programs it builds only need GTK when they actually use the gui module. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../bundle.h"
#include "../dynlib.h"
#include "../platform.h"
#include "../vm.h"
#include "modules.h"

#define PLUGIN_NAME "libcopper_gui.so"

bool gui_isPlugin(void) { return true; }

static bool fileExists(const char* p) { return access(p, R_OK) == 0; }

/* next to the executable, or in ../lib/copper (installed layout), or $COPPER_GUI_PLUGIN */
char* gui_pluginPath(void) {
    const char* env = getenv("COPPER_GUI_PLUGIN");
    if (env && fileExists(env)) return strdup(env);
    char* exe = platform_exePath();
    if (!exe) return NULL;
    char* dir = platform_dirname(exe);
    free(exe);
    if (!dir) return NULL;
    const char* candidates[] = {"/" PLUGIN_NAME, "/../lib/copper/" PLUGIN_NAME};
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(dir) + strlen(candidates[i]) + 1;
        char* p = (char*)malloc(n);
        snprintf(p, n, "%s%s", dir, candidates[i]);
        if (fileExists(p)) {
            free(dir);
            return p;
        }
        free(p);
    }
    free(dir);
    return NULL;
}

static ObjModule* loadGui(void) {
    char err[512] = "";
    void* h = NULL;
    const char* data;
    size_t length;
    if (bundle_findBlob("gui", &data, &length)) {
        h = dynlib_openBytes(data, length, "gui", err, sizeof err);
    } else {
        char* path = gui_pluginPath();
        if (!path) {
            vm_raise(vm.importError, "gui plugin '%s' not found next to the copper executable", PLUGIN_NAME);
            return NULL;
        }
        h = dynlib_open(path, err, sizeof err);
        free(path);
    }
    if (!h) {
        vm_raise(vm.importError, "the gui module needs GTK 3 (install libgtk-3-0): %s", err);
        return NULL;
    }
    ObjModule* (*init)(void) = (ObjModule * (*)(void)) dynlib_symbol(h, "copper_gui_init");
    if (!init) {
        vm_raise(vm.importError, "invalid gui plugin (no copper_gui_init)");
        return NULL;
    }
    return init();
}

void registerGui(void) { registerNativeModule("gui", loadGui); }
