#ifndef COPPER_MODULES_H
#define COPPER_MODULES_H

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E 2.71828182845904523536
#endif

void registerStdlib(void);   /* math, time, random, os, json and the ones below */
void registerRe(void);       /* re */
void registerHashing(void);  /* hashlib, base64 */
void registerSystem(void);   /* subprocess, sys */
void registerFfi(void);      /* ffi */
void registerPython(void);   /* python */
void registerBinary(void);   /* struct, binascii, crc */
void registerSerial(void);   /* serial */
void registerNet(void);      /* socket, select */
void registerTensor(void);   /* tensor */
#include "../object.h"
void systemExtendOs(ObjModule* os);   /* os.path, getcwd, environ ... (system.c) */
void registerTui(void);      /* tui */
void registerGui(void);      /* gui (raises ImportError when built without libui) */

#include <stdbool.h>
/* Linux builds the gui module as a plugin loaded on `import gui`, so copper itself does
   not depend on GTK. gui_pluginPath() returns the plugin file (malloc'd) or NULL. */
bool gui_isPlugin(void);
char* gui_pluginPath(void);

#endif
