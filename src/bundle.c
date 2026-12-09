#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bundle.h"
#include "compiler.h"
#include "memory.h"
#include "modules/modules.h"
#include "modpath.h"
#include "native.h"
#include "platform.h"
#include "util.h"
#include "vm.h"

#define BUNDLE_MAGIC "CPPRBNDL"
#define BUNDLE_VERSION 4   /* 2: modules followed by named binary blobs (e.g. the gui plugin)
                              3: keyword-only parameters, **kwargs, generators
                              4: docstrings and annotations */

/* ------------------------------------------------------------------ */
/* Serialization                                                       */
/* ------------------------------------------------------------------ */

enum { K_NIL, K_TRUE, K_FALSE, K_INT, K_FLOAT, K_STRING, K_FUNCTION, K_STRLIST };

static void putU8(StrBuf* sb, uint8_t v) { sb_append(sb, (const char*)&v, 1); }
static void putI32(StrBuf* sb, int32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    sb_append(sb, (const char*)b, 4);
}
static void putI64(StrBuf* sb, int64_t v) {
    uint64_t u = (uint64_t)v;
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(u >> (8 * i));
    sb_append(sb, (const char*)b, 8);
}
static void putStr(StrBuf* sb, ObjString* s) {
    if (s == NULL) { putI32(sb, -1); return; }
    putI32(sb, s->length);
    sb_append(sb, s->chars, s->length);
}

void serializeFunction(void* sbv, ObjFunction* f) {
    StrBuf* sb = (StrBuf*)sbv;
    putStr(sb, f->name);
    putI32(sb, f->arity);
    putI32(sb, f->numDefaults);
    putU8(sb, (uint8_t)((f->hasRest ? 1 : 0) | (f->isMethod ? 2 : 0) | (f->hasKwargs ? 4 : 0) |
                        (f->isGenerator ? 8 : 0)));
    putI32(sb, f->kwOnlyCount);
    putI64(sb, (int64_t)f->kwDefaults);
    putI32(sb, f->upvalueCount);
    int np = paramSlots(f);
    putI32(sb, np);
    for (int i = 0; i < np; i++) putStr(sb, f->paramNames[i]);
    putStr(sb, f->doc);
    /* annotations: string keys and values (users may have stored anything else: skip it) */
    int na = 0;
    Table* at = f->annotations ? &f->annotations->table : NULL;
    for (int i = 0; at && i < at->entryCount; i++)
        if (at->entries[i].live && IS_STRING(at->entries[i].key) && IS_STRING(at->entries[i].value)) na++;
    putI32(sb, na);
    for (int i = 0; at && i < at->entryCount; i++) {
        Entry* e = &at->entries[i];
        if (!e->live || !IS_STRING(e->key) || !IS_STRING(e->value)) continue;
        putStr(sb, AS_STRING(e->key));
        putStr(sb, AS_STRING(e->value));
    }
    putI32(sb, f->chunk.count);
    sb_append(sb, (const char*)f->chunk.code, f->chunk.count);
    /* lines, run-length encoded */
    int runs = 0;
    for (int i = 0; i < f->chunk.count; i++)
        if (i == 0 || f->chunk.lines[i] != f->chunk.lines[i - 1]) runs++;
    putI32(sb, runs);
    for (int i = 0; i < f->chunk.count;) {
        int j = i;
        while (j < f->chunk.count && f->chunk.lines[j] == f->chunk.lines[i]) j++;
        putI32(sb, j - i);
        putI32(sb, f->chunk.lines[i]);
        i = j;
    }
    putI32(sb, f->chunk.constants.count);
    for (int i = 0; i < f->chunk.constants.count; i++) {
        Value v = f->chunk.constants.values[i];
        if (IS_NIL(v)) putU8(sb, K_NIL);
        else if (IS_BOOL(v)) putU8(sb, AS_BOOL(v) ? K_TRUE : K_FALSE);
        else if (IS_INT(v)) { putU8(sb, K_INT); putI64(sb, AS_INT(v)); }
        else if (IS_FLOAT(v)) {
            putU8(sb, K_FLOAT);
            int64_t bits;
            double d = AS_FLOAT(v);
            memcpy(&bits, &d, 8);
            putI64(sb, bits);
        } else if (IS_STRING(v)) { putU8(sb, K_STRING); putStr(sb, AS_STRING(v)); }
        else if (IS_FUNCTION(v)) { putU8(sb, K_FUNCTION); serializeFunction(sb, AS_FUNCTION(v)); }
        else if (IS_LIST(v)) {
            putU8(sb, K_STRLIST);
            ObjList* l = AS_LIST(v);
            putI32(sb, l->items.count);
            for (int k = 0; k < l->items.count; k++) putStr(sb, AS_STRING(l->items.values[k]));
        } else {
            putU8(sb, K_NIL);
        }
    }
}

typedef struct {
    const char* d;
    size_t len;
    size_t pos;
    bool bad;
} Reader;

static uint8_t getU8(Reader* r) {
    if (r->pos + 1 > r->len) { r->bad = true; return 0; }
    return (uint8_t)r->d[r->pos++];
}
static int32_t getI32(Reader* r) {
    if (r->pos + 4 > r->len) { r->bad = true; return 0; }
    const uint8_t* b = (const uint8_t*)r->d + r->pos;
    r->pos += 4;
    return (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24));
}
static int64_t getI64(Reader* r) {
    if (r->pos + 8 > r->len) { r->bad = true; return 0; }
    const uint8_t* b = (const uint8_t*)r->d + r->pos;
    r->pos += 8;
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u |= (uint64_t)b[i] << (8 * i);
    return (int64_t)u;
}
static ObjString* getStr(Reader* r) {
    int32_t n = getI32(r);
    if (n < 0 || r->bad) return NULL;
    if (r->pos + (size_t)n > r->len) { r->bad = true; return NULL; }
    ObjString* s = copyString(r->d + r->pos, n);
    r->pos += n;
    return s;
}

static void addConst(ObjFunction* f, Value v) {
    vm_push(v);
    writeValueArray(&f->chunk.constants, v);
    vm_pop();
}

static ObjFunction* readFunction(Reader* r, ObjModule* module) {
    ObjFunction* f = newFunction(module);
    vm_push(OBJ_VAL(f));
    f->name = getStr(r);
    f->arity = getI32(r);
    f->numDefaults = getI32(r);
    uint8_t flags = getU8(r);
    f->hasRest = (flags & 1) != 0;
    f->isMethod = (flags & 2) != 0;
    f->hasKwargs = (flags & 4) != 0;
    f->isGenerator = (flags & 8) != 0;
    f->kwOnlyCount = getI32(r);
    f->kwDefaults = (uint64_t)getI64(r);
    f->simpleParams = !f->hasRest && !f->hasKwargs && f->kwOnlyCount == 0;
    f->upvalueCount = getI32(r);
    int np = getI32(r);
    if (r->bad || f->arity < 0 || f->arity > MAX_ARGS || f->kwOnlyCount < 0 || f->kwOnlyCount > 64 ||
        np != paramSlots(f)) {
        f->kwOnlyCount = 0;   /* keep paramSlots() in line with what gets freed */
        f->arity = 0;
        f->hasRest = f->hasKwargs = false;
        vm_pop();
        r->bad = true;
        return NULL;
    }
    f->paramNames = ALLOCATE(ObjString*, np > 0 ? np : 1);
    for (int i = 0; i < np; i++) f->paramNames[i] = NULL;
    for (int i = 0; i < np; i++) f->paramNames[i] = getStr(r);
    f->doc = getStr(r);
    int na = getI32(r);
    if (r->bad || na < 0 || na > 4096) { vm_pop(); r->bad = true; return NULL; }
    if (na > 0) f->annotations = newDict();
    for (int i = 0; i < na && !r->bad; i++) {
        ObjString* key = getStr(r);
        if (key == NULL) { r->bad = true; break; }
        vm_push(OBJ_VAL(key));
        ObjString* value = getStr(r);
        if (value != NULL) {
            vm_push(OBJ_VAL(value));
            tableSet(&f->annotations->table, OBJ_VAL(key), OBJ_VAL(value));
            vm_pop();
        }
        vm_pop();
    }
    int codeLen = getI32(r);
    if (r->bad || codeLen < 0 || r->pos + (size_t)codeLen > r->len) { vm_pop(); r->bad = true; return NULL; }
    const uint8_t* code = (const uint8_t*)r->d + r->pos;
    r->pos += codeLen;
    int runs = getI32(r);
    int written = 0;
    for (int k = 0; k < runs && !r->bad; k++) {
        int count = getI32(r);
        int line = getI32(r);
        for (int i = 0; i < count && written < codeLen; i++, written++) writeChunk(&f->chunk, code[written], line);
    }
    while (written < codeLen) writeChunk(&f->chunk, code[written++], 0);
    int nconst = getI32(r);
    for (int i = 0; i < nconst && !r->bad; i++) {
        uint8_t tag = getU8(r);
        switch (tag) {
            case K_NIL: addConst(f, NIL_VAL); break;
            case K_TRUE: addConst(f, BOOL_VAL(true)); break;
            case K_FALSE: addConst(f, BOOL_VAL(false)); break;
            case K_INT: addConst(f, INT_VAL(getI64(r))); break;
            case K_FLOAT: {
                int64_t bits = getI64(r);
                double d;
                memcpy(&d, &bits, 8);
                addConst(f, FLOAT_VAL(d));
                break;
            }
            case K_STRING: {
                ObjString* s = getStr(r);
                addConst(f, s ? OBJ_VAL(s) : NIL_VAL);
                break;
            }
            case K_FUNCTION: {
                ObjFunction* inner = readFunction(r, module);
                addConst(f, inner ? OBJ_VAL(inner) : NIL_VAL);
                break;
            }
            case K_STRLIST: {
                ObjList* l = newList();
                vm_push(OBJ_VAL(l));
                int n = getI32(r);
                for (int k = 0; k < n && !r->bad; k++) {
                    ObjString* s = getStr(r);
                    listAppend(l, s ? OBJ_VAL(s) : NIL_VAL);
                }
                vm_pop();
                addConst(f, OBJ_VAL(l));
                break;
            }
            default:
                r->bad = true;
        }
    }
    vm_pop();
    return r->bad ? NULL : f;
}

ObjFunction* deserializeFunction(const char* data, size_t length, size_t* pos, ObjModule* module) {
    Reader r = {data, length, *pos, false};
    ObjFunction* f = readFunction(&r, module);
    *pos = r.pos;
    return f;
}

void setFunctionModule(ObjFunction* f, ObjModule* module) {
    f->module = module;
    for (int i = 0; i < f->chunk.constants.count; i++) {
        Value v = f->chunk.constants.values[i];
        if (IS_FUNCTION(v)) setFunctionModule(AS_FUNCTION(v), module);
    }
}

/* ------------------------------------------------------------------ */
/* Loading a bundle from the running executable                        */
/* ------------------------------------------------------------------ */

BundleData* bundle_load(const char* exePath) {
    FILE* f = fopen(exePath, "rb");
    if (!f) return NULL;
    if (fseek(f, -16, SEEK_END) != 0) { fclose(f); return NULL; }
    unsigned char trailer[16];
    if (fread(trailer, 1, 16, f) != 16) { fclose(f); return NULL; }
    if (memcmp(trailer + 8, BUNDLE_MAGIC, 8) != 0) { fclose(f); return NULL; }
    uint64_t len = 0;
    for (int i = 0; i < 8; i++) len |= (uint64_t)trailer[i] << (8 * i);
    if (fseek(f, -(long)(16 + len), SEEK_END) != 0) { fclose(f); return NULL; }
    BundleData* b = (BundleData*)malloc(sizeof(BundleData));
    b->data = (char*)malloc((size_t)len + 1);
    b->length = (size_t)len;
    if (fread(b->data, 1, (size_t)len, f) != len) {
        fclose(f);
        free(b->data);
        free(b);
        return NULL;
    }
    fclose(f);
    return b;
}

void bundle_free(BundleData* b) {
    if (!b) return;
    free(b->data);
    free(b);
}

/* blobs of the running bundle (point into its payload, valid while it runs) */
typedef struct {
    char name[64];
    const char* data;
    size_t length;
} Blob;
static Blob blobs[8];
static int blobCount = 0;

bool bundle_findBlob(const char* name, const char** data, size_t* length) {
    for (int i = 0; i < blobCount; i++) {
        if (strcmp(blobs[i].name, name) == 0) {
            *data = blobs[i].data;
            *length = blobs[i].length;
            return true;
        }
    }
    return false;
}

/* payload: "CPPR" u32 version, u32 count, then (name, function)* (the first is the main
   program), then u32 blobCount and (name, u32 length, bytes)* */
static int runPayload(const char* data, size_t length, const char* exePath) {
    Reader r = {data, length, 0, false};
    if (length < 12 || memcmp(data, "CPPR", 4) != 0) {
        fprintf(stderr, "copper: corrupt bundle\n");
        return 70;
    }
    r.pos = 4;
    int version = getI32(&r);
    if (version != BUNDLE_VERSION) {
        fprintf(stderr, "copper: bundle version %d not supported\n", version);
        return 70;
    }
    int count = getI32(&r);
    if (r.bad || count < 1 || count > 4096) {
        fprintf(stderr, "copper: corrupt bundle\n");
        return 70;
    }
    ObjFunction* mainFn = NULL;
    ObjString* mainPath = NULL;
    ObjFunction** roots = (ObjFunction**)calloc((size_t)count, sizeof(ObjFunction*));
    for (int i = 0; i < count && !r.bad; i++) {
        ObjString* name = getStr(&r);
        vm_push(name ? OBJ_VAL(name) : NIL_VAL);
        ObjFunction* fn = readFunction(&r, NULL);
        if (!fn || !name) { vm_pop(); r.bad = true; break; }
        roots[i] = fn;
        if (i == 0) {
            mainFn = fn;
            mainPath = name;
            vm_pushRoot(OBJ_VAL(name));
            vm_pushRoot(OBJ_VAL(fn));
        } else {
            tableSetStr(&vm.bundled, name, OBJ_VAL(fn));
        }
        vm_pop();
    }
    blobCount = 0;
    int nblobs = r.bad ? 0 : getI32(&r);
    for (int i = 0; i < nblobs && !r.bad; i++) {
        ObjString* bname = getStr(&r);
        int32_t blen = getI32(&r);
        if (!bname || blen < 0 || r.pos + (size_t)blen > r.len) { r.bad = true; break; }
        if (blobCount < 8) {
            Blob* b = &blobs[blobCount++];
            snprintf(b->name, sizeof b->name, "%s", bname->chars);
            b->data = r.d + r.pos;
            b->length = (size_t)blen;
        }
        r.pos += (size_t)blen;
    }
    if (r.bad || !mainFn) {
        fprintf(stderr, "copper: corrupt bundle\n");
        free(roots);
        return 70;
    }
    /* natively compiled code (copper build --native): bind it to the functions it was made from;
       if it cannot be loaded the bytecode still runs */
    const char* lib;
    size_t libSize;
    if (bundle_findBlob("native", &lib, &libSize)) {
        NativeFnList fns = {NULL, 0, 0};
        for (int i = 0; i < count; i++) native_collect(roots[i], &fns);
        char err[512];
        if (!native_load(lib, libSize, fns.items, fns.count, true, err, sizeof err))
            fprintf(stderr, "copper: warning: native code not loaded (%s), running the bytecode\n", err);
        free(fns.items);
    }
    free(roots);
    free(vm.mainDir);
    vm.mainDir = exePath ? platform_dirname(exePath) : NULL;
    ObjModule* m = newMainModule(mainPath->chars);
    setFunctionModule(mainFn, m);
    vm_popRoot();
    vm_popRoot();
    InterpretResult res = runMainFunction(mainFn);
    fflush(stdout);
    return res == INTERPRET_OK ? 0 : 70;
}

int bundle_run(BundleData* b) {
    char* exe = platform_exePath();
    int code = runPayload(b->data, b->length, exe);
    free(exe);
    return code;
}

/* ------------------------------------------------------------------ */
/* copper build                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char* name;
    char* path;
    ObjFunction* fn;
} BuildModule;

static BuildModule modulesB[256];
static int moduleCountB = 0;
static bool buildUsesGui = false;

static bool hasModule(const char* name) {
    for (int i = 0; i < moduleCountB; i++)
        if (strcmp(modulesB[i].name, name) == 0) return true;
    return false;
}

static bool compileForBuild(const char* name, const char* path, const char* mainDir) {
    char* source = platform_readFile(path, NULL);
    if (!source) {
        fprintf(stderr, "copper build: cannot read '%s'\n", path);
        return false;
    }
    ObjString* nameStr = cstr(name);
    vm_pushRoot(OBJ_VAL(nameStr));
    ObjString* pathStr = cstr(path);
    vm_pushRoot(OBJ_VAL(pathStr));
    ObjModule* m = newModule(nameStr, pathStr);
    vm_popRoot();
    vm_popRoot();
    vm_pushRoot(OBJ_VAL(m));
    ObjFunction* fn = compile(source, path, m, false);
    free(source);
    vm_popRoot();
    if (!fn) return false;
    if (moduleCountB >= 256) {
        fprintf(stderr, "copper build: too many modules\n");
        return false;
    }
    BuildModule* bm = &modulesB[moduleCountB++];
    bm->name = (char*)malloc(strlen(name) + 1);
    strcpy(bm->name, name);
    bm->path = (char*)malloc(strlen(path) + 1);
    strcpy(bm->path, path);
    bm->fn = fn;
    vm_push(OBJ_VAL(fn));   /* keep alive for the rest of the build */

    /* copy import list now: it is reset by the next compile */
    int n = compilerImportCount();
    char** imports = (char**)malloc(sizeof(char*) * (n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        const char* s = compilerImportName(i);
        imports[i] = (char*)malloc(strlen(s) + 1);
        strcpy(imports[i], s);
    }
    bool ok = true;
    for (int i = 0; i < n; i++)
        if (strcmp(imports[i], "gui") == 0) buildUsesGui = true;
    for (int i = 0; i < n && ok; i++) {
        if (!vm_isNativeModule(imports[i]) && !hasModule(imports[i])) {
            char* dir = platform_dirname(path);
            char* file = modpath_find(imports[i], dir, mainDir);
            free(dir);
            if (file) {
                ok = compileForBuild(imports[i], file, mainDir);
                free(file);
            } else {
                fprintf(stderr, "copper build: warning: module '%s' not found (it must exist at runtime)\n", imports[i]);
            }
        }
    }
    for (int i = 0; i < n; i++) free(imports[i]);
    free(imports);
    return ok;
}

static char* defaultOutputName(const char* src) {
    const char* base = strrchr(src, '/');
#ifdef _WIN32
    const char* b2 = strrchr(src, '\\');
    if (!base || (b2 && b2 > base)) base = b2;
#endif
    base = base ? base + 1 : src;
    size_t n = strlen(base);
    const char* dot = strrchr(base, '.');
    if (dot) n = (size_t)(dot - base);
    char* out = (char*)malloc(n + 8);
    memcpy(out, base, n);
    out[n] = '\0';
#ifdef _WIN32
    strcat(out, ".exe");
#endif
    return out;
}

static bool writeBundledExe(const char* exePath, const char* out, StrBuf* payload) {
    size_t exeSize;
    char* exe = platform_readFile(exePath, &exeSize);
    if (!exe) {
        fprintf(stderr, "copper build: cannot read the copper executable '%s'\n", exePath);
        return false;
    }
    FILE* f = fopen(out, "wb");
    if (!f) {
        free(exe);
        fprintf(stderr, "copper build: cannot write '%s'\n", out);
        return false;
    }
    fwrite(exe, 1, exeSize, f);
    fwrite(payload->data, 1, payload->length, f);
    unsigned char trailer[16];
    uint64_t len = (uint64_t)payload->length;
    for (int i = 0; i < 8; i++) trailer[i] = (unsigned char)(len >> (8 * i));
    memcpy(trailer + 8, BUNDLE_MAGIC, 8);
    fwrite(trailer, 1, 16, f);
    fclose(f);
    free(exe);
    platform_makeExecutable(out);
#ifdef __APPLE__
    {
        char cmd[4096];
        snprintf(cmd, sizeof cmd, "codesign --force -s - \"%s\" >/dev/null 2>&1", out);
        (void)system(cmd);
    }
#endif
    return true;
}

typedef enum { MODE_AUTO, MODE_NATIVE, MODE_VM, MODE_LLVM } BuildMode;

/* the C translation of the program compiled into a shared library, or NULL (with a message
   unless the mode is automatic and simply no compiler is installed) */
/* native code for the program's functions: C (--native, automatic mode) or LLVM IR (--llvm)
   compiled into a shared library; NULL when there is none (*failed: the build must stop) */
static char* buildNativeLibrary(BuildMode mode, const char* cc, const char* emitC, const char* emitLLVM,
                                size_t* size, bool* failed) {
    NativeFnList fns = {NULL, 0, 0};
    for (int i = 0; i < moduleCountB; i++) native_collect(modulesB[i].fn, &fns);
    bool strict = mode == MODE_NATIVE || mode == MODE_LLVM;   /* errors stop the build */
    StrBuf csrc, ir;
    sb_init(&csrc);
    sb_init(&ir);
    char* lib = NULL;
    char* compiler = NULL;
    *failed = false;
    if ((mode != MODE_LLVM && mode != MODE_VM) || emitC) {
        if (!native_generate(fns.items, fns.count, &csrc)) {
            fprintf(stderr, "copper build: %s: the bytecode could not be translated to C\n", strict ? "error" : "note");
            *failed = strict;
            goto done;
        }
        if (emitC && !platform_writeFile(emitC, csrc.data, csrc.length, false)) {
            fprintf(stderr, "copper build: cannot write '%s'\n", emitC);
            *failed = true;
            goto done;
        }
    }
    if (mode == MODE_LLVM || emitLLVM) {
        if (!llvm_generate(fns.items, fns.count, &ir)) {
            fprintf(stderr, "copper build: error: the bytecode could not be translated to LLVM IR\n");
            *failed = true;
            goto done;
        }
        if (emitLLVM && !platform_writeFile(emitLLVM, ir.data, ir.length, false)) {
            fprintf(stderr, "copper build: cannot write '%s'\n", emitLLVM);
            *failed = true;
            goto done;
        }
    }
    if (mode == MODE_VM) goto done;
    bool useIR = mode == MODE_LLVM;
    compiler = useIR ? llvm_findCompiler(cc) : native_findCompiler(cc);
    if (!compiler) {
        if (strict || cc) {
            if (cc) fprintf(stderr, "copper build: the compiler '%s' does not work\n", cc);
            else if (useIR) fprintf(stderr, "copper build: clang not found (install LLVM/clang 15 or newer, or pass --cc)\n");
            else fprintf(stderr, "copper build: no C compiler found (install gcc or clang, or pass --cc)\n");
            *failed = true;
        }
        goto done;   /* automatic mode: quietly build a --vm executable */
    }
    StrBuf* src = useIR ? &ir : &csrc;
    if (!native_compile(src->data, (size_t)src->length, compiler, useIR, strict, &lib, size)) {
        if (strict) *failed = true;
        else fprintf(stderr, "copper build: note: the C compiler (%s) failed, building with --vm instead "
                             "(use --native to see its errors)\n", compiler);
        lib = NULL;
    } else {
        /* make sure the library loads and matches before shipping it */
        char err[512];
        if (!native_load(lib, *size, fns.items, fns.count, false, err, sizeof err)) {
            fprintf(stderr, "copper build: %s: the compiled native code does not load: %s\n",
                    strict ? "error" : "note", err);
            *failed = strict;
            free(lib);
            lib = NULL;
        }
    }
done:
    free(compiler);
    sb_free(&csrc);
    sb_free(&ir);
    free(fns.items);
    return lib;
}

static const char* buildUsage =
    "usage: copper build <file.cppr> [-o output] [--native | --llvm | --vm | --normal] [--cc compiler]\n"
    "                    [--emit-c file.c] [--emit-llvm file.ll]\n";

int build_command(int argc, char** argv, const char* exePath) {
    const char* src = NULL;
    const char* out = NULL;
    BuildMode mode = MODE_AUTO;
    const char* cc = NULL;
    const char* emitC = NULL;
    const char* emitLLVM = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "--native") == 0) mode = MODE_NATIVE;
        else if (strcmp(argv[i], "--llvm") == 0) mode = MODE_LLVM;
        else if (strcmp(argv[i], "--emit-llvm") == 0 && i + 1 < argc) emitLLVM = argv[++i];
        else if (strcmp(argv[i], "--vm") == 0) mode = MODE_VM;
        else if (strcmp(argv[i], "--normal") == 0) mode = MODE_AUTO;
        else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) cc = argv[++i];
        else if (strcmp(argv[i], "--emit-c") == 0 && i + 1 < argc) emitC = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("%s", buildUsage);
            printf("  (default)   native code if a C compiler (gcc, clang, MSVC) is installed, else --vm\n"
                   "  --native    translate to C and compile it; fails without a C compiler\n"
                   "  --llvm      translate to LLVM IR and compile it with clang (15 or newer)\n"
                   "  --vm        bytecode only (runs on the built-in virtual machine)\n"
                   "  --normal    same as the default\n"
                   "  --cc        the compiler to use (default: $CC, then cc/cl, gcc, clang; with --llvm: clang)\n"
                   "  --emit-c    also write the generated C source to a file\n"
                   "  --emit-llvm also write the generated LLVM IR to a file\n");
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "copper build: unknown option '%s'\n%s", argv[i], buildUsage);
            return 64;
        } else src = argv[i];
    }
    if (!src) {
        fprintf(stderr, "%s", buildUsage);
        return 64;
    }
    if (!exePath) {
        fprintf(stderr, "copper build: cannot locate the copper executable\n");
        return 1;
    }
    char* mainDir = platform_dirname(src);
    moduleCountB = 0;
    buildUsesGui = false;
    if (!compileForBuild(src, src, mainDir)) {
        free(mainDir);
        return 65;
    }

    StrBuf payload;
    sb_init(&payload);
    sb_append(&payload, "CPPR", 4);
    putI32(&payload, BUNDLE_VERSION);
    putI32(&payload, moduleCountB);
    for (int i = 0; i < moduleCountB; i++) {
        ObjString* nm = cstr(i == 0 ? modulesB[i].path : modulesB[i].name);
        putStr(&payload, nm);
        serializeFunction(&payload, modulesB[i].fn);
    }

    bool ok = true;
    size_t nativeSize = 0;
    char* nativeLib = NULL;
    if (mode != MODE_VM || emitC || emitLLVM) {
        bool failed;
        nativeLib = buildNativeLibrary(mode, cc, emitC, emitLLVM, &nativeSize, &failed);
        if (failed) ok = false;
    }

    /* blobs: on Linux the gui module is a plugin (so copper itself does not need GTK);
       programs that import gui carry it inside so they stay a single file */
    char* plugin = NULL;
    size_t pluginSize = 0;
    if (ok && buildUsesGui) {
        char* pluginPath = gui_pluginPath();
        if (pluginPath) {
            plugin = platform_readFile(pluginPath, &pluginSize);
            free(pluginPath);
        }
        if (!plugin && gui_isPlugin())
            fprintf(stderr, "copper build: warning: gui plugin not found, the program will need it at runtime\n");
    }
    putI32(&payload, (plugin ? 1 : 0) + (nativeLib ? 1 : 0));
    if (plugin) {
        putStr(&payload, cstr("gui"));
        putI32(&payload, (int32_t)pluginSize);
        sb_append(&payload, plugin, pluginSize);
        free(plugin);
    }
    if (nativeLib) {
        putStr(&payload, cstr("native"));
        putI32(&payload, (int32_t)nativeSize);
        sb_append(&payload, nativeLib, nativeSize);
        free(nativeLib);
    }

    char* outName = out ? NULL : defaultOutputName(src);
#ifdef _WIN32
    if (out) {   /* Windows only runs executables with an .exe extension */
        size_t n = strlen(out);
        if (n < 4 || _stricmp(out + n - 4, ".exe") != 0) {
            outName = (char*)malloc(n + 5);
            memcpy(outName, out, n);
            memcpy(outName + n, ".exe", 5);
            out = NULL;
        }
    }
#endif
    const char* target = out ? out : outName;
    if (ok) ok = writeBundledExe(exePath, target, &payload);
    if (ok)
        printf("built %s (%s, %d module%s)\n", target, !nativeSize ? "vm" : mode == MODE_LLVM ? "llvm" : "native",
               moduleCountB,
               moduleCountB == 1 ? "" : "s");

    for (int i = 0; i < moduleCountB; i++) {
        free(modulesB[i].name);
        free(modulesB[i].path);
        vm_pop();
    }
    sb_free(&payload);
    free(outName);
    free(mainDir);
    return ok ? 0 : 1;
}
