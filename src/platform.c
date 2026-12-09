#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S   /* declares rand_s() */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform.h"

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <conio.h>
  #include <direct.h>
  #include <io.h>
  #include <sys/stat.h>
#elif defined(ESP_PLATFORM)   /* ESP-IDF: newlib with a POSIX-like VFS, FreeRTOS */
  #include <dirent.h>
  #include <sys/stat.h>
  #include <sys/time.h>
  #include <unistd.h>
  #include "esp_random.h"
  #include "esp_system.h"
  #include "freertos/FreeRTOS.h"
  #include "freertos/task.h"
#else
  #include <dirent.h>
  #include <poll.h>
  #include <sys/ioctl.h>
  #include <sys/stat.h>
  #include <sys/time.h>
  #include <termios.h>
  #include <unistd.h>
  #ifdef __APPLE__
    #include <mach-o/dyld.h>
  #endif
#endif

char* platform_readFile(const char* path, size_t* outSize) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f);
    if (size < 0) { fclose(f); return NULL; }
    rewind(f);
    char* buf = (char*)malloc((size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[n] = '\0';
    if (outSize) *outSize = n;
    return buf;
}

bool platform_writeFile(const char* path, const char* data, size_t size, bool append) {
    FILE* f = fopen(path, append ? "ab" : "wb");
    if (!f) return false;
    size_t n = fwrite(data, 1, size, f);
    fclose(f);
    return n == size;
}

bool platform_fileExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

bool platform_isDir(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

bool platform_listDir(const char* path, void (*cb)(const char*, void*), void* ud) {
#ifdef _WIN32
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s\\*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..")) cb(fd.cFileName, ud);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return true;
#else
    DIR* d = opendir(path);
    if (!d) return false;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) cb(e->d_name, ud);
    }
    closedir(d);
    return true;
#endif
}

bool platform_mkdir(const char* path) {
#ifdef _WIN32
    return _mkdir(path) == 0;
#else
    return mkdir(path, 0755) == 0;
#endif
}

bool platform_remove(const char* path) {
    /* a symbolic link goes away itself; what it points to is left alone */
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryA(path) != 0 : DeleteFileA(path) != 0;
#elif !defined(ESP_PLATFORM)
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) return unlink(path) == 0;
#endif
    if (platform_isDir(path)) {
#ifdef _WIN32
        return _rmdir(path) == 0;
#else
        return rmdir(path) == 0;
#endif
    }
    return remove(path) == 0;
}

char* platform_exePath(void) {
#if defined(ESP_PLATFORM)
    return NULL;   /* no executable file on a board */
#elif defined(_WIN32)
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return NULL;
    char* r = (char*)malloc(n + 1);
    memcpy(r, buf, n + 1);
    return r;
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    char* buf = (char*)malloc(size + 1);
    if (_NSGetExecutablePath(buf, &size) != 0) { free(buf); return NULL; }
    char* real = realpath(buf, NULL);
    free(buf);
    return real;
#elif defined(__linux__)
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return NULL;
    buf[n] = '\0';
    char* r = (char*)malloc(n + 1);
    memcpy(r, buf, n + 1);
    return r;
#else
    return NULL;
#endif
}

char* platform_dirname(const char* path) {
    const char* slash = strrchr(path, '/');
#ifdef _WIN32
    const char* bs = strrchr(path, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (!slash) {
        char* r = (char*)malloc(2);
        strcpy(r, ".");
        return r;
    }
    size_t n = (size_t)(slash - path);
    if (n == 0) n = 1;
    char* r = (char*)malloc(n + 1);
    memcpy(r, path, n);
    r[n] = '\0';
    return r;
}

bool platform_makeExecutable(const char* path) {
#if defined(_WIN32) || defined(ESP_PLATFORM)
    (void)path;
    return true;
#else
    return chmod(path, 0755) == 0;
#endif
}

double platform_time(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (double)(t - 116444736000000000ULL) / 1e7;
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + tv.tv_usec / 1e6;
#endif
}

bool platform_random(unsigned char* buf, size_t n) {
#if defined(ESP_PLATFORM)
    esp_fill_random(buf, n);   /* the hardware random number generator */
    return true;
#elif defined(_WIN32)
    for (size_t i = 0; i < n;) {
        unsigned int v;
        if (rand_s(&v) != 0) return false;
        for (int k = 0; k < 4 && i < n; k++, i++) buf[i] = (unsigned char)(v >> (8 * k));
    }
    return true;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(buf, n);
    return true;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    size_t got = fread(buf, 1, n, f);
    fclose(f);
    return got == n;
#endif
}

int64_t platform_timeNs(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t - 116444736000000000ULL) * 100;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}

double platform_clock(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
#endif
}

void platform_sleep(double seconds) {
    if (seconds <= 0) return;
#ifdef _WIN32
    Sleep((DWORD)(seconds * 1000));
#elif defined(ESP_PLATFORM)
    TickType_t ticks = (TickType_t)(seconds * 1000.0 / portTICK_PERIOD_MS);
    if (ticks > 0) vTaskDelay(ticks);
    else usleep((useconds_t)(seconds * 1e6));
#else
    struct timespec ts;
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    nanosleep(&ts, NULL);
#endif
}

/* ---------------- terminal ---------------- */

void platform_enableAnsi(void) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) SetConsoleMode(h, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
#endif
}

bool platform_termSize(int* cols, int* rows) {
#if defined(ESP_PLATFORM)
    *cols = 80;
    *rows = 24;
    return false;
#elif defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) { *cols = 80; *rows = 24; return false; }
    *cols = info.srWindow.Right - info.srWindow.Left + 1;
    *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return true;
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
        return true;
    }
    *cols = 80;
    *rows = 24;
    return false;
#endif
}

#if defined(ESP_PLATFORM)
#elif !defined(_WIN32)
static struct termios origTermios;
static bool rawEnabled = false;
#else
static DWORD origInMode = 0;
static bool rawEnabled = false;
#endif

void platform_rawMode(bool enable) {
#if defined(ESP_PLATFORM)
    (void)enable;   /* the board's serial console is raw already */
#elif defined(_WIN32)
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (enable && !rawEnabled) {
        GetConsoleMode(in, &origInMode);
        SetConsoleMode(in, (origInMode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) | 0x0200 /* VT input */);
        rawEnabled = true;
    } else if (!enable && rawEnabled) {
        SetConsoleMode(in, origInMode);
        rawEnabled = false;
    }
#else
    if (enable && !rawEnabled) {
        if (tcgetattr(STDIN_FILENO, &origTermios) != 0) return;
        struct termios raw = origTermios;
        raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
        raw.c_cflag |= CS8;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        rawEnabled = true;
    } else if (!enable && rawEnabled) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &origTermios);
        rawEnabled = false;
    }
#endif
}

int platform_readByte(int timeoutMs) {
#if defined(ESP_PLATFORM)
    for (int waited = 0;; waited += 10) {
        int c = getchar();
        if (c != EOF) return c;
        clearerr(stdin);
        if (timeoutMs >= 0 && waited >= timeoutMs) return -1;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
#elif defined(_WIN32)
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD wait = timeoutMs < 0 ? INFINITE : (DWORD)timeoutMs;
    for (;;) {
        DWORD w = WaitForSingleObject(in, wait);
        if (w == WAIT_TIMEOUT) return -1;
        if (w != WAIT_OBJECT_0) return -2;
        char c;
        DWORD n = 0;
        INPUT_RECORD rec;
        DWORD peeked = 0;
        if (PeekConsoleInputA(in, &rec, 1, &peeked) && peeked > 0 && rec.EventType != KEY_EVENT) {
            ReadConsoleInputA(in, &rec, 1, &peeked);  /* discard non-key events */
            continue;
        }
        if (PeekConsoleInputA(in, &rec, 1, &peeked) && peeked > 0 && rec.EventType == KEY_EVENT && !rec.Event.KeyEvent.bKeyDown) {
            ReadConsoleInputA(in, &rec, 1, &peeked);
            continue;
        }
        if (!ReadFile(in, &c, 1, &n, NULL) || n == 0) return -2;
        return (unsigned char)c;
    }
#else
    struct pollfd p;
    p.fd = STDIN_FILENO;
    p.events = POLLIN;
    int r = poll(&p, 1, timeoutMs);
    if (r == 0) return -1;
    if (r < 0) return errno == EINTR ? -1 : -2;   /* EINTR: e.g. SIGWINCH on resize */
    unsigned char c;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n == 1) return c;
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return -1;
    return -2;
#endif
}

void platform_exit(int code) {
    fflush(stdout);
    fflush(stderr);
#ifdef ESP_PLATFORM
    printf("\n[exit(%d): restarting]\n", code);
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
#else
    exit(code);
#endif
}

int platform_system(const char* cmd) {
    fflush(stdout);
#ifdef ESP_PLATFORM
    (void)cmd;
    return -1;   /* no shell on a board */
#else
    return system(cmd);
#endif
}

#ifdef _WIN32
size_t platform_stackAvailable(void) {
    MEMORY_BASIC_INFORMATION mbi;
    char here = 0;
    if (VirtualQuery(&here, &mbi, sizeof mbi) == 0) return (size_t)1 << 20;
    return (size_t)(&here - (char*)mbi.AllocationBase);   /* the stack's reservation starts there */
}
#elif defined(ESP_PLATFORM)
size_t platform_stackAvailable(void) {
    /* what is left of this FreeRTOS task's stack (the high-water mark, in bytes) */
    return (size_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
}
#else
#include <sys/resource.h>
size_t platform_stackAvailable(void) {
    struct rlimit rl;
    size_t size = (size_t)8 << 20;
    if (getrlimit(RLIMIT_STACK, &rl) == 0) {
        if (rl.rlim_cur == RLIM_INFINITY) size = (size_t)64 << 20;
        else size = (size_t)rl.rlim_cur;
    }
    if (size > ((size_t)256 << 20)) size = (size_t)256 << 20;
    return size;
}
#endif
