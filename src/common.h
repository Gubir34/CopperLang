#ifndef COPPER_COMMON_H
#define COPPER_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define COPPER_VERSION "0.1.0"
#define COPPER_EXT ".cppr"

#define UINT8_COUNT 256
#define MAX_ARGS 255

#if defined(_WIN32)
  #define COPPER_OS "windows"
#elif defined(__APPLE__)
  #define COPPER_OS "macos"
#elif defined(__linux__)
  #define COPPER_OS "linux"
#else
  #define COPPER_OS "unknown"
#endif

#endif
