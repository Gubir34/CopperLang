/* open() and file objects */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "builtins.h"
#include "memory.h"
#include "object.h"
#include "util.h"
#include "vm.h"

typedef struct {
    FILE* fp;
    bool readable, writable;
    bool borrowed;   /* stdin, stdout, stderr: never closed */
} FileData;

static ObjClass* fileClass;
static ObjClass* fileNotFoundError;
static ObjClass* permissionError;
static ObjClass* fileExistsError;

static void fileFree(void* p) {
    FileData* d = (FileData*)p;
    if (d->fp && !d->borrowed) fclose(d->fp);
    free(d);
}

/* a file object for one of the standard streams (sys.stdin, sys.stdout, sys.stderr) */
Value fileio_wrap(FILE* fp, const char* name, const char* mode) {
    FileData* d = (FileData*)malloc(sizeof(FileData));
    d->fp = fp;
    d->readable = mode[0] == 'r';
    d->writable = mode[0] != 'r';
    d->borrowed = true;
    ObjInstance* f = newInstance(fileClass);
    f->foreign = d;
    f->foreignFree = fileFree;
    vm_pushRoot(OBJ_VAL(f));
    defineValue(&f->fields, "name", OBJ_VAL(cstr(name)));
    defineValue(&f->fields, "mode", OBJ_VAL(cstr(mode)));
    vm_popRoot();
    return OBJ_VAL(f);
}

/* the open file behind self, or false (with an exception) if it is not one or is closed */
static bool getFile(Value self, FileData** out) {
    if (!IS_INSTANCE(self) || AS_INSTANCE(self)->klass != fileClass || !AS_INSTANCE(self)->foreign)
        return vm_raise(vm.typeError, "expected a file object");
    FileData* d = (FileData*)AS_INSTANCE(self)->foreign;
    if (!d->fp) return vm_raise(vm.valueError, "I/O operation on closed file");
    *out = d;
    return true;
}

static bool raiseErrno(int err, const char* path) {
    ObjClass* cls = vm.ioError;
    if (err == ENOENT) cls = fileNotFoundError;
    else if (err == EACCES || err == EPERM) cls = permissionError;
    else if (err == EEXIST) cls = fileExistsError;
    return vm_raise(cls, "[Errno %d] %s: '%s'", err, strerror(err), path);
}

/* open(path, mode="r", encoding=nil): text is UTF-8; "b" only turns off newline translation */
NATIVE(n_open) {
    ObjString* path;
    if (!argString(args[0], "open", 1, &path)) return false;
    const char* mode = "r";
    Value mv;
    if (argc > 1) mv = args[1];
    if ((argc > 1 || getKwarg("mode", &mv)) && !IS_NIL(mv)) {
        if (!IS_STRING(mv)) return vm_raise(vm.typeError, "open() mode must be a string");
        mode = AS_CSTRING(mv);
    }
    char base = 0;
    bool plus = false, binary = false;
    for (const char* m = mode; *m; m++) {
        switch (*m) {
            case 'r': case 'w': case 'a': case 'x':
                if (base) return vm_raise(vm.valueError, "invalid mode: '%s'", mode);
                base = *m;
                break;
            case '+': plus = true; break;
            case 'b': binary = true; break;
            case 't': break;
            default: return vm_raise(vm.valueError, "invalid mode: '%s'", mode);
        }
    }
    if (!base) return vm_raise(vm.valueError, "invalid mode: '%s'", mode);
    char cmode[8];
    int n = 0;
    cmode[n++] = base == 'x' ? 'w' : base;
    if (binary) cmode[n++] = 'b';
    if (plus) cmode[n++] = '+';
    if (base == 'x') cmode[n++] = 'x';
    cmode[n] = '\0';
    errno = 0;
    FILE* fp = fopen(path->chars, cmode);
    if (!fp) return raiseErrno(errno ? errno : ENOENT, path->chars);
    FileData* d = (FileData*)malloc(sizeof(FileData));
    d->fp = fp;
    d->readable = base == 'r' || plus;
    d->writable = base != 'r' || plus;
    d->borrowed = false;
    ObjInstance* f = newInstance(fileClass);
    f->foreign = d;
    f->foreignFree = fileFree;
    vm_pushRoot(OBJ_VAL(f));
    tableSetStr(&f->fields, cstr("name"), OBJ_VAL(path));
    defineValue(&f->fields, "mode", OBJ_VAL(cstr(mode)));
    vm_popRoot();
    RETURN(OBJ_VAL(f));
}

static bool needRead(FileData* d) {
    return d->readable ? true : vm_raise(vm.ioError, "file not open for reading");
}

/* read(size=-1): size counts characters (UTF-8 code points) */
NATIVE(f_read) {
    FileData* d;
    if (!getFile(args[0], &d) || !needRead(d)) return false;
    int64_t size = -1;
    if (argc > 1 && !IS_NIL(args[1]) && !argInt(args[1], "read", 1, &size)) return false;
    StrBuf sb;
    sb_init(&sb);
    int64_t chars = 0;
    int c;
    while ((c = fgetc(d->fp)) != EOF) {
        if ((c & 0xC0) != 0x80) {   /* a character starts here */
            if (size >= 0 && chars == size) {
                ungetc(c, d->fp);
                break;
            }
            chars++;
        }
        sb_putc(&sb, (char)c);
    }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(s));
}

/* one line including its '\n'; "" at the end of the file */
static ObjString* readLine(FILE* fp) {
    StrBuf sb;
    sb_init(&sb);
    int c;
    while ((c = fgetc(fp)) != EOF) {
        sb_putc(&sb, (char)c);
        if (c == '\n') break;
    }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    return s;
}

NATIVE(f_readline) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d) || !needRead(d)) return false;
    RETURN(OBJ_VAL(readLine(d->fp)));
}

NATIVE(f_readlines) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d) || !needRead(d)) return false;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (;;) {
        ObjString* line = readLine(d->fp);
        if (line->length == 0) break;
        listAppend(l, OBJ_VAL(line));
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

static bool writeString(FileData* d, Value v, int64_t* written) {
    if (!d->writable) return vm_raise(vm.ioError, "file not open for writing");
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "write() argument must be str, not %s", valueTypeName(v));
    ObjString* s = AS_STRING(v);
    if (fwrite(s->chars, 1, (size_t)s->length, d->fp) != (size_t)s->length)
        return vm_raise(vm.ioError, "write failed: %s", strerror(errno));
    *written += s->cpLength;
    return true;
}

NATIVE(f_write) {
    UNUSED;
    FileData* d;
    int64_t n = 0;
    if (!getFile(args[0], &d) || !writeString(d, args[1], &n)) return false;
    RETURN(INT_VAL(n));
}

NATIVE(f_writelines) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d)) return false;
    ObjList* l;
    if (!vm_iterToList(args[1], &l)) return false;
    vm_pushRoot(OBJ_VAL(l));
    int64_t n = 0;
    for (int i = 0; i < l->items.count; i++) {
        if (!writeString(d, l->items.values[i], &n)) { vm_popRoot(); return false; }
    }
    vm_popRoot();
    RETURN(NIL_VAL);
}

NATIVE(f_close) {
    UNUSED;
    if (IS_INSTANCE(args[0]) && AS_INSTANCE(args[0])->klass == fileClass && AS_INSTANCE(args[0])->foreign) {
        FileData* d = (FileData*)AS_INSTANCE(args[0])->foreign;
        if (d->fp && !d->borrowed) fclose(d->fp);
        if (!d->borrowed) d->fp = NULL;
    }
    RETURN(NIL_VAL);
}

NATIVE(f_flush) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d)) return false;
    fflush(d->fp);
    RETURN(NIL_VAL);
}

NATIVE(f_seek) {
    FileData* d;
    int64_t off, whence = 0;
    if (!getFile(args[0], &d) || !argInt(args[1], "seek", 1, &off)) return false;
    if (argc > 2 && !argInt(args[2], "seek", 2, &whence)) return false;
    if (whence < 0 || whence > 2) return vm_raise(vm.valueError, "invalid whence (%lld)", (long long)whence);
    if (fseek(d->fp, (long)off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END) != 0)
        return vm_raise(vm.ioError, "seek failed: %s", strerror(errno));
    RETURN(INT_VAL((int64_t)ftell(d->fp)));
}

NATIVE(f_tell) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d)) return false;
    RETURN(INT_VAL((int64_t)ftell(d->fp)));
}

NATIVE(f_closed) {
    UNUSED;
    bool closed = true;
    if (IS_INSTANCE(args[0]) && AS_INSTANCE(args[0])->foreign)
        closed = ((FileData*)AS_INSTANCE(args[0])->foreign)->fp == NULL;
    RETURN(BOOL_VAL(closed));
}

NATIVE(f_enter) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d)) return false;
    RETURN(args[0]);
}

NATIVE(f_exit) {
    Value ignored;
    if (!f_close(argc, args, &ignored)) return false;
    RETURN(BOOL_VAL(false));
}

NATIVE(f_iter) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d)) return false;
    RETURN(args[0]);
}

NATIVE(f_next) {
    UNUSED;
    FileData* d;
    if (!getFile(args[0], &d) || !needRead(d)) return false;
    ObjString* line = readLine(d->fp);
    if (line->length == 0) return vm_raise(vm.stopIteration, "");
    RETURN(OBJ_VAL(line));
}

void initFileIO(void) {
    Table* b = &vm.builtins;
    defineValue(b, "OSError", OBJ_VAL(vm.ioError));
    /* the OSError family the socket module raises, as in Python */
    ObjClass* connectionError = defineNativeClass(b, "ConnectionError", vm.ioError);
    defineNativeClass(b, "ConnectionRefusedError", connectionError);
    defineNativeClass(b, "ConnectionResetError", connectionError);
    defineNativeClass(b, "ConnectionAbortedError", connectionError);
    defineNativeClass(b, "BrokenPipeError", connectionError);
    defineNativeClass(b, "TimeoutError", vm.ioError);
    fileNotFoundError = defineNativeClass(b, "FileNotFoundError", vm.ioError);
    permissionError = defineNativeClass(b, "PermissionError", vm.ioError);
    fileExistsError = defineNativeClass(b, "FileExistsError", vm.ioError);
    fileClass = defineNativeClass(b, "File", NULL);
    vm_addObjRoot((Obj**)&fileNotFoundError);
    vm_addObjRoot((Obj**)&permissionError);
    vm_addObjRoot((Obj**)&fileExistsError);
    vm_addObjRoot((Obj**)&fileClass);
    Table* m = &fileClass->methods;
    defineNative(m, "read", f_read, 1, 2);
    defineNative(m, "readline", f_readline, 1, 1);
    defineNative(m, "readlines", f_readlines, 1, 1);
    defineNative(m, "write", f_write, 2, 2);
    defineNative(m, "writelines", f_writelines, 2, 2);
    defineNative(m, "close", f_close, 1, 1);
    defineNative(m, "flush", f_flush, 1, 1);
    defineNative(m, "seek", f_seek, 2, 3);
    defineNative(m, "tell", f_tell, 1, 1);
    defineNative(m, "__enter__", f_enter, 1, 1);
    defineNative(m, "__exit__", f_exit, 1, 4);
    defineNative(m, "__iter__", f_iter, 1, 1);
    defineNative(m, "__next__", f_next, 1, 1);
    defineProperty(fileClass, "closed", f_closed, NULL);
    defineNative(b, "open", n_open, 1, 3);
}
