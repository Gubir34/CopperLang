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
bool native_compilerWorks(const char* cc);   /* `cc --version` runs (cl: found on PATH) */

/* compiles C source into a shared library returned in *lib (malloc'd) */
bool native_compile(const char* src, size_t length, const char* cc, bool ir, bool showErrors, char** lib,
                    size_t* libSize);

/* loads a library made by native_generate for fns; with bind, the functions start using it */
bool native_load(const char* lib, size_t libSize, ObjFunction** fns, int count, bool bind, char* err,
                 size_t errSize);

/* the bytecode analysis, shared with the LLVM IR generator */
int native_instrLength(ObjFunction* f, int off);
bool native_isJump(uint8_t op);
int native_jumpTarget(const uint8_t* code, int off);
bool native_analyze(ObjFunction* f, uint8_t* start, uint8_t* target);
bool native_analyzeDepth(ObjFunction* f, int* depth);
uint32_t native_fingerprint(ObjFunction** fns, int count);
const char* native_opName(int op);

/* copper build --llvm: the same translation into LLVM IR (llvm.c), compiled by clang */
bool llvm_generate(ObjFunction** fns, int count, StrBuf* out);
char* llvm_findCompiler(const char* requested);

#endif
