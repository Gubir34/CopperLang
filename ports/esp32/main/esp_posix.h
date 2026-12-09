/* Included before every source of the ESP32 port: what the desktop sources expect from a
   POSIX system and ESP-IDF does not have (no processes on a board). The calls fail at run
   time with ENOSYS, so they raise OSError instead of breaking the build. */
#ifndef COPPER_ESP_POSIX_H
#define COPPER_ESP_POSIX_H
#ifndef __ASSEMBLER__
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
/* no symbolic links on a board's file systems */
#define lstat(path, st) stat(path, st)
/* newlib's stubs for these live in libnosys, whose directory functions clash with the VFS's */
#define chdir(path) ((void)(path), errno = ENOSYS, -1)
#define chmod(path, mode) ((void)(path), (void)(mode), errno = ENOSYS, -1)
/* the heap the virtual machine may grow to before it first collects (main.c: more with PSRAM) */
#include <stddef.h>
extern size_t copper_gc_min_heap;
#endif
#endif
