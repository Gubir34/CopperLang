#ifndef COPPER_COMMON_H
#define COPPER_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define COPPER_VERSION "0.1.0"
#define COPPER_EXT ".cppr"

#define UINT8_COUNT 256
#define MAX_ARGS 255

#if defined(__GNUC__) || defined(__clang__)
  #define NOINLINE __attribute__((noinline))
  #define CURRENT_STACK_POS() ((uintptr_t)__builtin_frame_address(0))
#elif defined(_MSC_VER)
  #include <intrin.h>
  #define NOINLINE __declspec(noinline)
  #define CURRENT_STACK_POS() ((uintptr_t)_AddressOfReturnAddress())
#else
  #define NOINLINE
  static inline uintptr_t copperStackPos(void) { volatile char here = 0; return (uintptr_t)&here; }
  #define CURRENT_STACK_POS() copperStackPos()
#endif

#if defined(ESP_PLATFORM)
  #define COPPER_OS "esp32"
#elif defined(_WIN32)
  #define COPPER_OS "windows"
#elif defined(__APPLE__)
  #define COPPER_OS "macos"
#elif defined(__ANDROID__)
  #define COPPER_OS "android"
#elif defined(__linux__)
  #define COPPER_OS "linux"
#else
  #define COPPER_OS "unknown"
#endif

#endif
