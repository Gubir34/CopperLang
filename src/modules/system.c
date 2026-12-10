/* _subprocess (the core of the subprocess module), sys, and os additions: os.path, getcwd,
   chdir, environ, stat, rename, rmdir, getpid, cpu_count ... */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* sysconf(_SC_NPROCESSORS_ONLN) and friends */
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#ifdef __ANDROID__
#define SHELL_PATH "/system/bin/sh"      /* Android has no /bin/sh */
#else
#define SHELL_PATH "/bin/sh"
#endif
#endif

#include "../builtins.h"
#include "../memory.h"
#include "../modpath.h"
#include "../object.h"
#include "../platform.h"
#include "../util.h"
#include "../vm.h"
#include "modules.h"

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static bool raiseOs(const char* what, const char* path) {
    return vm_raise(vm.ioError, "[Errno %d] %s: '%s'", errno, strerror(errno), path ? path : what);
}

/* ------------------------------------------------------------------ */
/* _subprocess.run(args, shell, cwd, env, input, timeout, capture)     */
/*   -> (returncode, stdout, stderr); returncode -9 after a timeout    */
/* ------------------------------------------------------------------ */

typedef struct {
    char** argv;   /* NULL-terminated, malloc'd strings */
    int argc;
} Argv;

static void freeArgv(Argv* a) {
    for (int i = 0; i < a->argc; i++) free(a->argv[i]);
    free(a->argv);
}

static char* dupStr(const char* s, int n) {
    char* r = (char*)malloc((size_t)n + 1);
    memcpy(r, s, (size_t)n);
    r[n] = '\0';
    return r;
}

static bool buildArgv(Value cmd, bool shell, Argv* out) {
    out->argc = 0;
    out->argv = NULL;
    if (IS_STRING(cmd)) {
        out->argv = (char**)malloc(sizeof(char*) * 4);
        if (shell) {
#ifdef _WIN32
            out->argv[out->argc++] = dupStr("cmd.exe", 7);
            out->argv[out->argc++] = dupStr("/c", 2);
#else
            out->argv[out->argc++] = dupStr(SHELL_PATH, strlen(SHELL_PATH));
            out->argv[out->argc++] = dupStr("-c", 2);
#endif
        }
        out->argv[out->argc++] = dupStr(AS_CSTRING(cmd), AS_STRING(cmd)->length);
        out->argv[out->argc] = NULL;
        return true;
    }
    if (!IS_SEQ(cmd)) return vm_raise(vm.typeError, "args must be a string or a list of strings");
    ObjList* l = AS_LIST(cmd);
    if (l->items.count == 0) return vm_raise(vm.valueError, "args must not be empty");
    out->argv = (char**)malloc(sizeof(char*) * (size_t)(l->items.count + 3));
    for (int i = 0; i < l->items.count; i++) {
        ObjString* s = vm_toString(l->items.values[i]);
        if (!s) {
            freeArgv(out);
            return false;
        }
        out->argv[out->argc++] = dupStr(s->chars, s->length);
    }
    out->argv[out->argc] = NULL;
    return true;
}

#ifdef _WIN32
/* one argument quoted the way the C runtime splits command lines */
static void quoteArg(StrBuf* sb, const char* a) {
    if (*a && !strpbrk(a, " \t\n\v\"")) {
        sb_puts(sb, a);
        return;
    }
    sb_putc(sb, '"');
    for (const char* p = a;; p++) {
        int backslashes = 0;
        while (*p == '\\') { p++; backslashes++; }
        if (*p == '\0') {
            for (int i = 0; i < backslashes * 2; i++) sb_putc(sb, '\\');
            break;
        }
        if (*p == '"') {
            for (int i = 0; i < backslashes * 2 + 1; i++) sb_putc(sb, '\\');
        } else {
            for (int i = 0; i < backslashes; i++) sb_putc(sb, '\\');
        }
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

/* temp file handle for output; read back after the process ends */
static HANDLE tempHandle(char* pathOut) {
    char dir[MAX_PATH];
    GetTempPathA(MAX_PATH, dir);
    GetTempFileNameA(dir, "cpr", 0, pathOut);
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    return CreateFileA(pathOut, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY, NULL);
}

static bool runProcess(Argv* a, bool shellString, const char* cwd, const char* envBlock, const char* input, int inputLen,
                       double timeout, bool capture, int* code, char** out, size_t* outLen, char** err, size_t* errLen) {
    StrBuf cmd;
    sb_init(&cmd);
    for (int i = 0; i < a->argc; i++) {
        if (i) sb_putc(&cmd, ' ');
        if (shellString && i == a->argc - 1) sb_puts(&cmd, a->argv[i]);   /* cmd /c takes the rest as is */
        else quoteArg(&cmd, a->argv[i]);
    }
    char outPath[MAX_PATH], errPath[MAX_PATH], inPath[MAX_PATH];
    HANDLE hOut = INVALID_HANDLE_VALUE, hErr = INVALID_HANDLE_VALUE, hIn = INVALID_HANDLE_VALUE;
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    if (capture) {
        hOut = tempHandle(outPath);
        hErr = tempHandle(errPath);
        si.hStdOutput = hOut;
        si.hStdError = hErr;
    }
    if (input) {
        hIn = tempHandle(inPath);
        DWORD w;
        WriteFile(hIn, input, (DWORD)inputLen, &w, NULL);
        SetFilePointer(hIn, 0, NULL, FILE_BEGIN);
        si.hStdInput = hIn;
    }
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessA(NULL, cmd.data, NULL, NULL, TRUE, 0, (LPVOID)envBlock, cwd, &si, &pi);
    sb_free(&cmd);
    bool result = false;
    if (ok) {
        DWORD wait = WaitForSingleObject(pi.hProcess, timeout > 0 ? (DWORD)(timeout * 1000) : INFINITE);
        if (wait == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, INFINITE);
            *code = -9;
        } else {
            DWORD c = 0;
            GetExitCodeProcess(pi.hProcess, &c);
            *code = (int)c;
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        result = true;
    } else {
        errno = ENOENT;
    }
    if (hIn != INVALID_HANDLE_VALUE) { CloseHandle(hIn); DeleteFileA(inPath); }
    if (capture) {
        CloseHandle(hOut);
        CloseHandle(hErr);
        *out = platform_readFile(outPath, outLen);
        *err = platform_readFile(errPath, errLen);
        DeleteFileA(outPath);
        DeleteFileA(errPath);
    }
    return result;
}
#else
static void appendFd(int fd, StrBuf* sb, bool* open) {
    char buf[8192];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n > 0) sb_append(sb, buf, (int)n);
    else if (n == 0 || (errno != EINTR && errno != EAGAIN)) *open = false;
}

static bool runProcess(Argv* a, bool shellString, const char* cwd, char** envp, const char* input, int inputLen,
                       double timeout, bool capture, int* code, char** out, size_t* outLen, char** err, size_t* errLen) {
    (void)shellString;
    int inPipe[2] = {-1, -1}, outPipe[2] = {-1, -1}, errPipe[2] = {-1, -1}, execPipe[2];
    if ((input && pipe(inPipe) != 0) || (capture && (pipe(outPipe) != 0 || pipe(errPipe) != 0)) || pipe(execPipe) != 0)
        return false;
    fcntl(execPipe[1], F_SETFD, FD_CLOEXEC);
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        if (input) { dup2(inPipe[0], 0); close(inPipe[0]); close(inPipe[1]); }
        if (capture) {
            dup2(outPipe[1], 1);
            dup2(errPipe[1], 2);
            close(outPipe[0]); close(outPipe[1]); close(errPipe[0]); close(errPipe[1]);
        }
        close(execPipe[0]);
        if (cwd && chdir(cwd) != 0) {
            int e = errno;
            if (write(execPipe[1], &e, sizeof e) < 0) {}
            _exit(127);
        }
        if (envp) environ = envp;
        execvp(a->argv[0], a->argv);
        int e = errno;
        if (write(execPipe[1], &e, sizeof e) < 0) {}
        _exit(127);
    }
    close(execPipe[1]);
    int childErr = 0;
    ssize_t got = read(execPipe[0], &childErr, sizeof childErr);
    close(execPipe[0]);
    if (input) close(inPipe[0]);
    if (capture) { close(outPipe[1]); close(errPipe[1]); }
    if (got == (ssize_t)sizeof childErr) {   /* exec (or chdir) failed */
        if (input) close(inPipe[1]);
        if (capture) { close(outPipe[0]); close(errPipe[0]); }
        waitpid(pid, NULL, 0);
        errno = childErr;
        return false;
    }
    StrBuf so, se;
    sb_init(&so);
    sb_init(&se);
    int written = 0;
    bool outOpen = capture, errOpen = capture, inOpen = input != NULL;
    if (inOpen) {
        signal(SIGPIPE, SIG_IGN);
        fcntl(inPipe[1], F_SETFL, O_NONBLOCK);
    }
    double deadline = timeout > 0 ? platform_clock() + timeout : 0;
    bool timedOut = false;
    while (outOpen || errOpen || inOpen) {
        struct pollfd fds[3];
        int nf = 0, io = -1, ie = -1, ii = -1;
        if (outOpen) { fds[nf].fd = outPipe[0]; fds[nf].events = POLLIN; io = nf++; }
        if (errOpen) { fds[nf].fd = errPipe[0]; fds[nf].events = POLLIN; ie = nf++; }
        if (inOpen) { fds[nf].fd = inPipe[1]; fds[nf].events = POLLOUT; ii = nf++; }
        int wait = -1;
        if (deadline > 0) {
            double left = deadline - platform_clock();
            if (left <= 0) { timedOut = true; break; }
            wait = (int)(left * 1000) + 1;
        }
        int r = poll(fds, (nfds_t)nf, wait);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) break;
        if (r == 0) continue;
        if (io >= 0 && fds[io].revents) appendFd(outPipe[0], &so, &outOpen);
        if (ie >= 0 && fds[ie].revents) appendFd(errPipe[0], &se, &errOpen);
        if (ii >= 0 && fds[ii].revents) {
            ssize_t w = fds[ii].revents & POLLOUT ? write(inPipe[1], input + written, (size_t)(inputLen - written)) : -1;
            if (w > 0) written += (int)w;
            if (w < 0 && errno != EAGAIN) written = inputLen;
            if (written >= inputLen) { close(inPipe[1]); inOpen = false; }
        }
    }
    if (inOpen) close(inPipe[1]);
    if (capture) { close(outPipe[0]); close(errPipe[0]); }
    int status = 0;
    if (timedOut) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        *code = -9;
    } else {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        *code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;
        if (deadline > 0 && platform_clock() > deadline) *code = -9;
    }
    if (capture) {
        *out = so.data ? so.data : dupStr("", 0);
        *outLen = (size_t)so.length;
        *err = se.data ? se.data : dupStr("", 0);
        *errLen = (size_t)se.length;
    } else {
        sb_free(&so);
        sb_free(&se);
    }
    return true;
}
#endif

/* run(args, shell=false, cwd=nil, env=nil, input=nil, timeout=nil, capture=false) */
NATIVE(sp_run) {
    Value cmd = args[0];
    bool shell = argc > 1 && !isFalsey(args[1]);
    const char* cwd = argc > 2 && IS_STRING(args[2]) ? AS_CSTRING(args[2]) : NULL;
    Value env = argc > 3 ? args[3] : NIL_VAL;
    Value input = argc > 4 ? args[4] : NIL_VAL;
    double timeout = argc > 5 && IS_NUMBER(args[5]) ? AS_NUMBER(args[5]) : 0;
    bool capture = argc > 6 && !isFalsey(args[6]);
    if (!IS_NIL(input) && !IS_STRING(input)) return vm_raise(vm.typeError, "input must be a string");
    Argv a;
    if (!buildArgv(cmd, shell && IS_STRING(cmd), &a)) return false;
    if (shell && !IS_STRING(cmd)) {
        /* shell=true with a list: the shell runs the first item with the rest as its arguments */
#ifndef _WIN32
        char** nv = (char**)malloc(sizeof(char*) * (size_t)(a.argc + 3));
        nv[0] = dupStr(SHELL_PATH, strlen(SHELL_PATH));
        nv[1] = dupStr("-c", 2);
        for (int i = 0; i <= a.argc; i++) nv[i + 2] = a.argv[i];
        free(a.argv);
        a.argv = nv;
        a.argc += 2;
#endif
    }
#ifdef _WIN32
    char* envBlock = NULL;
    if (IS_DICT(env)) {
        StrBuf eb;
        sb_init(&eb);
        Table* t = &AS_DICT(env)->table;
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            ObjString* k = vm_toString(t->entries[i].key);
            ObjString* v = k ? vm_toString(t->entries[i].value) : NULL;
            if (!v) { sb_free(&eb); freeArgv(&a); return false; }
            sb_append(&eb, k->chars, k->length);
            sb_putc(&eb, '=');
            sb_append(&eb, v->chars, v->length);
            sb_putc(&eb, '\0');
        }
        sb_putc(&eb, '\0');
        envBlock = (char*)malloc((size_t)eb.length);
        memcpy(envBlock, eb.data, (size_t)eb.length);
        sb_free(&eb);
    }
    void* envArg = envBlock;
#else
    char** envp = NULL;
    int nenv = 0;
    if (IS_DICT(env)) {
        Table* t = &AS_DICT(env)->table;
        envp = (char**)malloc(sizeof(char*) * (size_t)(t->count + 1));
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            ObjString* k = vm_toString(t->entries[i].key);
            ObjString* v = k ? vm_toString(t->entries[i].value) : NULL;
            if (!v) {
                for (int j = 0; j < nenv; j++) free(envp[j]);
                free(envp);
                freeArgv(&a);
                return false;
            }
            char* e = (char*)malloc((size_t)(k->length + v->length + 2));
            memcpy(e, k->chars, (size_t)k->length);
            e[k->length] = '=';
            memcpy(e + k->length + 1, v->chars, (size_t)v->length + 1);
            envp[nenv++] = e;
        }
        envp[nenv] = NULL;
    }
    char** envArg = envp;
#endif
    int code = 0;
    char *out = NULL, *err = NULL;
    size_t outLen = 0, errLen = 0;
    bool ok = runProcess(&a, shell && IS_STRING(cmd), cwd, envArg, IS_NIL(input) ? NULL : AS_CSTRING(input),
                         IS_NIL(input) ? 0 : AS_STRING(input)->length, timeout, capture, &code, &out, &outLen, &err,
                         &errLen);
#ifdef _WIN32
    free(envBlock);
#else
    for (int j = 0; j < nenv; j++) free(envp[j]);
    free(envp);
#endif
    if (!ok) {
        int e = errno;
        char name[512];
        snprintf(name, sizeof name, "%s", a.argv[shell && IS_STRING(cmd) ? a.argc - 1 : 0]);
        freeArgv(&a);
        errno = e;
        return vm_raise(vm.ioError, "[Errno %d] %s: '%s'", e, strerror(e), name);
    }
    freeArgv(&a);
    Value items[3] = {INT_VAL(code), NIL_VAL, NIL_VAL};
    if (capture) {
        ObjString* so = copyString(out ? out : "", (int)outLen);
        vm_pushRoot(OBJ_VAL(so));
        ObjString* se = copyString(err ? err : "", (int)errLen);
        vm_pushRoot(OBJ_VAL(se));
        items[1] = OBJ_VAL(so);
        items[2] = OBJ_VAL(se);
        free(out);
        free(err);
        ObjTuple* t = newTuple(3, items);
        vm_popRoot();
        vm_popRoot();
        RETURN(OBJ_VAL(t));
    }
    RETURN(OBJ_VAL(newTuple(3, items)));
}

/* which(name): the full path of an executable on PATH, or nil */
NATIVE(sp_which) {
    UNUSED;
    ObjString* name;
    if (!argString(args[0], "which", 1, &name)) return false;
    if (strchr(name->chars, '/') || strchr(name->chars, PATH_SEP)) {
        RETURN(platform_fileExists(name->chars) ? args[0] : NIL_VAL);
    }
    const char* path = getenv("PATH");
    if (!path) RETURN(NIL_VAL);
#ifdef _WIN32
    const char sep = ';';
    const char* exts[] = {"", ".exe", ".cmd", ".bat", ".com", NULL};
#else
    const char sep = ':';
    const char* exts[] = {"", NULL};
#endif
    char full[4096];
    for (const char* p = path; *p;) {
        const char* e = strchr(p, sep);
        int len = e ? (int)(e - p) : (int)strlen(p);
        for (int k = 0; exts[k]; k++) {
            snprintf(full, sizeof full, "%.*s%c%s%s", len, p, PATH_SEP, name->chars, exts[k]);
            if (platform_fileExists(full) && !platform_isDir(full)) {
#ifndef _WIN32
                if (access(full, X_OK) != 0) continue;
#endif
                RETURN(OBJ_VAL(cstr(full)));
            }
        }
        if (!e) break;
        p = e + 1;
    }
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* _subprocess.spawn: a running child with pipes (Popen)                */
/* ------------------------------------------------------------------ */

enum { STREAM_INHERIT, STREAM_PIPE, STREAM_DEVNULL, STREAM_STDOUT };

static ObjClass* processClass;

typedef struct {
#ifdef _WIN32
    HANDLE process;
    HANDLE pipes[3];   /* parent ends: stdin (write), stdout, stderr (read); NULL when not piped */
    DWORD pid;
#else
    pid_t pid;
    int pipes[3];      /* -1 when not piped */
#endif
    bool exited;
    int code;
    StrBuf buf[3];     /* read ahead of readline, for stdout and stderr */
    bool eof[3];
} Proc;

static void procClosePipe(Proc* p, int i) {
#ifdef _WIN32
    if (p->pipes[i]) { CloseHandle(p->pipes[i]); p->pipes[i] = NULL; }
#else
    if (p->pipes[i] >= 0) { close(p->pipes[i]); p->pipes[i] = -1; }
#endif
}

static void procFree(void* ptr) {
    Proc* p = (Proc*)ptr;
    for (int i = 0; i < 3; i++) {
        procClosePipe(p, i);
        sb_free(&p->buf[i]);
    }
#ifdef _WIN32
    if (p->process) CloseHandle(p->process);
#else
    if (!p->exited) waitpid(p->pid, NULL, WNOHANG);   /* reap if it is already done */
#endif
    free(p);
}

static Proc* getProc(Value v) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->klass != processClass || !AS_INSTANCE(v)->foreign) {
        vm_raise(vm.typeError, "expected a process");
        return NULL;
    }
    return (Proc*)AS_INSTANCE(v)->foreign;
}

/* records the exit status if the child has ended (blocking: waits for it) */
static void procReap(Proc* p, bool block) {
    if (p->exited) return;
#ifdef _WIN32
    if (WaitForSingleObject(p->process, block ? INFINITE : 0) == WAIT_OBJECT_0) {
        DWORD c = 0;
        GetExitCodeProcess(p->process, &c);
        p->code = (int)c;
        p->exited = true;
    }
#else
    int status;
    pid_t r;
    do {
        r = waitpid(p->pid, &status, block ? 0 : WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == p->pid) {
        p->code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;
        p->exited = true;
    }
#endif
}

/* reads one chunk from pipe i into its buffer; false at end of stream */
static bool procFill(Proc* p, int i) {
    if (p->eof[i]) return false;
    char chunk[8192];
#ifdef _WIN32
    if (!p->pipes[i]) { p->eof[i] = true; return false; }
    DWORD got = 0;
    if (!ReadFile(p->pipes[i], chunk, sizeof chunk, &got, NULL) || got == 0) {
        p->eof[i] = true;
        return false;
    }
    sb_append(&p->buf[i], chunk, (int)got);
#else
    if (p->pipes[i] < 0) { p->eof[i] = true; return false; }
    ssize_t got;
    do {
        got = read(p->pipes[i], chunk, sizeof chunk);
    } while (got < 0 && errno == EINTR);
    if (got <= 0) {
        p->eof[i] = true;
        return false;
    }
    sb_append(&p->buf[i], chunk, (int)got);
#endif
    return true;
}

/* n bytes of buffer i as a value: text (\r\n read as \n) or a list of byte ints */
static Value procTake(Proc* p, int i, int n, bool text) {
    StrBuf* b = &p->buf[i];
    Value v;
    if (text) {
        StrBuf t;
        sb_init(&t);
        for (int k = 0; k < n; k++) {
            if (b->data[k] == '\r' && k + 1 < n && b->data[k + 1] == '\n') continue;
            sb_putc(&t, b->data[k]);
        }
        v = OBJ_VAL(copyString(t.data ? t.data : "", t.length));
        sb_free(&t);
    } else {
        ObjList* l = newList();
        vm_pushRoot(OBJ_VAL(l));
        for (int k = 0; k < n; k++) listAppend(l, INT_VAL((unsigned char)b->data[k]));
        vm_popRoot();
        v = OBJ_VAL(l);
    }
    if (b->length > n) memmove(b->data, b->data + n, (size_t)(b->length - n));
    b->length -= n;
    return v;
}

static int streamArg(Value v) {
    int i = IS_INT(v) ? (int)AS_INT(v) : 1;
    return i == 2 ? 2 : 1;
}

/* spawn(args, shell, cwd, env, stdin, stdout, stderr) -> process (modes: 0 inherit, 1 pipe, 2 devnull, 3 stdout) */
NATIVE(sp_spawn) {
    UNUSED;
    Value cmd = args[0];
    bool shell = !isFalsey(args[1]);
    const char* cwd = IS_STRING(args[2]) ? AS_CSTRING(args[2]) : NULL;
    Value env = args[3];
    int modes[3];
    for (int i = 0; i < 3; i++) modes[i] = IS_INT(args[4 + i]) ? (int)AS_INT(args[4 + i]) : STREAM_INHERIT;
    Argv a;
    if (!buildArgv(cmd, shell && IS_STRING(cmd), &a)) return false;
    Proc* p = (Proc*)calloc(1, sizeof(Proc));
    for (int i = 0; i < 3; i++) sb_init(&p->buf[i]);
#ifdef _WIN32
    StrBuf cl;
    sb_init(&cl);
    for (int i = 0; i < a.argc; i++) {
        if (i) sb_putc(&cl, ' ');
        if (shell && IS_STRING(cmd) && i == a.argc - 1) sb_puts(&cl, a.argv[i]);
        else quoteArg(&cl, a.argv[i]);
    }
    char* envBlock = NULL;
    if (IS_DICT(env)) {
        StrBuf eb;
        sb_init(&eb);
        Table* t = &AS_DICT(env)->table;
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            ObjString* k = vm_toString(t->entries[i].key);
            ObjString* v = k ? vm_toString(t->entries[i].value) : NULL;
            if (!v) { sb_free(&eb); sb_free(&cl); freeArgv(&a); free(p); return false; }
            sb_append(&eb, k->chars, k->length);
            sb_putc(&eb, '=');
            sb_append(&eb, v->chars, v->length);
            sb_putc(&eb, '\0');
        }
        sb_putc(&eb, '\0');
        envBlock = eb.data;
    }
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE child[3] = {GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)};
    HANDLE toClose[3] = {NULL, NULL, NULL};
    for (int i = 0; i < 3; i++) {
        if (modes[i] == STREAM_PIPE) {
            HANDLE r, w;
            CreatePipe(&r, &w, &sa, 0);
            HANDLE mine = i == 0 ? w : r, theirs = i == 0 ? r : w;
            SetHandleInformation(mine, HANDLE_FLAG_INHERIT, 0);
            p->pipes[i] = mine;
            child[i] = toClose[i] = theirs;
        } else if (modes[i] == STREAM_DEVNULL) {
            child[i] = toClose[i] = CreateFileA("NUL", i == 0 ? GENERIC_READ : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                &sa, OPEN_EXISTING, 0, NULL);
        }
    }
    if (modes[2] == STREAM_STDOUT) child[2] = child[1];
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child[0];
    si.hStdOutput = child[1];
    si.hStdError = child[2];
    PROCESS_INFORMATION pi;
    fflush(stdout);
    BOOL ok = CreateProcessA(NULL, cl.data, NULL, NULL, TRUE, 0, envBlock, cwd, &si, &pi);
    DWORD launchError = GetLastError();
    for (int i = 0; i < 3; i++) if (toClose[i]) CloseHandle(toClose[i]);
    sb_free(&cl);
    free(envBlock);
    if (!ok) {
        char name[512];
        snprintf(name, sizeof name, "%s", a.argv[shell && IS_STRING(cmd) ? a.argc - 1 : 0]);
        freeArgv(&a);
        for (int i = 0; i < 3; i++) procClosePipe(p, i);
        free(p);
        return vm_raise(vm.ioError, "[WinError %lu] cannot start '%s'", (unsigned long)launchError, name);
    }
    CloseHandle(pi.hThread);
    p->process = pi.hProcess;
    p->pid = pi.dwProcessId;
#else
    char** envp = NULL;
    int nenv = 0;
    if (IS_DICT(env)) {
        Table* t = &AS_DICT(env)->table;
        envp = (char**)malloc(sizeof(char*) * (size_t)(t->count + 1));
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            ObjString* k = vm_toString(t->entries[i].key);
            ObjString* v = k ? vm_toString(t->entries[i].value) : NULL;
            if (!v) {
                for (int j = 0; j < nenv; j++) free(envp[j]);
                free(envp);
                freeArgv(&a);
                free(p);
                return false;
            }
            char* e = (char*)malloc((size_t)(k->length + v->length + 2));
            memcpy(e, k->chars, (size_t)k->length);
            e[k->length] = '=';
            memcpy(e + k->length + 1, v->chars, (size_t)v->length + 1);
            envp[nenv++] = e;
        }
        envp[nenv] = NULL;
    }
    if (shell && !IS_STRING(cmd)) {
        char** nv = (char**)malloc(sizeof(char*) * (size_t)(a.argc + 3));
        nv[0] = dupStr(SHELL_PATH, strlen(SHELL_PATH));
        nv[1] = dupStr("-c", 2);
        for (int i = 0; i <= a.argc; i++) nv[i + 2] = a.argv[i];
        free(a.argv);
        a.argv = nv;
        a.argc += 2;
    }
    int fds[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}}, execPipe[2];
    for (int i = 0; i < 3; i++)
        if (modes[i] == STREAM_PIPE && pipe(fds[i]) != 0) return raiseOs("pipe", NULL);
    if (pipe(execPipe) != 0) return raiseOs("pipe", NULL);
    fcntl(execPipe[1], F_SETFD, FD_CLOEXEC);
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return raiseOs("fork", NULL);
    if (pid == 0) {
        for (int i = 0; i < 3; i++) {
            if (modes[i] == STREAM_PIPE) dup2(i == 0 ? fds[i][0] : fds[i][1], i);
            else if (modes[i] == STREAM_DEVNULL) {
                int nul = open("/dev/null", i == 0 ? O_RDONLY : O_WRONLY);
                if (nul >= 0) { dup2(nul, i); close(nul); }
            }
        }
        if (modes[2] == STREAM_STDOUT) dup2(1, 2);
        for (int i = 0; i < 3; i++) { if (fds[i][0] > 2) close(fds[i][0]); if (fds[i][1] > 2) close(fds[i][1]); }
        close(execPipe[0]);
        signal(SIGPIPE, SIG_DFL);
        if (cwd && chdir(cwd) != 0) {
            int e = errno;
            if (write(execPipe[1], &e, sizeof e) < 0) {}
            _exit(127);
        }
        if (envp) environ = envp;
        execvp(a.argv[0], a.argv);
        int e = errno;
        if (write(execPipe[1], &e, sizeof e) < 0) {}
        _exit(127);
    }
    close(execPipe[1]);
    int childErr = 0;
    ssize_t got = read(execPipe[0], &childErr, sizeof childErr);
    close(execPipe[0]);
    for (int i = 0; i < 3; i++) {
        p->pipes[i] = -1;
        if (modes[i] != STREAM_PIPE) continue;
        close(i == 0 ? fds[i][0] : fds[i][1]);
        p->pipes[i] = i == 0 ? fds[i][1] : fds[i][0];
        fcntl(p->pipes[i], F_SETFD, FD_CLOEXEC);   /* later children must not hold it open */
    }
    if (envp) {
        for (int j = 0; j < nenv; j++) free(envp[j]);
        free(envp);
    }
    p->pid = pid;
    if (got == (ssize_t)sizeof childErr) {
        char name[512];
        snprintf(name, sizeof name, "%s", a.argv[shell ? a.argc - 1 : 0]);
        freeArgv(&a);
        waitpid(pid, NULL, 0);
        for (int i = 0; i < 3; i++) procClosePipe(p, i);
        free(p);
        return vm_raise(vm.ioError, "[Errno %d] %s: '%s'", childErr, strerror(childErr), name);
    }
#endif
    freeArgv(&a);
    ObjInstance* in = newInstance(processClass);
    in->foreign = p;
    in->foreignFree = procFree;
    RETURN(OBJ_VAL(in));
}

/* read(stream, n=-1, text=true): n bytes (all, until the stream ends, when n < 0) */
NATIVE(pr_read) {
    Proc* p = getProc(args[0]);
    if (!p) return false;
    int i = streamArg(args[1]);
    int64_t n = argc > 2 && IS_INT(args[2]) ? AS_INT(args[2]) : -1;
    bool text = argc <= 3 || !isFalsey(args[3]);
    while ((n < 0 || p->buf[i].length < n) && procFill(p, i)) {}
    int take = n < 0 || p->buf[i].length < n ? p->buf[i].length : (int)n;
    RETURN(procTake(p, i, take, text));
}

/* readline(stream, text=true): up to and including the next newline; "" at the end */
NATIVE(pr_readline) {
    Proc* p = getProc(args[0]);
    if (!p) return false;
    int i = streamArg(args[1]);
    bool text = argc <= 2 || !isFalsey(args[2]);
    int scanned = 0;
    for (;;) {
        StrBuf* b = &p->buf[i];
        for (int k = scanned; k < b->length; k++)
            if (b->data[k] == '\n') RETURN(procTake(p, i, k + 1, text));
        scanned = b->length;
        if (!procFill(p, i)) RETURN(procTake(p, i, p->buf[i].length, text));
    }
}

/* write(data) -> bytes written to the child's stdin */
NATIVE(pr_write) {
    UNUSED;
    Proc* p = getProc(args[0]);
    if (!p) return false;
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[1], "write()", &data, &len)) return false;
    int done = 0;
#ifdef _WIN32
    if (!p->pipes[0]) { free(data); return vm_raise(vm.ioError, "stdin is not a pipe"); }
    while (done < len) {
        DWORD w = 0;
        if (!WriteFile(p->pipes[0], data + done, (DWORD)(len - done), &w, NULL)) break;
        done += (int)w;
    }
#else
    if (p->pipes[0] < 0) { free(data); return vm_raise(vm.ioError, "stdin is not a pipe"); }
    signal(SIGPIPE, SIG_IGN);
    while (done < len) {
        ssize_t w = write(p->pipes[0], data + done, (size_t)(len - done));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        done += (int)w;
    }
#endif
    free(data);
    if (done < len) return vm_raise(vm.ioError, "[Errno 32] Broken pipe (the process stopped reading)");
    RETURN(INT_VAL(done));
}

NATIVE(pr_close_stdin) {
    UNUSED;
    Proc* p = getProc(args[0]);
    if (!p) return false;
    procClosePipe(p, 0);
    RETURN(NIL_VAL);
}

NATIVE(pr_poll) {
    UNUSED;
    Proc* p = getProc(args[0]);
    if (!p) return false;
    procReap(p, false);
    RETURN(p->exited ? INT_VAL(p->code) : NIL_VAL);
}

/* wait(timeout=nil) -> exit code, or nil when the timeout ran out */
NATIVE(pr_wait) {
    Proc* p = getProc(args[0]);
    if (!p) return false;
    double timeout = argc > 1 && IS_NUMBER(args[1]) ? AS_NUMBER(args[1]) : -1;
    if (timeout < 0) {
        procReap(p, true);
        RETURN(INT_VAL(p->code));
    }
    double deadline = platform_clock() + timeout;
    for (;;) {
        procReap(p, false);
        if (p->exited) RETURN(INT_VAL(p->code));
        if (platform_clock() >= deadline) RETURN(NIL_VAL);
        platform_sleep(0.005);
    }
}

/* communicate(input, timeout, text) -> (stdout, stderr), or nil after the timeout: feeds
   stdin and drains both pipes together, so a chatty child cannot block on a full pipe */
NATIVE(pr_communicate) {
    Proc* p = getProc(args[0]);
    if (!p) return false;
    unsigned char* input = NULL;
    int inputLen = 0;
    if (argc > 1 && !IS_NIL(args[1]) && !toByteBuffer(args[1], "communicate()", &input, &inputLen)) return false;
    double timeout = argc > 2 && IS_NUMBER(args[2]) ? AS_NUMBER(args[2]) : -1;
    bool text = argc <= 3 || !isFalsey(args[3]);
    double deadline = timeout >= 0 ? platform_clock() + timeout : 0;
    int written = 0;
#ifdef _WIN32
    if (p->pipes[0]) {
        while (written < inputLen) {
            DWORD w = 0;
            if (!WriteFile(p->pipes[0], input + written, (DWORD)(inputLen - written), &w, NULL)) break;
            written += (int)w;
        }
        procClosePipe(p, 0);
    }
    for (;;) {
        bool any = false, open = false;
        for (int i = 1; i <= 2; i++) {
            if (!p->pipes[i] || p->eof[i]) continue;
            open = true;
            DWORD avail = 0;
            if (!PeekNamedPipe(p->pipes[i], NULL, 0, NULL, &avail, NULL)) {
                p->eof[i] = true;
                continue;
            }
            if (avail > 0) {
                procFill(p, i);
                any = true;
            }
        }
        if (!open) break;
        if (timeout >= 0 && platform_clock() > deadline) { free(input); RETURN(NIL_VAL); }
        if (!any) Sleep(1);
    }
#else
    if (p->pipes[0] >= 0 && inputLen == 0) procClosePipe(p, 0);
    if (p->pipes[0] >= 0) {
        signal(SIGPIPE, SIG_IGN);
        fcntl(p->pipes[0], F_SETFL, O_NONBLOCK);
    }
    for (;;) {
        struct pollfd fds[3];
        int idx[3], nf = 0;
        if (p->pipes[0] >= 0) { fds[nf].fd = p->pipes[0]; fds[nf].events = POLLOUT; idx[nf++] = 0; }
        for (int i = 1; i <= 2; i++)
            if (p->pipes[i] >= 0 && !p->eof[i]) { fds[nf].fd = p->pipes[i]; fds[nf].events = POLLIN; idx[nf++] = i; }
        if (nf == 0) break;
        int wait = -1;
        if (timeout >= 0) {
            double left = deadline - platform_clock();
            if (left <= 0) { free(input); RETURN(NIL_VAL); }
            wait = (int)(left * 1000) + 1;
        }
        int r = poll(fds, (nfds_t)nf, wait);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) continue;
        for (int k = 0; k < nf; k++) {
            if (!fds[k].revents) continue;
            int i = idx[k];
            if (i == 0) {
                ssize_t w = write(p->pipes[0], input + written, (size_t)(inputLen - written));
                if (w > 0) written += (int)w;
                if (w < 0 && errno != EAGAIN) written = inputLen;
                if (written >= inputLen) procClosePipe(p, 0);
            } else {
                procFill(p, i);
            }
        }
    }
#endif
    free(input);
    Value items[2];
    items[0] = procTake(p, 1, p->buf[1].length, text);
    vm_pushRoot(items[0]);
    items[1] = procTake(p, 2, p->buf[2].length, text);
    vm_pushRoot(items[1]);
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

/* kill(force=false): SIGTERM (SIGKILL when forced); TerminateProcess on Windows */
NATIVE(pr_kill) {
    Proc* p = getProc(args[0]);
    if (!p) return false;
    procReap(p, false);
    if (p->exited) RETURN(NIL_VAL);
#ifdef _WIN32
    (void)argc;
    TerminateProcess(p->process, 1);
#else
    kill(p->pid, argc > 1 && !isFalsey(args[1]) ? SIGKILL : SIGTERM);
#endif
    RETURN(NIL_VAL);
}

NATIVE(pr_pid) {
    UNUSED;
    Proc* p = getProc(args[0]);
    if (!p) return false;
    RETURN(INT_VAL((int64_t)p->pid));
}

static ObjModule* initSubprocessCore(void) {
    ObjModule* m = makeModule("_subprocess");
    vm_push(OBJ_VAL(m));
    defineNative(&m->globals, "run", sp_run, 1, 7);
    defineNative(&m->globals, "which", sp_which, 1, 1);
    defineNative(&m->globals, "spawn", sp_spawn, 7, 7);
    processClass = defineNativeClass(&m->globals, "Process", NULL);
    vm_addObjRoot((Obj**)&processClass);
    Table* pm = &processClass->methods;
    defineNative(pm, "read", pr_read, 2, 4);
    defineNative(pm, "readline", pr_readline, 2, 3);
    defineNative(pm, "write", pr_write, 2, 2);
    defineNative(pm, "close_stdin", pr_close_stdin, 1, 1);
    defineNative(pm, "poll", pr_poll, 1, 1);
    defineNative(pm, "wait", pr_wait, 1, 2);
    defineNative(pm, "communicate", pr_communicate, 1, 4);
    defineNative(pm, "kill", pr_kill, 1, 2);
    defineNative(pm, "pid", pr_pid, 1, 1);
    vm_pop();
    return m;
}

/* ------------------------------------------------------------------ */
/* sys                                                                 */
/* ------------------------------------------------------------------ */

NATIVE(sys_exit) {
    fflush(stdout);
    if (argc > 0 && IS_INT(args[0])) platform_exit((int)AS_INT(args[0]));
    if (argc > 0 && !IS_NIL(args[0])) {
        ObjString* s = vm_toString(args[0]);
        if (s) fprintf(stderr, "%s\n", s->chars);
        platform_exit(1);
    }
    platform_exit(0);
    RETURN(NIL_VAL);
}

NATIVE(sys_getrecursionlimit) { UNUSED; RETURN(INT_VAL(2048)); }

static ObjModule* initSys(void) {
    ObjModule* m = makeModule("sys");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
#ifdef _WIN32
    const char* platform = "win32";
#elif defined(ESP_PLATFORM)
    const char* platform = "esp32";
#elif defined(__APPLE__)
    const char* platform = "darwin";
#elif defined(__ANDROID__)
    const char* platform = "android";
#else
    const char* platform = "linux";
#endif
    defineValue(g, "platform", OBJ_VAL(cstr(platform)));
    defineValue(g, "argv", OBJ_VAL(vm.argv));
    defineValue(g, "version", OBJ_VAL(cstr("CopperLang " COPPER_VERSION)));
    defineValue(g, "maxsize", INT_VAL(INT64_MAX));
    defineValue(g, "byteorder", OBJ_VAL(cstr("little")));
    char* exe = platform_exePath();
    defineValue(g, "executable", exe ? OBJ_VAL(cstr(exe)) : NIL_VAL);
    free(exe);
    ObjList* path = newList();
    defineValue(g, "path", OBJ_VAL(path));
    if (vm.mainDir) listAppend(path, OBJ_VAL(cstr(vm.mainDir)));
    listAppend(path, OBJ_VAL(cstr(".")));
    char* user = modpath_userPackages();
    if (user) {
        listAppend(path, OBJ_VAL(cstr(user)));
        free(user);
    }
    defineValue(g, "modules", OBJ_VAL(newDict()));
    defineValue(g, "stdin", fileio_wrap(stdin, "<stdin>", "r"));
    defineValue(g, "stdout", fileio_wrap(stdout, "<stdout>", "w"));
    defineValue(g, "stderr", fileio_wrap(stderr, "<stderr>", "w"));
    defineNative(g, "exit", sys_exit, 0, 1);
    defineNative(g, "getrecursionlimit", sys_getrecursionlimit, 0, 0);
    vm_pop();
    return m;
}

/* ------------------------------------------------------------------ */
/* os additions and os.path                                            */
/* ------------------------------------------------------------------ */

NATIVE(o_getcwd) {
    UNUSED;
    char buf[4096];
#ifdef _WIN32
    if (!_getcwd(buf, sizeof buf)) return raiseOs("getcwd", NULL);
#else
    if (!getcwd(buf, sizeof buf)) return raiseOs("getcwd", NULL);
#endif
    RETURN(OBJ_VAL(cstr(buf)));
}

NATIVE(o_chdir) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "chdir", 1, &p)) return false;
#ifdef _WIN32
    if (_chdir(p->chars) != 0) return raiseOs("chdir", p->chars);
#else
    if (chdir(p->chars) != 0) return raiseOs("chdir", p->chars);
#endif
    RETURN(NIL_VAL);
}

NATIVE(o_rmdir) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "rmdir", 1, &p)) return false;
#ifdef _WIN32
    if (_rmdir(p->chars) != 0) return raiseOs("rmdir", p->chars);
#else
    if (rmdir(p->chars) != 0) return raiseOs("rmdir", p->chars);
#endif
    RETURN(NIL_VAL);
}

NATIVE(o_rename) {
    UNUSED;
    ObjString *a, *b;
    if (!argString(args[0], "rename", 1, &a) || !argString(args[1], "rename", 2, &b)) return false;
#ifdef _WIN32
    if (!MoveFileExA(a->chars, b->chars, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        errno = EACCES;
        return raiseOs("rename", a->chars);
    }
#else
    if (rename(a->chars, b->chars) != 0) return raiseOs("rename", a->chars);
#endif
    RETURN(NIL_VAL);
}

NATIVE(o_makedirs) {
    ObjString* p;
    if (!argString(args[0], "makedirs", 1, &p)) return false;
    bool existOk = argc > 1 && !isFalsey(args[1]);
    Value v;
    if (getKwarg("exist_ok", &v)) existOk = !isFalsey(v);
    if (platform_isDir(p->chars)) {
        if (existOk) RETURN(NIL_VAL);
        errno = EEXIST;
        return raiseOs("makedirs", p->chars);
    }
    char* path = dupStr(p->chars, p->length);
    for (char* c = path + 1; *c; c++) {
        if (*c != '/' && *c != '\\') continue;
        char saved = *c;
        *c = '\0';
        if (!platform_isDir(path)) platform_mkdir(path);
        *c = saved;
    }
    bool ok = platform_isDir(path) || platform_mkdir(path);
    free(path);
    if (!ok) return raiseOs("makedirs", p->chars);
    RETURN(NIL_VAL);
}

NATIVE(o_stat) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "stat", 1, &p)) return false;
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(p->chars, &st) != 0) return raiseOs("stat", p->chars);
    bool isDir = (st.st_mode & _S_IFDIR) != 0;
#else
    struct stat st;
    if (stat(p->chars, &st) != 0) return raiseOs("stat", p->chars);
    bool isDir = S_ISDIR(st.st_mode);
#endif
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    tableSetStr(&d->table, cstr("st_size"), INT_VAL((int64_t)st.st_size));
    tableSetStr(&d->table, cstr("st_mtime"), FLOAT_VAL((double)st.st_mtime));
    tableSetStr(&d->table, cstr("st_atime"), FLOAT_VAL((double)st.st_atime));
    tableSetStr(&d->table, cstr("st_ctime"), FLOAT_VAL((double)st.st_ctime));
    tableSetStr(&d->table, cstr("st_mode"), INT_VAL((int64_t)st.st_mode));
    tableSetStr(&d->table, cstr("st_ino"), INT_VAL((int64_t)st.st_ino));
    tableSetStr(&d->table, cstr("st_dev"), INT_VAL((int64_t)st.st_dev));
    tableSetStr(&d->table, cstr("st_nlink"), INT_VAL((int64_t)st.st_nlink));
    tableSetStr(&d->table, cstr("st_uid"), INT_VAL((int64_t)st.st_uid));
    tableSetStr(&d->table, cstr("st_gid"), INT_VAL((int64_t)st.st_gid));
    tableSetStr(&d->table, cstr("is_dir"), BOOL_VAL(isDir));
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

NATIVE(o_getpid) {
    UNUSED;
#ifdef _WIN32
    RETURN(INT_VAL((int64_t)_getpid()));
#else
    RETURN(INT_VAL((int64_t)getpid()));
#endif
}

/* os.urandom(n): n random byte ints from the operating system (no bytes type: a list) */
NATIVE(o_urandom) {
    UNUSED;
    if (!IS_INT(args[0])) return vm_raise(vm.typeError, "urandom() argument must be int, not %s", valueTypeName(args[0]));
    int64_t n = AS_INT(args[0]);
    if (n < 0) return vm_raise(vm.valueError, "negative argument not allowed");
    if (n > (1 << 24)) return vm_raise(vm.valueError, "urandom() size too large");
    unsigned char* buf = (unsigned char*)malloc(n > 0 ? (size_t)n : 1);
    if (!platform_random(buf, (size_t)n)) {
        free(buf);
        return vm_raise(vm.ioError, "cannot read random bytes from the operating system");
    }
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int64_t i = 0; i < n; i++) listAppend(l, INT_VAL(buf[i]));
    vm_popRoot();
    free(buf);
    RETURN(OBJ_VAL(l));
}

NATIVE(o_cpu_count) {
    UNUSED;
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    RETURN(INT_VAL((int64_t)si.dwNumberOfProcessors));
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    RETURN(INT_VAL(n > 0 ? (int64_t)n : 1));
#endif
}

NATIVE(o_putenv) {
    UNUSED;
    ObjString *k, *v;
    if (!argString(args[0], "putenv", 1, &k) || !argString(args[1], "putenv", 2, &v)) return false;
#ifdef _WIN32
    _putenv_s(k->chars, v->chars);
#else
    setenv(k->chars, v->chars, 1);
#endif
    RETURN(NIL_VAL);
}

NATIVE(o_unsetenv) {
    UNUSED;
    ObjString* k;
    if (!argString(args[0], "unsetenv", 1, &k)) return false;
#ifdef _WIN32
    _putenv_s(k->chars, "");
#else
    unsetenv(k->chars);
#endif
    RETURN(NIL_VAL);
}

/* a snapshot of the environment */
NATIVE(o_environ) {
    UNUSED;
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
#ifdef _WIN32
    char** env = _environ;
#else
    char** env = environ;
#endif
    for (int i = 0; env && env[i]; i++) {
        const char* eq = strchr(env[i], '=');
        if (!eq || eq == env[i]) continue;
        ObjString* k = copyString(env[i], (int)(eq - env[i]));
        vm_pushRoot(OBJ_VAL(k));
        ObjString* v = cstr(eq + 1);
        vm_pushRoot(OBJ_VAL(v));
        tableSet(&d->table, OBJ_VAL(k), OBJ_VAL(v));
        vm_popRoot();
        vm_popRoot();
    }
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

/* ---- os.path ---- */

static bool isSep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

NATIVE(op_exists) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "exists", 1, &p)) return false;
    RETURN(BOOL_VAL(platform_fileExists(p->chars)));
}

NATIVE(op_isdir) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "isdir", 1, &p)) return false;
    RETURN(BOOL_VAL(platform_isDir(p->chars)));
}

/* os.path.islink: a symbolic link (or, on Windows, any reparse point such as a junction) */
NATIVE(op_islink) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "islink", 1, &p)) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(p->chars);
    RETURN(BOOL_VAL(a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)));
#else
    struct stat st;
    RETURN(BOOL_VAL(lstat(p->chars, &st) == 0 && S_ISLNK(st.st_mode)));
#endif
}

/* os.chmod(path, mode); on Windows only the write permission bit counts */
NATIVE(o_chmod) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "chmod", 1, &p)) return false;
    if (!IS_INT(args[1])) return vm_raise(vm.typeError, "chmod() mode must be an int");
#ifdef _WIN32
    int mode = (AS_INT(args[1]) & 0200) ? (_S_IREAD | _S_IWRITE) : _S_IREAD;
    if (_chmod(p->chars, mode) != 0) return raiseOs("chmod", p->chars);
#else
    if (chmod(p->chars, (mode_t)AS_INT(args[1])) != 0) return raiseOs("chmod", p->chars);
#endif
    RETURN(NIL_VAL);
}

NATIVE(op_isfile) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "isfile", 1, &p)) return false;
    RETURN(BOOL_VAL(platform_fileExists(p->chars) && !platform_isDir(p->chars)));
}

NATIVE(op_basename) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "basename", 1, &p)) return false;
    int i = p->length;
    while (i > 0 && !isSep(p->chars[i - 1])) i--;
    RETURN(OBJ_VAL(copyString(p->chars + i, p->length - i)));
}

NATIVE(op_dirname) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "dirname", 1, &p)) return false;
    int i = p->length;
    while (i > 0 && !isSep(p->chars[i - 1])) i--;
    int end = i;
    while (end > 1 && isSep(p->chars[end - 1])) end--;   /* keep a lone root "/" */
    RETURN(OBJ_VAL(copyString(p->chars, i == 0 ? 0 : end)));
}

NATIVE(op_split) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "split", 1, &p)) return false;
    Value head, tail;
    if (!op_dirname(argc, args, &head)) return false;
    vm_pushRoot(head);
    if (!op_basename(argc, args, &tail)) { vm_popRoot(); return false; }
    vm_pushRoot(tail);
    Value items[2] = {head, tail};
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(op_splitext) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "splitext", 1, &p)) return false;
    int base = p->length;
    while (base > 0 && !isSep(p->chars[base - 1])) base--;
    int dot = -1;
    for (int i = p->length - 1; i > base; i--)
        if (p->chars[i] == '.') { dot = i; break; }
    /* a leading dot (".bashrc") is not an extension */
    bool allDots = true;
    for (int i = base; i < dot && dot >= 0; i++)
        if (p->chars[i] != '.') allDots = false;
    if (dot < 0 || allDots) dot = p->length;
    ObjString* root = copyString(p->chars, dot);
    vm_pushRoot(OBJ_VAL(root));
    ObjString* ext = copyString(p->chars + dot, p->length - dot);
    vm_pushRoot(OBJ_VAL(ext));
    Value items[2] = {OBJ_VAL(root), OBJ_VAL(ext)};
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(op_abspath) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "abspath", 1, &p)) return false;
    char buf[4096];
#ifdef _WIN32
    if (!_fullpath(buf, p->chars, sizeof buf)) RETURN(args[0]);
    RETURN(OBJ_VAL(cstr(buf)));
#else
    if (p->length > 0 && p->chars[0] == '/') {
        snprintf(buf, sizeof buf, "%s", p->chars);
    } else {
        char cwd[2048];
        if (!getcwd(cwd, sizeof cwd)) RETURN(args[0]);
        snprintf(buf, sizeof buf, "%s/%s", cwd, p->chars);
    }
    /* normalise . and .. without touching the file system */
    char* parts[512];
    int n = 0;
    for (char* tok = strtok(buf, "/"); tok && n < 512; tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0 || *tok == '\0') continue;
        if (strcmp(tok, "..") == 0) { if (n > 0) n--; continue; }
        parts[n++] = tok;
    }
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n; i++) {
        sb_putc(&sb, '/');
        sb_puts(&sb, parts[i]);
    }
    if (n == 0) sb_putc(&sb, '/');
    ObjString* r = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
#endif
}

NATIVE(op_getsize) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "getsize", 1, &p)) return false;
    struct stat st;
    if (stat(p->chars, &st) != 0) return raiseOs("getsize", p->chars);
    RETURN(INT_VAL((int64_t)st.st_size));
}

NATIVE(op_getmtime) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "getmtime", 1, &p)) return false;
    struct stat st;
    if (stat(p->chars, &st) != 0) return raiseOs("getmtime", p->chars);
    RETURN(FLOAT_VAL((double)st.st_mtime));
}

NATIVE(op_expanduser) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "expanduser", 1, &p)) return false;
    if (p->length == 0 || p->chars[0] != '~' || (p->length > 1 && !isSep(p->chars[1]))) RETURN(args[0]);
#ifdef _WIN32
    const char* home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    if (!home) RETURN(args[0]);
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, home);
    sb_append(&sb, p->chars + 1, p->length - 1);
    ObjString* r = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

NATIVE(op_isabs) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "isabs", 1, &p)) return false;
#ifdef _WIN32
    bool abs = (p->length > 0 && isSep(p->chars[0])) || (p->length > 2 && p->chars[1] == ':' && isSep(p->chars[2]));
#else
    bool abs = p->length > 0 && p->chars[0] == '/';
#endif
    RETURN(BOOL_VAL(abs));
}

/* called by the os module's init */
void systemExtendOs(ObjModule* m) {
    Table* g = &m->globals;
    defineNative(g, "getcwd", o_getcwd, 0, 0);
    defineNative(g, "chdir", o_chdir, 1, 1);
    defineNative(g, "rmdir", o_rmdir, 1, 1);
    defineNative(g, "rename", o_rename, 2, 2);
    defineNative(g, "replace", o_rename, 2, 2);
    defineNative(g, "makedirs", o_makedirs, 1, 2);
    defineNative(g, "_stat", o_stat, 1, 1);
    defineNative(g, "getpid", o_getpid, 0, 0);
    defineNative(g, "cpu_count", o_cpu_count, 0, 0);
    defineNative(g, "urandom", o_urandom, 1, 1);
    defineNative(g, "chmod", o_chmod, 2, 2);
    defineNative(g, "putenv", o_putenv, 2, 2);
    defineNative(g, "unsetenv", o_unsetenv, 1, 1);
    defineNative(g, "_environ", o_environ, 0, 0);
    defineValue(g, "linesep", OBJ_VAL(cstr(PATH_SEP == '/' ? "\n" : "\r\n")));
    defineValue(g, "pathsep", OBJ_VAL(cstr(PATH_SEP == '/' ? ":" : ";")));
    defineValue(g, "curdir", OBJ_VAL(cstr(".")));
    defineValue(g, "pardir", OBJ_VAL(cstr("..")));

    ObjModule* path = makeModule("os.path");
    defineValue(g, "path", OBJ_VAL(path));
    Table* p = &path->globals;
    Value join;
    if (tableGetStr(g, cstr("join"), &join)) defineValue(p, "join", join);
    defineNative(p, "exists", op_exists, 1, 1);
    defineNative(p, "isdir", op_isdir, 1, 1);
    defineNative(p, "isfile", op_isfile, 1, 1);
    defineNative(p, "islink", op_islink, 1, 1);
    defineNative(p, "basename", op_basename, 1, 1);
    defineNative(p, "dirname", op_dirname, 1, 1);
    defineNative(p, "split", op_split, 1, 1);
    defineNative(p, "splitext", op_splitext, 1, 1);
    defineNative(p, "abspath", op_abspath, 1, 1);
    defineNative(p, "getsize", op_getsize, 1, 1);
    defineNative(p, "getmtime", op_getmtime, 1, 1);
    defineNative(p, "expanduser", op_expanduser, 1, 1);
    defineNative(p, "isabs", op_isabs, 1, 1);
    defineValue(p, "sep", OBJ_VAL(copyString(PATH_SEP == '/' ? "/" : "\\", 1)));
}

void registerSystem(void) {
#ifndef COPPER_EMBEDDED   /* no processes on a board */
    registerNativeModule("_subprocess", initSubprocessCore);
#endif
    registerNativeModule("sys", initSys);
}
