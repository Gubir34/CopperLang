#ifndef COPPER_NATIVE_H
#define COPPER_NATIVE_H

#include <stdbool.h>
#include "util.h"

/* `copper build --native`: translate bytecode to C and compile it with a C compiler. */
bool native_build(const char* src, const char* out, StrBuf* payload, const char* cc);

#endif
