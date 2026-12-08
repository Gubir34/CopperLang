#include <stdlib.h>

#include "modules.h"

#if !defined(COPPER_HAS_GUI) && !defined(COPPER_GUI_PLUGIN)
#include "../vm.h"

static ObjModule* initGuiMissing(void) {
    vm_raise(vm.importError, "this copper was built without GUI support "
                             "(rebuild with GTK3 development files installed)");
    return NULL;
}

void registerGui(void) { registerNativeModule("gui", initGuiMissing); }
#endif

#ifndef COPPER_GUI_PLUGIN
bool gui_isPlugin(void) { return false; }
char* gui_pluginPath(void) { return NULL; }
#endif
