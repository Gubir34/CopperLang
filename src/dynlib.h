#ifndef COPPER_DYNLIB_H
#define COPPER_DYNLIB_H

#include <stddef.h>

/* Shared libraries (gui plugin, native code of `copper build --native`). */
void* dynlib_open(const char* path, char* err, size_t errSize);
/* loads a library held in memory (Linux: memfd, elsewhere: a temporary file) */
void* dynlib_openBytes(const char* data, size_t length, const char* tag, char* err, size_t errSize);
void* dynlib_symbol(void* lib, const char* name);
/* path in UTF-8, or NULL for the running program; DYNLIB_GLOBAL makes the library's symbols
   visible to libraries loaded after it (RTLD_GLOBAL; Windows has no such distinction) */
#define DYNLIB_GLOBAL 1
void* dynlib_openEx(const char* path, int flags, char* err, size_t errSize);
void dynlib_close(void* lib);
/* malloc'd path of the system temporary directory */
char* dynlib_tempDir(void);

#endif
