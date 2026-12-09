#ifndef COPPER_PLATFORM_H
#define COPPER_PLATFORM_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
  #define PATH_SEP '\\'
#else
  #define PATH_SEP '/'
#endif

/* Reads a whole file into a malloc'd NUL-terminated buffer. NULL on failure. */
char* platform_readFile(const char* path, size_t* outSize);
bool platform_writeFile(const char* path, const char* data, size_t size, bool append);
bool platform_fileExists(const char* path);
bool platform_isDir(const char* path);
/* Lists directory entries; calls cb for each (excluding . and ..). */
bool platform_listDir(const char* path, void (*cb)(const char* name, void* ud), void* ud);
bool platform_mkdir(const char* path);
bool platform_remove(const char* path);

/* Absolute path of the running executable (malloc'd) or NULL. */
char* platform_exePath(void);
/* Directory part of a path (malloc'd). */
char* platform_dirname(const char* path);
bool platform_makeExecutable(const char* path);

double platform_time(void);      /* wall clock, seconds since epoch */
int64_t platform_timeNs(void);   /* wall clock, nanoseconds since epoch */
bool platform_random(unsigned char* buf, size_t n);  /* n bytes from the OS CSPRNG */
double platform_clock(void);     /* monotonic seconds */
void platform_sleep(double seconds);

/* Terminal */
void platform_enableAnsi(void);          /* Windows: enable VT processing + UTF-8 */
bool platform_termSize(int* cols, int* rows);
void platform_rawMode(bool enable);
/* Reads a key in raw mode. Returns -1 on timeout. timeoutMs < 0 = block. */
/* one byte from stdin: -1 on timeout (or interrupted wait), -2 at end of input / error */
int platform_readByte(int timeoutMs);

int platform_system(const char* cmd);
/* ends the program (on a board: restarts it) */
void platform_exit(int code);

/* roughly how many bytes of C stack the calling thread has left */
size_t platform_stackAvailable(void);

#endif
