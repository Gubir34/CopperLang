#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dynlib.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void* dynlib_open(const char* path, char* err, size_t errSize) {
    HMODULE h = LoadLibraryA(path);
    if (!h) snprintf(err, errSize, "LoadLibrary failed (error %lu)", (unsigned long)GetLastError());
    return (void*)h;
}

void* dynlib_symbol(void* lib, const char* name) {
    return (void*)GetProcAddress((HMODULE)lib, name);
}

void* dynlib_openEx(const char* path, int flags, char* err, size_t errSize) {
    (void)flags;
    if (!path) return (void*)GetModuleHandleW(NULL);
    wchar_t wpath[MAX_PATH * 4];
    HMODULE h = NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof wpath / sizeof wpath[0])) > 0) {
        if (strchr(path, '\\') || strchr(path, '/')) {
            /* a path: its directory is searched for the DLL's own dependencies (python3XY.dll
               next to vcruntime140.dll, for instance) */
            wchar_t full[MAX_PATH * 4];
            DWORD n = GetFullPathNameW(wpath, (DWORD)(sizeof full / sizeof full[0]), full, NULL);
            h = (n > 0 && n < sizeof full / sizeof full[0]) ? LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH)
                                                            : LoadLibraryW(wpath);
        } else {
            h = LoadLibraryW(wpath);
        }
    } else {
        h = LoadLibraryA(path);
    }
    if (!h) {
        DWORD code = GetLastError();
        char msg[256] = "";
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, msg, sizeof msg, NULL);
        size_t n = strlen(msg);
        while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == '.')) msg[--n] = '\0';
        snprintf(err, errSize, "%s: %s (error %lu)", path, n ? msg : "LoadLibrary failed", (unsigned long)code);
    }
    return (void*)h;
}

void dynlib_close(void* lib) {
    if (lib && (HMODULE)lib != GetModuleHandleW(NULL)) FreeLibrary((HMODULE)lib);
}

char* dynlib_tempDir(void) {
    char buf[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof buf, buf);
    if (n == 0 || n > MAX_PATH) strcpy(buf, ".\\");
    size_t len = strlen(buf);
    if (len > 1 && (buf[len - 1] == '\\' || buf[len - 1] == '/')) buf[len - 1] = '\0';
    char* r = (char*)malloc(strlen(buf) + 1);
    strcpy(r, buf);
    return r;
}

/* loaded DLLs cannot be deleted: remember them and clean up at exit */
static char* pendingDelete[16];
static HMODULE pendingModule[16];
static int pendingCount = 0;

static void cleanupTemp(void) {
    for (int i = 0; i < pendingCount; i++) {
        FreeLibrary(pendingModule[i]);
        DeleteFileA(pendingDelete[i]);
        free(pendingDelete[i]);
    }
    pendingCount = 0;
}

void* dynlib_openBytes(const char* data, size_t length, const char* tag, char* err, size_t errSize) {
    char* dir = dynlib_tempDir();
    char path[MAX_PATH * 2];
    snprintf(path, sizeof path, "%s\\copper_%s_%lu_%d.dll", dir, tag, (unsigned long)GetCurrentProcessId(), pendingCount);
    free(dir);
    FILE* f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errSize, "cannot write '%s'", path);
        return NULL;
    }
    size_t w = fwrite(data, 1, length, f);
    fclose(f);
    if (w != length) {
        snprintf(err, errSize, "cannot write '%s'", path);
        DeleteFileA(path);
        return NULL;
    }
    HMODULE h = LoadLibraryA(path);
    if (!h) {
        snprintf(err, errSize, "LoadLibrary failed (error %lu)", (unsigned long)GetLastError());
        DeleteFileA(path);
        return NULL;
    }
    if (pendingCount < 16) {
        if (pendingCount == 0) atexit(cleanupTemp);
        pendingModule[pendingCount] = h;
        pendingDelete[pendingCount] = (char*)malloc(strlen(path) + 1);
        strcpy(pendingDelete[pendingCount++], path);
    }
    return (void*)h;
}

#else
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

void* dynlib_open(const char* path, char* err, size_t errSize) {
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) snprintf(err, errSize, "%s", dlerror());
    return h;
}

void* dynlib_symbol(void* lib, const char* name) { return dlsym(lib, name); }

void* dynlib_openEx(const char* path, int flags, char* err, size_t errSize) {
    void* h = dlopen(path, RTLD_NOW | ((flags & DYNLIB_GLOBAL) ? RTLD_GLOBAL : RTLD_LOCAL));
    if (!h) snprintf(err, errSize, "%s", dlerror());
    return h;
}

void dynlib_close(void* lib) {
    if (lib) dlclose(lib);
}

char* dynlib_tempDir(void) {
    const char* t = getenv("TMPDIR");
#ifdef __ANDROID__
    if (!t || !*t) t = "/data/local/tmp";   /* Android has no /tmp; Termux sets TMPDIR */
#else
    if (!t || !*t) t = "/tmp";
#endif
    char* r = (char*)malloc(strlen(t) + 1);
    strcpy(r, t);
    size_t n = strlen(r);
    if (n > 1 && r[n - 1] == '/') r[n - 1] = '\0';
    return r;
}

static bool writeAll(int fd, const char* data, size_t length) {
    size_t done = 0;
    while (done < length) {
        ssize_t w = write(fd, data + done, length - done);
        if (w <= 0) return false;
        done += (size_t)w;
    }
    return true;
}

/* writes the library to fd and dlopens it through path */
static void* openFd(int fd, const char* path, const char* data, size_t length, char* err, size_t errSize) {
    if (!writeAll(fd, data, length)) {
        snprintf(err, errSize, "write failed");
        return NULL;
    }
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) snprintf(err, errSize, "%s", dlerror());
    return h;
}

void* dynlib_openBytes(const char* data, size_t length, const char* tag, char* err, size_t errSize) {
    char path[4096];
    int fd;
#if defined(__linux__) && defined(MFD_CLOEXEC) && (!defined(__ANDROID__) || __ANDROID_API__ >= 30)
#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U
#endif
    /* with vm.memfd_noexec set, a memfd is only executable when asked for with MFD_EXEC,
       which kernels before 6.3 reject */
    fd = memfd_create(tag, MFD_CLOEXEC | MFD_EXEC);
    if (fd < 0) fd = memfd_create(tag, MFD_CLOEXEC);
    if (fd >= 0) {
        snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
        void* h = openFd(fd, path, data, length, err, errSize);
        /* a loaded memfd stays open: if its number were reused, a later /proc/self/fd/N would
           be taken by dlopen for the library already loaded under that name */
        if (h) return h;
        close(fd);   /* e.g. memfds may not be executable here: try a file */
    }
#endif
    char* dir = dynlib_tempDir();
    snprintf(path, sizeof path, "%s/copper_%s_XXXXXX", dir, tag);
    free(dir);
    fd = mkstemp(path);
    if (fd < 0) {
        snprintf(err, errSize, "cannot create a temporary file");
        return NULL;
    }
    void* h = openFd(fd, path, data, length, err, errSize);
    unlink(path);   /* a loaded library stays mapped */
    close(fd);
    return h;
}
#endif
