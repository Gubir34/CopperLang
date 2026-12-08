#ifndef COPPER_MODULES_H
#define COPPER_MODULES_H

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E 2.71828182845904523536
#endif

void registerStdlib(void);   /* math, time, random, os, json */
void registerTui(void);      /* tui */
void registerGui(void);      /* gui (no-op stub when built without libui) */

#endif
