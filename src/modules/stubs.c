#include "modules.h"

#ifndef COPPER_HAS_GUI
#include "../vm.h"

static ObjModule* initGuiMissing(void) {
    vm_raise(vm.importError, "this copper was built without GUI support "
                             "(rebuild with GTK3 development files installed)");
    return NULL;
}

void registerGui(void) { registerNativeModule("gui", initGuiMissing); }
#endif
