#ifndef COPPER_NATIVE_H
#define COPPER_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include "object.h"
#include "util.h"

/* `copper build --native`: bytecode -> C -> shared library embedded in the executable. */

typedef struct {
    ObjFunction** items;
    int count, capacity;
} NativeFnList;

/* appends fn and, recursively, the functions among its constants: the order in which the
   generator numbers functions and the loader binds them */
void native_collect(ObjFunction* fn, NativeFnList* list);

/* writes the C translation of fns; false if the bytecode cannot be translated */
bool native_generate(ObjFunction** fns, int count, StrBuf* out);

/* the C compiler to use (requested, else $CC, else cl/cc, gcc, clang), malloc'd; NULL if none works */
char* native_findCompiler(const char* requested);

/* compiles C source into a shared library returned in *lib (malloc'd) */
bool native_compile(const char* csrc, size_t length, const char* cc, bool showErrors, char** lib, size_t* libSize);

/* loads a library made by native_generate for fns; with bind, the functions start using it */
bool native_load(const char* lib, size_t libSize, ObjFunction** fns, int count, bool bind, char* err,
                 size_t errSize);

#endif
