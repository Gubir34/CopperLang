#ifndef COPPER_BUILTINS_H
#define COPPER_BUILTINS_H

#include "object.h"
#include "vm.h"

/* Helpers shared by native modules. All return false after raising. */
bool getKwarg(const char* name, Value* out);
bool checkNoKwargs(const char* fname);
bool argString(Value v, const char* fname, int idx, ObjString** out);
bool argInt(Value v, const char* fname, int idx, int64_t* out);
bool argNumber(Value v, const char* fname, int idx, double* out);
bool sortList(ObjList* l, Value key, bool reverse);
/* str, or a list/tuple of ints 0..255, as a malloc'd buffer (free it); raises on anything else */
bool toByteBuffer(Value v, const char* what, unsigned char** out, int* outLen);
int unicode_lower(int cp);   /* simple case mapping (Latin, Greek, Cyrillic) */
int unicode_upper(int cp);

void initCollections(void);
void initFileIO(void);
#include <stdio.h>
Value fileio_wrap(FILE* fp, const char* name, const char* mode);   /* sys.stdout & co */
bool n_tuple(int argc, Value* args, Value* result);
bool n_set(int argc, Value* args, Value* result);

#define NATIVE(name) static bool name(int argc, Value* args, Value* result)
#define RETURN(v) do { *result = (v); return true; } while (0)
#define UNUSED (void)argc; (void)args

#endif
