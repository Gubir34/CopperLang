#ifndef COPPER_DYNLIB_H
#define COPPER_DYNLIB_H

#include <stddef.h>

/* Shared libraries (gui plugin, native code of `copper build --native`). */
void* dynlib_open(const char* path, char* err, size_t errSize);
/* loads a library held in memory (Linux: memfd, elsewhere: a temporary file) */
void* dynlib_openBytes(const char* data, size_t length, const char* tag, char* err, size_t errSize);
void* dynlib_symbol(void* lib, const char* name);
/* malloc'd path of the system temporary directory */
char* dynlib_tempDir(void);

#endif
