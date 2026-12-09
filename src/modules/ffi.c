/* ffi: call C functions in shared libraries, without libffi.
 *
 * A call goes through the function pointer cast to one fixed "wide" prototype:
 *  - System V x86-64 and AArch64 fill two register files independently, integers in one
 *    and floating-point values in the other, each in argument order. So f(int a, double b,
 *    int c) called as g(a, c, 0, ..., b, 0, ...) finds every value where it expects it.
 *    Arguments past the registers go to the stack in order (8-byte slots; Apple's ARM64
 *    packs named stack arguments by size and puts every variadic argument on the stack).
 *  - Windows x64 hands out the first four registers by position (RCX/XMM0, RDX/XMM1, ...):
 *    there is one prototype for each integer/double pattern of those four.
 *  - A float travels in the low 32 bits of a double register or slot.
 *  - x86-64 System V calls use a variadic prototype, so AL holds the vector register count
 *    that variadic callees read.
 * Callbacks (C calling CopperLang) use a fixed pool of trampolines compiled in. */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "../builtins.h"
#include "../dynlib.h"
#include "../memory.h"
#include "../object.h"
#include "../vm.h"
#include "modules.h"

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define FFI_WIN64 1
#define FFI_PLATFORM "win64"
#elif defined(__x86_64__) && !defined(_WIN32)
#define FFI_SYSV 1
#define FFI_PLATFORM "sysv-x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define FFI_ARM64 1
#if defined(__APPLE__)
#define FFI_APPLE 1
#define FFI_PLATFORM "arm64-apple"
#elif defined(_WIN32)
#define FFI_WINARM 1
#define FFI_PLATFORM "arm64-windows"
#else
#define FFI_PLATFORM "arm64"
#endif
#else
#define FFI_NONE 1
#define FFI_PLATFORM "unsupported"
#endif

#if defined(FFI_SYSV)
#define FFI_NI 6     /* integer argument registers */
#elif defined(FFI_WIN64)
#define FFI_NI 4
#else
#define FFI_NI 8
#endif
#define FFI_ND 8       /* floating-point argument registers (System V, AArch64) */
#define FFI_NSTACK 24  /* 8-byte stack slots passed on every call */
#define FFI_MAX_ARGS 32

enum {
    FT_VOID, FT_I8, FT_U8, FT_I16, FT_U16, FT_I32, FT_U32, FT_I64, FT_U64,
    FT_F32, FT_F64, FT_PTR, FT_STR, FT_BOOL, FT_COUNT
};
static const char* const typeNames[FT_COUNT] = {
    "void", "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64",
    "float", "double", "pointer", "char*", "bool"};
static const int typeSizes[FT_COUNT] = {0, 1, 1, 2, 2, 4, 4, 8, 8, 4, 8, (int)sizeof(void*), (int)sizeof(void*), 1};

static bool isFloatType(int t) { return t == FT_F32 || t == FT_F64; }

static ObjClass* cfuncClass;
static ObjClass* bufferClass;
static ObjClass* callbackClass;
static int savedErrno;
static unsigned long savedLastError;

/* ------------------------------------------------------------------ */
/* type names                                                          */
/* ------------------------------------------------------------------ */

static int longType(bool isUnsigned) {
    if (sizeof(long) == 8) return isUnsigned ? FT_U64 : FT_I64;
    return isUnsigned ? FT_U32 : FT_I32;
}

static int sizedType(size_t size, bool isUnsigned) {
    return size == 8 ? (isUnsigned ? FT_U64 : FT_I64) : (isUnsigned ? FT_U32 : FT_I32);
}

/* a C type name ("int", "unsigned long", "const char*", "double", "void*", "uint8_t", ...) */
static bool parseTypeName(const char* text, int* out) {
    char words[8][24];
    int nwords = 0, stars = 0;
    const char* p = text;
    while (*p) {
        if (*p == '*') { stars++; p++; continue; }
        if (*p == ' ' || *p == '\t' || *p == '&') { p++; continue; }
        const char* s = p;
        while (*p && *p != '*' && *p != ' ' && *p != '\t') p++;
        int n = (int)(p - s);
        if ((n == 5 && !memcmp(s, "const", 5)) || (n == 8 && !memcmp(s, "volatile", 8)) ||
            (n == 8 && !memcmp(s, "restrict", 8)) || (n == 6 && !memcmp(s, "struct", 6)) ||
            (n == 5 && !memcmp(s, "union", 5)) || (n == 4 && !memcmp(s, "enum", 4)))
            continue;
        if (nwords == 8 || n >= 24) return vm_raise(vm.valueError, "unknown ffi type '%s'", text);
        memcpy(words[nwords], s, (size_t)n);
        words[nwords++][n] = '\0';
    }
    char base[200] = "";
    for (int i = 0; i < nwords; i++) {
        if (i) strcat(base, " ");
        strcat(base, words[i]);
    }
    if (stars > 0) {
        *out = (stars == 1 && (!strcmp(base, "char") || !strcmp(base, "signed char"))) ? FT_STR : FT_PTR;
        return true;
    }
    static const struct { const char* name; int type; } names[] = {
        {"void", FT_VOID}, {"bool", FT_BOOL}, {"_Bool", FT_BOOL},
        {"char", FT_I8}, {"signed char", FT_I8}, {"unsigned char", FT_U8}, {"uchar", FT_U8}, {"byte", FT_U8},
        {"short", FT_I16}, {"short int", FT_I16}, {"signed short", FT_I16}, {"unsigned short", FT_U16},
        {"unsigned short int", FT_U16}, {"ushort", FT_U16},
        {"int", FT_I32}, {"signed", FT_I32}, {"signed int", FT_I32}, {"unsigned", FT_U32},
        {"unsigned int", FT_U32}, {"uint", FT_U32},
        {"long long", FT_I64}, {"long long int", FT_I64}, {"signed long long", FT_I64},
        {"unsigned long long", FT_U64}, {"unsigned long long int", FT_U64},
        {"int8", FT_I8}, {"int8_t", FT_I8}, {"uint8", FT_U8}, {"uint8_t", FT_U8},
        {"int16", FT_I16}, {"int16_t", FT_I16}, {"uint16", FT_U16}, {"uint16_t", FT_U16},
        {"int32", FT_I32}, {"int32_t", FT_I32}, {"uint32", FT_U32}, {"uint32_t", FT_U32},
        {"int64", FT_I64}, {"int64_t", FT_I64}, {"uint64", FT_U64}, {"uint64_t", FT_U64},
        {"float", FT_F32}, {"double", FT_F64},
        {"ptr", FT_PTR}, {"pointer", FT_PTR}, {"str", FT_STR}, {"string", FT_STR}, {"cstr", FT_STR},
        {NULL, 0}};
    for (int i = 0; names[i].name; i++) {
        if (!strcmp(base, names[i].name)) {
            *out = names[i].type;
            return true;
        }
    }
    if (!strcmp(base, "long") || !strcmp(base, "long int") || !strcmp(base, "signed long")) { *out = longType(false); return true; }
    if (!strcmp(base, "unsigned long") || !strcmp(base, "unsigned long int") || !strcmp(base, "ulong")) { *out = longType(true); return true; }
    if (!strcmp(base, "size_t") || !strcmp(base, "uintptr_t")) { *out = sizedType(sizeof(size_t), true); return true; }
    if (!strcmp(base, "ssize_t") || !strcmp(base, "intptr_t") || !strcmp(base, "ptrdiff_t") || !strcmp(base, "off_t")) {
        *out = sizedType(sizeof(void*), false);
        return true;
    }
    if (!strcmp(base, "long double")) return vm_raise(vm.valueError, "ffi does not support long double");
    return vm_raise(vm.valueError, "unknown ffi type '%s'", text);
}

static bool typeArg(Value v, int* out) {
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "an ffi type is a string such as 'int' or 'double', not %s", valueTypeName(v));
    return parseTypeName(AS_CSTRING(v), out);
}

/* ------------------------------------------------------------------ */
/* buffers: memory C code can read and write                           */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char* ptr;
    int64_t size;     /* -1: unknown (a raw view) */
    bool owned;
} BufData;

static void bufFree(void* p) {
    BufData* b = (BufData*)p;
    if (b->owned) free(b->ptr);
    free(b);
}

static bool isBuffer(Value v) { return IS_INSTANCE(v) && AS_INSTANCE(v)->klass == bufferClass && AS_INSTANCE(v)->foreign; }

static Value makeBuffer(unsigned char* ptr, int64_t size, bool owned) {
    BufData* b = (BufData*)malloc(sizeof(BufData));
    b->ptr = ptr;
    b->size = size;
    b->owned = owned;
    ObjInstance* in = newInstance(bufferClass);
    in->foreign = b;
    in->foreignFree = bufFree;
    vm_pushRoot(OBJ_VAL(in));
    defineValue(&in->fields, "address", INT_VAL((int64_t)(uintptr_t)ptr));
    defineValue(&in->fields, "size", size < 0 ? NIL_VAL : INT_VAL(size));
    vm_popRoot();
    return OBJ_VAL(in);
}

/* the address behind a buffer, function, callback or struct value; false: not one of those */
static bool objectAddress(Value v, uintptr_t* out) {
    if (!IS_INSTANCE(v)) return false;
    ObjInstance* in = AS_INSTANCE(v);
    if (in->klass == bufferClass && in->foreign) {
        *out = (uintptr_t)((BufData*)in->foreign)->ptr;
        return true;
    }
    if (in->klass == cfuncClass || in->klass == callbackClass) {
        Value a;
        if (tableGetStr(&in->fields, cstr("address"), &a) && IS_INT(a)) {
            *out = (uintptr_t)AS_INT(a);
            return true;
        }
        return false;
    }
    Value b;   /* a Struct value from the CopperLang side keeps its memory in _buf */
    if (tableGetStr(&in->fields, cstr("_buf"), &b) && isBuffer(b)) {
        *out = (uintptr_t)((BufData*)AS_INSTANCE(b)->foreign)->ptr;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* values <-> C                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t bits;    /* integers extended to 64 bits; doubles as their bits; floats in the low half */
    bool fp;
    int size;         /* bytes the value takes in memory (Apple ARM64 stack packing) */
} Slot;

typedef struct {
    void* ptrs[FFI_MAX_ARGS];
    int count;
} Temps;

static void freeTemps(Temps* t) {
    for (int i = 0; i < t->count; i++) free(t->ptrs[i]);
    t->count = 0;
}

static uint64_t doubleBits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static double bitsDouble(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

static uint64_t floatBits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return (uint64_t)u;
}

static float bitsFloat(uint64_t u) {
    uint32_t lo = (uint32_t)u;
    float f;
    memcpy(&f, &lo, sizeof f);
    return f;
}

static uint64_t extendInt(int type, int64_t v) {
    switch (type) {
        case FT_I8: return (uint64_t)(int64_t)(int8_t)v;
        case FT_U8: return (uint64_t)(uint8_t)v;
        case FT_I16: return (uint64_t)(int64_t)(int16_t)v;
        case FT_U16: return (uint64_t)(uint16_t)v;
        case FT_I32: return (uint64_t)(int64_t)(int32_t)v;
        case FT_U32: return (uint64_t)(uint32_t)v;
        case FT_BOOL: return v != 0;
        default: return (uint64_t)v;
    }
}

/* the type an untyped argument (variadic, or a function declared without argtypes) gets */
static bool inferType(Value v, int* out) {
    uintptr_t addr;
    if (IS_INT(v)) *out = FT_I64;
    else if (IS_BOOL(v)) *out = FT_I32;
    else if (IS_FLOAT(v)) *out = FT_F64;
    else if (IS_STRING(v)) *out = FT_STR;
    else if (IS_NIL(v) || IS_LIST(v) || objectAddress(v, &addr)) *out = FT_PTR;
    else return vm_raise(vm.typeError, "ffi cannot pass a %s; declare the argument types", valueTypeName(v));
    return true;
}

static bool argError(const char* fname, int index, const char* want, Value v) {
    return vm_raise(vm.typeError, "%s() argument %d: expected %s, got %s", fname, index + 1, want, valueTypeName(v));
}

/* temps may be NULL where no temporary memory is allowed (callback results, stores) */
static bool toSlot(Value v, int type, Slot* s, Temps* temps, const char* fname, int index) {
    s->fp = false;
    s->size = typeSizes[type];
    switch (type) {
        case FT_F32:
        case FT_F64: {
            double d;
            if (IS_FLOAT(v)) d = AS_FLOAT(v);
            else if (IS_INT(v)) d = (double)AS_INT(v);
            else if (IS_BOOL(v)) d = AS_BOOL(v) ? 1.0 : 0.0;
            else return argError(fname, index, "a number", v);
            s->fp = true;
            s->bits = type == FT_F32 ? floatBits((float)d) : doubleBits(d);
            return true;
        }
        case FT_BOOL:
            s->bits = isFalsey(v) ? 0 : 1;
            return true;
        case FT_PTR:
        case FT_STR: {
            uintptr_t addr;
            if (IS_NIL(v)) s->bits = 0;
            else if (IS_INT(v) && type == FT_PTR) s->bits = (uint64_t)AS_INT(v);
            else if (IS_STRING(v)) s->bits = (uint64_t)(uintptr_t)AS_CSTRING(v);
            else if (objectAddress(v, &addr)) s->bits = (uint64_t)addr;
            else if (IS_LIST(v) && temps && temps->count < FFI_MAX_ARGS) {
                unsigned char* buf;
                int len;
                if (!toByteBuffer(v, fname, &buf, &len)) return false;
                buf[len] = '\0';
                temps->ptrs[temps->count++] = buf;
                s->bits = (uint64_t)(uintptr_t)buf;
            } else {
                return argError(fname, index, type == FT_PTR ? "a pointer (int, nil, str, Buffer)" : "a str, nil or Buffer", v);
            }
            return true;
        }
        default:
            if (IS_INT(v)) s->bits = extendInt(type, AS_INT(v));
            else if (IS_BOOL(v)) s->bits = AS_BOOL(v) ? 1 : 0;
            else return argError(fname, index, "an int", v);
            return true;
    }
}

/* a C value (integer register contents, or the bits of a double register) as a CopperLang value */
static Value fromRaw(int type, uint64_t raw) {
    switch (type) {
        case FT_VOID: return NIL_VAL;
        case FT_I8: return INT_VAL((int8_t)raw);
        case FT_U8: return INT_VAL((uint8_t)raw);
        case FT_I16: return INT_VAL((int16_t)raw);
        case FT_U16: return INT_VAL((uint16_t)raw);
        case FT_I32: return INT_VAL((int32_t)raw);
        case FT_U32: return INT_VAL((uint32_t)raw);
        case FT_I64: return INT_VAL((int64_t)raw);
        case FT_U64: return (int64_t)raw < 0 ? FLOAT_VAL((double)raw) : INT_VAL((int64_t)raw);
        case FT_BOOL: return BOOL_VAL((raw & 0xff) != 0);
        case FT_F32: return FLOAT_VAL((double)bitsFloat(raw));
        case FT_F64: return FLOAT_VAL(bitsDouble(raw));
        case FT_PTR: return raw == 0 ? NIL_VAL : INT_VAL((int64_t)raw);
        case FT_STR: {
            const char* s = (const char*)(uintptr_t)raw;
            return s ? OBJ_VAL(copyString(s, (int)strlen(s))) : NIL_VAL;
        }
    }
    return NIL_VAL;
}

/* memory access for read/write: little and big endian alike, through memcpy */
static Value loadValue(const unsigned char* p, int type) {
    uint64_t raw = 0;
    switch (type) {
        case FT_I8: { int8_t v; memcpy(&v, p, 1); raw = (uint64_t)(int64_t)v; break; }
        case FT_U8: case FT_BOOL: { uint8_t v; memcpy(&v, p, 1); raw = v; break; }
        case FT_I16: { int16_t v; memcpy(&v, p, 2); raw = (uint64_t)(int64_t)v; break; }
        case FT_U16: { uint16_t v; memcpy(&v, p, 2); raw = v; break; }
        case FT_I32: { int32_t v; memcpy(&v, p, 4); raw = (uint64_t)(int64_t)v; break; }
        case FT_U32: { uint32_t v; memcpy(&v, p, 4); raw = v; break; }
        case FT_I64: case FT_U64: memcpy(&raw, p, 8); break;
        case FT_F32: { float f; memcpy(&f, p, 4); return FLOAT_VAL((double)f); }
        case FT_F64: { double d; memcpy(&d, p, 8); return FLOAT_VAL(d); }
        case FT_PTR: case FT_STR: { void* q; memcpy(&q, p, sizeof q); raw = (uint64_t)(uintptr_t)q; break; }
        default: return NIL_VAL;
    }
    return fromRaw(type, raw);
}

static bool storeValue(unsigned char* p, int type, Value v, const char* fname) {
    Slot s;
    if (type == FT_STR && IS_STRING(v))
        return vm_raise(vm.typeError, "%s(): C keeps the pointer, so store a Buffer (ffi.buffer(text)), not a str", fname);
    if (!toSlot(v, type, &s, NULL, fname, 1)) return false;
    switch (type) {
        case FT_I8: case FT_U8: case FT_BOOL: { uint8_t b = (uint8_t)s.bits; memcpy(p, &b, 1); break; }
        case FT_I16: case FT_U16: { uint16_t b = (uint16_t)s.bits; memcpy(p, &b, 2); break; }
        case FT_I32: case FT_U32: { uint32_t b = (uint32_t)s.bits; memcpy(p, &b, 4); break; }
        case FT_I64: case FT_U64: memcpy(p, &s.bits, 8); break;
        case FT_F32: { float f = bitsFloat(s.bits); memcpy(p, &f, 4); break; }
        case FT_F64: { double d = bitsDouble(s.bits); memcpy(p, &d, 8); break; }
        case FT_PTR: case FT_STR: { void* q = (void*)(uintptr_t)s.bits; memcpy(p, &q, sizeof q); break; }
        default: return vm_raise(vm.valueError, "%s(): cannot store a %s", fname, typeNames[type]);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* calls                                                               */
/* ------------------------------------------------------------------ */

#define STACK_TYPES int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t
#define STACK_ARGS st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], st[8], st[9], st[10], st[11], st[12], st[13], st[14], st[15], st[16], st[17], st[18], st[19], st[20], st[21], st[22], st[23]
#define DOUBLE_ARGS dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], dv[6], dv[7]

typedef int64_t I;
typedef double D;

#if defined(FFI_SYSV)
typedef I (*SysvI)(I, I, I, I, I, I, ...);
typedef D (*SysvD)(I, I, I, I, I, I, ...);
static void rawCall(void* fn, int mask, bool fpRet, const I* iv, const D* dv, const I* st, I* ri, D* rd) {
    (void)mask;
    if (fpRet) *rd = ((SysvD)fn)(iv[0], iv[1], iv[2], iv[3], iv[4], iv[5], DOUBLE_ARGS, STACK_ARGS);
    else *ri = ((SysvI)fn)(iv[0], iv[1], iv[2], iv[3], iv[4], iv[5], DOUBLE_ARGS, STACK_ARGS);
}
#elif defined(FFI_ARM64)
typedef I (*A64I)(I, I, I, I, I, I, I, I, D, D, D, D, D, D, D, D, STACK_TYPES);
typedef D (*A64D)(I, I, I, I, I, I, I, I, D, D, D, D, D, D, D, D, STACK_TYPES);
static void rawCall(void* fn, int mask, bool fpRet, const I* iv, const D* dv, const I* st, I* ri, D* rd) {
    (void)mask;
    if (fpRet) *rd = ((A64D)fn)(iv[0], iv[1], iv[2], iv[3], iv[4], iv[5], iv[6], iv[7], DOUBLE_ARGS, STACK_ARGS);
    else *ri = ((A64I)fn)(iv[0], iv[1], iv[2], iv[3], iv[4], iv[5], iv[6], iv[7], DOUBLE_ARGS, STACK_ARGS);
}
#elif defined(FFI_WIN64)
/* mask bit k set: argument k (k < 4) is a double */
static void rawCall(void* fn, int mask, bool fpRet, const I* iv, const D* dv, const I* st, I* ri, D* rd) {
    switch (mask) {
        case 0:
            if (fpRet) *rd = ((D (*)(I, I, I, I, STACK_TYPES))fn)(iv[0], iv[1], iv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(I, I, I, I, STACK_TYPES))fn)(iv[0], iv[1], iv[2], iv[3], STACK_ARGS);
            break;
        case 1:
            if (fpRet) *rd = ((D (*)(D, I, I, I, STACK_TYPES))fn)(dv[0], iv[1], iv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(D, I, I, I, STACK_TYPES))fn)(dv[0], iv[1], iv[2], iv[3], STACK_ARGS);
            break;
        case 2:
            if (fpRet) *rd = ((D (*)(I, D, I, I, STACK_TYPES))fn)(iv[0], dv[1], iv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(I, D, I, I, STACK_TYPES))fn)(iv[0], dv[1], iv[2], iv[3], STACK_ARGS);
            break;
        case 3:
            if (fpRet) *rd = ((D (*)(D, D, I, I, STACK_TYPES))fn)(dv[0], dv[1], iv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(D, D, I, I, STACK_TYPES))fn)(dv[0], dv[1], iv[2], iv[3], STACK_ARGS);
            break;
        case 4:
            if (fpRet) *rd = ((D (*)(I, I, D, I, STACK_TYPES))fn)(iv[0], iv[1], dv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(I, I, D, I, STACK_TYPES))fn)(iv[0], iv[1], dv[2], iv[3], STACK_ARGS);
            break;
        case 5:
            if (fpRet) *rd = ((D (*)(D, I, D, I, STACK_TYPES))fn)(dv[0], iv[1], dv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(D, I, D, I, STACK_TYPES))fn)(dv[0], iv[1], dv[2], iv[3], STACK_ARGS);
            break;
        case 6:
            if (fpRet) *rd = ((D (*)(I, D, D, I, STACK_TYPES))fn)(iv[0], dv[1], dv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(I, D, D, I, STACK_TYPES))fn)(iv[0], dv[1], dv[2], iv[3], STACK_ARGS);
            break;
        case 7:
            if (fpRet) *rd = ((D (*)(D, D, D, I, STACK_TYPES))fn)(dv[0], dv[1], dv[2], iv[3], STACK_ARGS);
            else *ri = ((I (*)(D, D, D, I, STACK_TYPES))fn)(dv[0], dv[1], dv[2], iv[3], STACK_ARGS);
            break;
        case 8:
            if (fpRet) *rd = ((D (*)(I, I, I, D, STACK_TYPES))fn)(iv[0], iv[1], iv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(I, I, I, D, STACK_TYPES))fn)(iv[0], iv[1], iv[2], dv[3], STACK_ARGS);
            break;
        case 9:
            if (fpRet) *rd = ((D (*)(D, I, I, D, STACK_TYPES))fn)(dv[0], iv[1], iv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(D, I, I, D, STACK_TYPES))fn)(dv[0], iv[1], iv[2], dv[3], STACK_ARGS);
            break;
        case 10:
            if (fpRet) *rd = ((D (*)(I, D, I, D, STACK_TYPES))fn)(iv[0], dv[1], iv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(I, D, I, D, STACK_TYPES))fn)(iv[0], dv[1], iv[2], dv[3], STACK_ARGS);
            break;
        case 11:
            if (fpRet) *rd = ((D (*)(D, D, I, D, STACK_TYPES))fn)(dv[0], dv[1], iv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(D, D, I, D, STACK_TYPES))fn)(dv[0], dv[1], iv[2], dv[3], STACK_ARGS);
            break;
        case 12:
            if (fpRet) *rd = ((D (*)(I, I, D, D, STACK_TYPES))fn)(iv[0], iv[1], dv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(I, I, D, D, STACK_TYPES))fn)(iv[0], iv[1], dv[2], dv[3], STACK_ARGS);
            break;
        case 13:
            if (fpRet) *rd = ((D (*)(D, I, D, D, STACK_TYPES))fn)(dv[0], iv[1], dv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(D, I, D, D, STACK_TYPES))fn)(dv[0], iv[1], dv[2], dv[3], STACK_ARGS);
            break;
        case 14:
            if (fpRet) *rd = ((D (*)(I, D, D, D, STACK_TYPES))fn)(iv[0], dv[1], dv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(I, D, D, D, STACK_TYPES))fn)(iv[0], dv[1], dv[2], dv[3], STACK_ARGS);
            break;
        case 15:
            if (fpRet) *rd = ((D (*)(D, D, D, D, STACK_TYPES))fn)(dv[0], dv[1], dv[2], dv[3], STACK_ARGS);
            else *ri = ((I (*)(D, D, D, D, STACK_TYPES))fn)(dv[0], dv[1], dv[2], dv[3], STACK_ARGS);
            break;
        default: break;
    }
}
#endif

#ifndef FFI_NONE
/* lays out slots[0..n) for the call (nfixed: how many are named; the rest are variadic) */
static bool placeArgs(const Slot* slots, int n, int nfixed, I* iv, D* dv, I* st, int* mask, const char* fname) {
    memset(st, 0, sizeof(I) * FFI_NSTACK);
    unsigned char* stack = (unsigned char*)st;
    size_t sp = 0;   /* bytes of stack used */
    int ni = 0, nd = 0;
    *mask = 0;
    for (int k = 0; k < n; k++) {
        const Slot* s = &slots[k];
        bool variadic = k >= nfixed;
        (void)variadic;
#if defined(FFI_WIN64)
        if (k < 4) {
            if (s->fp && !variadic) {   /* variadic doubles go in the integer register, as MSVC expects */
                dv[k] = bitsDouble(s->bits);
                *mask |= 1 << k;
            } else {
                iv[k] = (I)s->bits;
            }
            continue;
        }
        (void)ni;
        (void)nd;
#else
#if defined(FFI_APPLE)
        if (variadic) {   /* Apple ARM64: every variadic argument is an 8-byte stack slot */
            sp = (sp + 7) & ~(size_t)7;
            if (sp + 8 > FFI_NSTACK * 8) return vm_raise(vm.typeError, "%s(): too many arguments for ffi", fname);
            memcpy(stack + sp, &s->bits, 8);
            sp += 8;
            continue;
        }
#endif
        bool fpReg = s->fp;
#if defined(FFI_WINARM)
        if (variadic) fpReg = false;   /* Windows ARM64 passes variadic floats in integer registers */
#endif
        if (fpReg && nd < FFI_ND) {
            dv[nd++] = bitsDouble(s->bits);
            continue;
        }
        if (!fpReg && ni < FFI_NI) {
            iv[ni++] = (I)s->bits;
            continue;
        }
#endif
        /* the stack: 8-byte slots, except Apple ARM64 packs named arguments by their size */
        size_t size = 8;
#if defined(FFI_APPLE)
        size = s->size > 0 ? (size_t)s->size : 8;
#endif
        sp = (sp + size - 1) & ~(size - 1);
        if (sp + size > FFI_NSTACK * 8) return vm_raise(vm.typeError, "%s(): too many arguments for ffi", fname);
        memcpy(stack + sp, &s->bits, size);   /* little-endian: the low bytes come first */
        sp += size;
    }
    return true;
}
#endif

/* a C function: address, signature */
typedef struct {
    void* fn;
    int ret;
    int nargs;        /* declared arguments; -1: no declaration, every argument's type is inferred */
    bool variadic;
    unsigned char types[FFI_MAX_ARGS];
    char name[64];
} FuncData;

/* callback bookkeeping used around calls */
static int callDepth = 0;
static Value pendingError;   /* the first exception raised by a callback during the current call */

static bool callFunction(FuncData* f, int argc, Value* args, Value* result) {
#ifdef FFI_NONE
    (void)f; (void)argc; (void)args; (void)result;
    return vm_raise(vm.ioError, "ffi is not supported on this platform");
#else
    int nfixed;
    if (f->nargs < 0) {
        nfixed = argc;
    } else {
        nfixed = f->nargs;
        if (argc < f->nargs || (!f->variadic && argc > f->nargs))
            return vm_raise(vm.typeError, "%s() takes %s%d argument%s (%d given)", f->name, f->variadic ? "at least " : "",
                            f->nargs, f->nargs == 1 ? "" : "s", argc);
    }
    if (argc > FFI_MAX_ARGS) return vm_raise(vm.typeError, "%s(): too many arguments for ffi", f->name);
    Slot slots[FFI_MAX_ARGS];
    Temps temps;
    temps.count = 0;
    for (int k = 0; k < argc; k++) {
        int t;
        if (f->nargs >= 0 && k < f->nargs) t = f->types[k];
        else if (!inferType(args[k], &t)) { freeTemps(&temps); return false; }
        if (!toSlot(args[k], t, &slots[k], &temps, f->name, k)) {
            freeTemps(&temps);
            return false;
        }
    }
    I iv[8] = {0}, st[FFI_NSTACK];
    D dv[8] = {0};
    int mask;
    if (!placeArgs(slots, argc, nfixed, iv, dv, st, &mask, f->name)) {
        freeTemps(&temps);
        return false;
    }
    I ri = 0;
    D rd = 0;
    callDepth++;
    errno = 0;
#ifdef _WIN32
    SetLastError(0);
#endif
    rawCall(f->fn, mask, isFloatType(f->ret), iv, dv, st, &ri, &rd);
    savedErrno = errno;
#ifdef _WIN32
    savedLastError = (unsigned long)GetLastError();
#endif
    callDepth--;
    freeTemps(&temps);
    if (!IS_NIL(pendingError)) {
        Value e = pendingError;
        pendingError = NIL_VAL;
        return vm_raiseValue(e);
    }
    *result = fromRaw(f->ret, isFloatType(f->ret) ? doubleBits(rd) : (uint64_t)ri);
    return true;
#endif
}

/* ------------------------------------------------------------------ */
/* callbacks: C calling CopperLang                                     */
/* ------------------------------------------------------------------ */

#if defined(FFI_WIN64)
/* Windows x64 reads the first four arguments by position: slots 0-31 take integers there,
   and every int/double pattern of those four has 4 slots of its own after them */
#define CB_SLOTS (32 + 15 * 4)
#else
#define CB_SLOTS 32
#endif
#define CB_MAX_ARGS 8

typedef struct {
    bool used;
    int ret;
    int nargs;
    unsigned char types[CB_MAX_ARGS];
} CbSlot;

static CbSlot cbSlots[CB_SLOTS];
static ObjList* cbFns;   /* the callables, by slot (a GC root) */

static void cbFailed(void) {
    if (callDepth > 0) {
        if (IS_NIL(pendingError)) pendingError = vm.exception;
    } else {
        fprintf(stderr, "Exception ignored in ffi callback:\n");
        vm_printException();
    }
    vm.exception = NIL_VAL;
}

/* runs callback `slot` with the raw argument registers; returns the integer result, or stores
   a floating-point one in *fpOut */
static I cbRun(int slot, const I* iv, const D* dv, D* fpOut) {
    CbSlot* s = &cbSlots[slot];
    if (fpOut) *fpOut = 0;
    if (!s->used || !cbFns || !IS_NIL(pendingError)) return 0;
    Value args[CB_MAX_ARGS];
    int ni = 0, nd = 0;
    for (int k = 0; k < s->nargs; k++) {
        int t = s->types[k];
        Value v;
#if defined(FFI_WIN64)
        (void)dv;
        (void)nd;
        (void)ni;
        v = fromRaw(t, (uint64_t)iv[k]);   /* positions; doubles past the 4th come as stack bits */
#else
        if (isFloatType(t)) v = fromRaw(t, doubleBits(dv[nd++]));
        else v = fromRaw(t, (uint64_t)iv[ni++]);
#endif
        vm_pushRoot(v);
        args[k] = v;
    }
    Value result = NIL_VAL;
    bool ok = vm_call(cbFns->items.values[slot], s->nargs, args, &result);
    for (int k = 0; k < s->nargs; k++) vm_popRoot();
    if (!ok) {
        cbFailed();
        return 0;
    }
    if (s->ret == FT_VOID) return 0;
    Slot r;
    if (s->ret == FT_STR && IS_STRING(result)) {
        vm_raise(vm.typeError, "an ffi callback cannot return a str (C would keep a dangling pointer); return a Buffer");
        cbFailed();
        return 0;
    }
    if (!toSlot(result, s->ret, &r, NULL, "callback", 0)) {
        cbFailed();
        return 0;
    }
    if (isFloatType(s->ret)) {
        if (fpOut) *fpOut = bitsDouble(r.bits);
        return 0;
    }
    return (I)r.bits;
}

#if defined(FFI_WIN64)
#define CB_PARAMS I a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7
#define CB_IV {a0, a1, a2, a3, a4, a5, a6, a7}
#define CB_DV {0}
#elif defined(FFI_SYSV)
#define CB_PARAMS I a0, I a1, I a2, I a3, I a4, I a5, D d0, D d1, D d2, D d3, D d4, D d5, D d6, D d7
#define CB_IV {a0, a1, a2, a3, a4, a5, 0, 0}
#define CB_DV {d0, d1, d2, d3, d4, d5, d6, d7}
#else
#define CB_PARAMS I a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7, D d0, D d1, D d2, D d3, D d4, D d5, D d6, D d7
#define CB_IV {a0, a1, a2, a3, a4, a5, a6, a7}
#define CB_DV {d0, d1, d2, d3, d4, d5, d6, d7}
#endif

#define CB_DEF(k)                                                                     \
    static I cbInt##k(CB_PARAMS) {                                                    \
        I iv[8] = CB_IV;                                                              \
        D dv[8] = CB_DV;                                                              \
        return cbRun(k, iv, dv, NULL);                                                \
    }                                                                                 \
    static D cbFp##k(CB_PARAMS) {                                                     \
        I iv[8] = CB_IV;                                                              \
        D dv[8] = CB_DV;                                                              \
        D r;                                                                          \
        cbRun(k, iv, dv, &r);                                                         \
        return r;                                                                     \
    }

#ifndef FFI_NONE
CB_DEF(0) CB_DEF(1) CB_DEF(2) CB_DEF(3) CB_DEF(4) CB_DEF(5) CB_DEF(6) CB_DEF(7)
CB_DEF(8) CB_DEF(9) CB_DEF(10) CB_DEF(11) CB_DEF(12) CB_DEF(13) CB_DEF(14) CB_DEF(15)
CB_DEF(16) CB_DEF(17) CB_DEF(18) CB_DEF(19) CB_DEF(20) CB_DEF(21) CB_DEF(22) CB_DEF(23)
CB_DEF(24) CB_DEF(25) CB_DEF(26) CB_DEF(27) CB_DEF(28) CB_DEF(29) CB_DEF(30) CB_DEF(31)

#define CB_REF(k) (void*)cbInt##k
#define CB_REFD(k) (void*)cbFp##k
#if defined(FFI_WIN64)
static I cbwI32(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    return cbRun(32, iv, NULL, NULL);
}
static D cbwD32(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(32, iv, NULL, &r);
    return r;
}
static I cbwI33(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    return cbRun(33, iv, NULL, NULL);
}
static D cbwD33(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(33, iv, NULL, &r);
    return r;
}
static I cbwI34(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    return cbRun(34, iv, NULL, NULL);
}
static D cbwD34(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(34, iv, NULL, &r);
    return r;
}
static I cbwI35(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    return cbRun(35, iv, NULL, NULL);
}
static D cbwD35(D a0, I a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(35, iv, NULL, &r);
    return r;
}
static I cbwI36(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(36, iv, NULL, NULL);
}
static D cbwD36(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(36, iv, NULL, &r);
    return r;
}
static I cbwI37(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(37, iv, NULL, NULL);
}
static D cbwD37(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(37, iv, NULL, &r);
    return r;
}
static I cbwI38(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(38, iv, NULL, NULL);
}
static D cbwD38(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(38, iv, NULL, &r);
    return r;
}
static I cbwI39(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(39, iv, NULL, NULL);
}
static D cbwD39(I a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(39, iv, NULL, &r);
    return r;
}
static I cbwI40(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(40, iv, NULL, NULL);
}
static D cbwD40(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(40, iv, NULL, &r);
    return r;
}
static I cbwI41(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(41, iv, NULL, NULL);
}
static D cbwD41(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(41, iv, NULL, &r);
    return r;
}
static I cbwI42(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(42, iv, NULL, NULL);
}
static D cbwD42(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(42, iv, NULL, &r);
    return r;
}
static I cbwI43(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    return cbRun(43, iv, NULL, NULL);
}
static D cbwD43(D a0, D a1, I a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, a3, a4, a5, a6, a7};
    D r;
    cbRun(43, iv, NULL, &r);
    return r;
}
static I cbwI44(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(44, iv, NULL, NULL);
}
static D cbwD44(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(44, iv, NULL, &r);
    return r;
}
static I cbwI45(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(45, iv, NULL, NULL);
}
static D cbwD45(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(45, iv, NULL, &r);
    return r;
}
static I cbwI46(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(46, iv, NULL, NULL);
}
static D cbwD46(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(46, iv, NULL, &r);
    return r;
}
static I cbwI47(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(47, iv, NULL, NULL);
}
static D cbwD47(I a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(47, iv, NULL, &r);
    return r;
}
static I cbwI48(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(48, iv, NULL, NULL);
}
static D cbwD48(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(48, iv, NULL, &r);
    return r;
}
static I cbwI49(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(49, iv, NULL, NULL);
}
static D cbwD49(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(49, iv, NULL, &r);
    return r;
}
static I cbwI50(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(50, iv, NULL, NULL);
}
static D cbwD50(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(50, iv, NULL, &r);
    return r;
}
static I cbwI51(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(51, iv, NULL, NULL);
}
static D cbwD51(D a0, I a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(51, iv, NULL, &r);
    return r;
}
static I cbwI52(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(52, iv, NULL, NULL);
}
static D cbwD52(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(52, iv, NULL, &r);
    return r;
}
static I cbwI53(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(53, iv, NULL, NULL);
}
static D cbwD53(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(53, iv, NULL, &r);
    return r;
}
static I cbwI54(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(54, iv, NULL, NULL);
}
static D cbwD54(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(54, iv, NULL, &r);
    return r;
}
static I cbwI55(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(55, iv, NULL, NULL);
}
static D cbwD55(I a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(55, iv, NULL, &r);
    return r;
}
static I cbwI56(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(56, iv, NULL, NULL);
}
static D cbwD56(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(56, iv, NULL, &r);
    return r;
}
static I cbwI57(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(57, iv, NULL, NULL);
}
static D cbwD57(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(57, iv, NULL, &r);
    return r;
}
static I cbwI58(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(58, iv, NULL, NULL);
}
static D cbwD58(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(58, iv, NULL, &r);
    return r;
}
static I cbwI59(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    return cbRun(59, iv, NULL, NULL);
}
static D cbwD59(D a0, D a1, D a2, I a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), a3, a4, a5, a6, a7};
    D r;
    cbRun(59, iv, NULL, &r);
    return r;
}
static I cbwI60(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(60, iv, NULL, NULL);
}
static D cbwD60(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(60, iv, NULL, &r);
    return r;
}
static I cbwI61(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(61, iv, NULL, NULL);
}
static D cbwD61(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(61, iv, NULL, &r);
    return r;
}
static I cbwI62(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(62, iv, NULL, NULL);
}
static D cbwD62(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(62, iv, NULL, &r);
    return r;
}
static I cbwI63(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(63, iv, NULL, NULL);
}
static D cbwD63(I a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(63, iv, NULL, &r);
    return r;
}
static I cbwI64(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(64, iv, NULL, NULL);
}
static D cbwD64(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(64, iv, NULL, &r);
    return r;
}
static I cbwI65(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(65, iv, NULL, NULL);
}
static D cbwD65(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(65, iv, NULL, &r);
    return r;
}
static I cbwI66(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(66, iv, NULL, NULL);
}
static D cbwD66(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(66, iv, NULL, &r);
    return r;
}
static I cbwI67(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(67, iv, NULL, NULL);
}
static D cbwD67(D a0, I a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(67, iv, NULL, &r);
    return r;
}
static I cbwI68(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(68, iv, NULL, NULL);
}
static D cbwD68(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(68, iv, NULL, &r);
    return r;
}
static I cbwI69(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(69, iv, NULL, NULL);
}
static D cbwD69(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(69, iv, NULL, &r);
    return r;
}
static I cbwI70(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(70, iv, NULL, NULL);
}
static D cbwD70(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(70, iv, NULL, &r);
    return r;
}
static I cbwI71(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(71, iv, NULL, NULL);
}
static D cbwD71(I a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(71, iv, NULL, &r);
    return r;
}
static I cbwI72(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(72, iv, NULL, NULL);
}
static D cbwD72(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(72, iv, NULL, &r);
    return r;
}
static I cbwI73(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(73, iv, NULL, NULL);
}
static D cbwD73(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(73, iv, NULL, &r);
    return r;
}
static I cbwI74(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(74, iv, NULL, NULL);
}
static D cbwD74(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(74, iv, NULL, &r);
    return r;
}
static I cbwI75(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(75, iv, NULL, NULL);
}
static D cbwD75(D a0, D a1, I a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), a2, (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(75, iv, NULL, &r);
    return r;
}
static I cbwI76(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(76, iv, NULL, NULL);
}
static D cbwD76(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(76, iv, NULL, &r);
    return r;
}
static I cbwI77(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(77, iv, NULL, NULL);
}
static D cbwD77(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(77, iv, NULL, &r);
    return r;
}
static I cbwI78(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(78, iv, NULL, NULL);
}
static D cbwD78(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(78, iv, NULL, &r);
    return r;
}
static I cbwI79(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(79, iv, NULL, NULL);
}
static D cbwD79(I a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(79, iv, NULL, &r);
    return r;
}
static I cbwI80(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(80, iv, NULL, NULL);
}
static D cbwD80(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(80, iv, NULL, &r);
    return r;
}
static I cbwI81(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(81, iv, NULL, NULL);
}
static D cbwD81(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(81, iv, NULL, &r);
    return r;
}
static I cbwI82(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(82, iv, NULL, NULL);
}
static D cbwD82(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(82, iv, NULL, &r);
    return r;
}
static I cbwI83(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(83, iv, NULL, NULL);
}
static D cbwD83(D a0, I a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), a1, (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(83, iv, NULL, &r);
    return r;
}
static I cbwI84(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(84, iv, NULL, NULL);
}
static D cbwD84(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(84, iv, NULL, &r);
    return r;
}
static I cbwI85(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(85, iv, NULL, NULL);
}
static D cbwD85(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(85, iv, NULL, &r);
    return r;
}
static I cbwI86(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(86, iv, NULL, NULL);
}
static D cbwD86(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(86, iv, NULL, &r);
    return r;
}
static I cbwI87(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(87, iv, NULL, NULL);
}
static D cbwD87(I a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {a0, (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(87, iv, NULL, &r);
    return r;
}
static I cbwI88(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(88, iv, NULL, NULL);
}
static D cbwD88(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(88, iv, NULL, &r);
    return r;
}
static I cbwI89(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(89, iv, NULL, NULL);
}
static D cbwD89(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(89, iv, NULL, &r);
    return r;
}
static I cbwI90(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(90, iv, NULL, NULL);
}
static D cbwD90(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(90, iv, NULL, &r);
    return r;
}
static I cbwI91(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    return cbRun(91, iv, NULL, NULL);
}
static D cbwD91(D a0, D a1, D a2, D a3, I a4, I a5, I a6, I a7) {
    I iv[8] = {(I)doubleBits(a0), (I)doubleBits(a1), (I)doubleBits(a2), (I)doubleBits(a3), a4, a5, a6, a7};
    D r;
    cbRun(91, iv, NULL, &r);
    return r;
}
#define CB_WIN_INT_REFS (void*)cbwI32, (void*)cbwI33, (void*)cbwI34, (void*)cbwI35, (void*)cbwI36, (void*)cbwI37, (void*)cbwI38, (void*)cbwI39, (void*)cbwI40, (void*)cbwI41, (void*)cbwI42, (void*)cbwI43, (void*)cbwI44, (void*)cbwI45, (void*)cbwI46, (void*)cbwI47, (void*)cbwI48, (void*)cbwI49, (void*)cbwI50, (void*)cbwI51, (void*)cbwI52, (void*)cbwI53, (void*)cbwI54, (void*)cbwI55, (void*)cbwI56, (void*)cbwI57, (void*)cbwI58, (void*)cbwI59, (void*)cbwI60, (void*)cbwI61, (void*)cbwI62, (void*)cbwI63, (void*)cbwI64, (void*)cbwI65, (void*)cbwI66, (void*)cbwI67, (void*)cbwI68, (void*)cbwI69, (void*)cbwI70, (void*)cbwI71, (void*)cbwI72, (void*)cbwI73, (void*)cbwI74, (void*)cbwI75, (void*)cbwI76, (void*)cbwI77, (void*)cbwI78, (void*)cbwI79, (void*)cbwI80, (void*)cbwI81, (void*)cbwI82, (void*)cbwI83, (void*)cbwI84, (void*)cbwI85, (void*)cbwI86, (void*)cbwI87, (void*)cbwI88, (void*)cbwI89, (void*)cbwI90, (void*)cbwI91
#define CB_WIN_FP_REFS (void*)cbwD32, (void*)cbwD33, (void*)cbwD34, (void*)cbwD35, (void*)cbwD36, (void*)cbwD37, (void*)cbwD38, (void*)cbwD39, (void*)cbwD40, (void*)cbwD41, (void*)cbwD42, (void*)cbwD43, (void*)cbwD44, (void*)cbwD45, (void*)cbwD46, (void*)cbwD47, (void*)cbwD48, (void*)cbwD49, (void*)cbwD50, (void*)cbwD51, (void*)cbwD52, (void*)cbwD53, (void*)cbwD54, (void*)cbwD55, (void*)cbwD56, (void*)cbwD57, (void*)cbwD58, (void*)cbwD59, (void*)cbwD60, (void*)cbwD61, (void*)cbwD62, (void*)cbwD63, (void*)cbwD64, (void*)cbwD65, (void*)cbwD66, (void*)cbwD67, (void*)cbwD68, (void*)cbwD69, (void*)cbwD70, (void*)cbwD71, (void*)cbwD72, (void*)cbwD73, (void*)cbwD74, (void*)cbwD75, (void*)cbwD76, (void*)cbwD77, (void*)cbwD78, (void*)cbwD79, (void*)cbwD80, (void*)cbwD81, (void*)cbwD82, (void*)cbwD83, (void*)cbwD84, (void*)cbwD85, (void*)cbwD86, (void*)cbwD87, (void*)cbwD88, (void*)cbwD89, (void*)cbwD90, (void*)cbwD91
#else
#define CB_WIN_INT_REFS
#define CB_WIN_FP_REFS
#endif
static void* const cbIntFns[CB_SLOTS] = {
    CB_REF(0), CB_REF(1), CB_REF(2), CB_REF(3), CB_REF(4), CB_REF(5), CB_REF(6), CB_REF(7),
    CB_REF(8), CB_REF(9), CB_REF(10), CB_REF(11), CB_REF(12), CB_REF(13), CB_REF(14), CB_REF(15),
    CB_REF(16), CB_REF(17), CB_REF(18), CB_REF(19), CB_REF(20), CB_REF(21), CB_REF(22), CB_REF(23),
    CB_REF(24), CB_REF(25), CB_REF(26), CB_REF(27), CB_REF(28), CB_REF(29), CB_REF(30), CB_REF(31)
#if defined(FFI_WIN64)
    , CB_WIN_INT_REFS
#endif
};
static void* const cbFpFns[CB_SLOTS] = {
    CB_REFD(0), CB_REFD(1), CB_REFD(2), CB_REFD(3), CB_REFD(4), CB_REFD(5), CB_REFD(6), CB_REFD(7),
    CB_REFD(8), CB_REFD(9), CB_REFD(10), CB_REFD(11), CB_REFD(12), CB_REFD(13), CB_REFD(14), CB_REFD(15),
    CB_REFD(16), CB_REFD(17), CB_REFD(18), CB_REFD(19), CB_REFD(20), CB_REFD(21), CB_REFD(22), CB_REFD(23),
    CB_REFD(24), CB_REFD(25), CB_REFD(26), CB_REFD(27), CB_REFD(28), CB_REFD(29), CB_REFD(30), CB_REFD(31)
#if defined(FFI_WIN64)
    , CB_WIN_FP_REFS
#endif
};
#endif

static void cbRelease(void* p) {
    int slot = (int)(intptr_t)p - 1;
    if (slot < 0 || slot >= CB_SLOTS) return;
    cbSlots[slot].used = false;
    if (cbFns && slot < cbFns->items.count) cbFns->items.values[slot] = NIL_VAL;
}

/* _callback(fn, restype, argtypes) */
NATIVE(f_callback) {
    UNUSED;
#ifdef FFI_NONE
    return vm_raise(vm.ioError, "ffi is not supported on this platform");
#else
    Value fn = args[0];
    int ret;
    if (!typeArg(args[1], &ret)) return false;
    if (!IS_SEQ(args[2])) return vm_raise(vm.typeError, "callback argtypes must be a list of type names");
    ObjList* types = AS_LIST(args[2]);
    if (types->items.count > CB_MAX_ARGS) return vm_raise(vm.typeError, "ffi callbacks take at most %d arguments", CB_MAX_ARGS);
    CbSlot s;
    s.ret = ret;
    s.nargs = types->items.count;
    int nint = 0, nfp = 0, mask = 0;
    for (int k = 0; k < s.nargs; k++) {
        int t;
        if (!typeArg(types->items.values[k], &t)) return false;
        if (t == FT_VOID) return vm_raise(vm.typeError, "a callback argument cannot be void");
        s.types[k] = (unsigned char)t;
        if (isFloatType(t)) nfp++;
        else nint++;
        if (isFloatType(t) && k < 4) mask |= 1 << k;
    }
    int first = 0, end = CB_SLOTS;
#if defined(FFI_WIN64)
    (void)nint;
    (void)nfp;
    first = mask == 0 ? 0 : 32 + (mask - 1) * 4;
    end = mask == 0 ? 32 : first + 4;
#else
    (void)mask;
    end = 32;
    if (nint > FFI_NI || nfp > FFI_ND) return vm_raise(vm.typeError, "too many callback arguments for the registers");
#endif
    int slot = -1;
    for (int pass = 0; pass < 2 && slot < 0; pass++) {
        if (pass == 1) collectGarbage();   /* callbacks nobody holds any more give their slots back */
        for (int i = first; i < end; i++)
            if (!cbSlots[i].used) { slot = i; break; }
    }
    if (slot < 0) return vm_raise(vm.ioError, "all %d ffi callback slots are in use (free() unused callbacks)", CB_SLOTS);
    s.used = true;
    cbSlots[slot] = s;
    while (cbFns->items.count <= slot) listAppend(cbFns, NIL_VAL);
    cbFns->items.values[slot] = fn;
    ObjInstance* in = newInstance(callbackClass);
    in->foreign = (void*)(intptr_t)(slot + 1);
    in->foreignFree = cbRelease;
    vm_pushRoot(OBJ_VAL(in));
    void* addr = isFloatType(ret) ? cbFpFns[slot] : cbIntFns[slot];
    defineValue(&in->fields, "address", INT_VAL((int64_t)(uintptr_t)addr));
    defineValue(&in->fields, "function", fn);
    vm_popRoot();
    RETURN(OBJ_VAL(in));
#endif
}

NATIVE(cb_free) {
    UNUSED;
    ObjInstance* in = AS_INSTANCE(args[0]);
    if (in->foreign) {
        cbRelease(in->foreign);
        in->foreign = NULL;
        in->foreignFree = NULL;
        defineValue(&in->fields, "address", INT_VAL(0));
    }
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* functions                                                           */
/* ------------------------------------------------------------------ */

/* _func(address, name, restype, argtypes or nil, variadic) */
NATIVE(f_func) {
    UNUSED;
    if (!IS_INT(args[0]) || AS_INT(args[0]) == 0) return vm_raise(vm.valueError, "a function address must be a non-zero int");
    if (!IS_STRING(args[1])) return vm_raise(vm.typeError, "function name must be a str");
    FuncData f;
    memset(&f, 0, sizeof f);
    f.fn = (void*)(uintptr_t)AS_INT(args[0]);
    snprintf(f.name, sizeof f.name, "%s", AS_CSTRING(args[1]));
    if (!typeArg(args[2], &f.ret)) return false;
    f.variadic = !isFalsey(args[4]);
    if (IS_NIL(args[3])) {
        f.nargs = -1;
    } else {
        if (!IS_SEQ(args[3])) return vm_raise(vm.typeError, "argtypes must be a list of type names");
        ObjList* l = AS_LIST(args[3]);
        if (l->items.count > FFI_MAX_ARGS) return vm_raise(vm.typeError, "too many arguments for ffi");
        f.nargs = l->items.count;
        for (int k = 0; k < f.nargs; k++) {
            int t;
            if (!typeArg(l->items.values[k], &t)) return false;
            if (t == FT_VOID) {
                if (f.nargs == 1) { f.nargs = 0; break; }   /* f(void) */
                return vm_raise(vm.typeError, "an argument cannot be void");
            }
            f.types[k] = (unsigned char)t;
        }
    }
    FuncData* d = (FuncData*)malloc(sizeof(FuncData));
    *d = f;
    ObjInstance* in = newInstance(cfuncClass);
    in->foreign = d;
    in->foreignFree = free;
    vm_pushRoot(OBJ_VAL(in));
    defineValue(&in->fields, "address", args[0]);
    defineValue(&in->fields, "__name__", args[1]);
    defineValue(&in->fields, "restype", OBJ_VAL(cstr(typeNames[f.ret])));
    ObjList* names = newList();
    defineValue(&in->fields, "argtypes", f.nargs < 0 ? NIL_VAL : OBJ_VAL(names));
    for (int k = 0; k < f.nargs; k++) listAppend(names, OBJ_VAL(cstr(typeNames[f.types[k]])));
    defineValue(&in->fields, "variadic", BOOL_VAL(f.variadic));
    vm_popRoot();
    RETURN(OBJ_VAL(in));
}

NATIVE(fn_call) {
    ObjInstance* in = AS_INSTANCE(args[0]);
    if (!in->foreign) return vm_raise(vm.valueError, "this ffi function is not usable");
    return callFunction((FuncData*)in->foreign, argc - 1, args + 1, result);
}

NATIVE(fn_repr) {
    UNUSED;
    FuncData* f = (FuncData*)AS_INSTANCE(args[0])->foreign;
    char buf[160];
    snprintf(buf, sizeof buf, "<ffi function %s at %p>", f ? f->name : "?", f ? f->fn : NULL);
    RETURN(OBJ_VAL(cstr(buf)));
}

NATIVE(cb_repr) {
    UNUSED;
    ObjInstance* in = AS_INSTANCE(args[0]);
    char buf[80];
    snprintf(buf, sizeof buf, "<ffi callback slot %d>", in->foreign ? (int)(intptr_t)in->foreign - 1 : -1);
    RETURN(OBJ_VAL(cstr(buf)));
}

/* ------------------------------------------------------------------ */
/* memory                                                              */
/* ------------------------------------------------------------------ */

static bool intArg(Value v, const char* fname, int64_t* out) {
    if (!IS_INT(v)) return vm_raise(vm.typeError, "%s() expects an int, got %s", fname, valueTypeName(v));
    *out = AS_INT(v);
    return true;
}

/* the memory a read/write refers to: buffer + offset (checked) or raw address + offset */
static bool memAt(Value where, int64_t offset, int size, const char* fname, unsigned char** out) {
    if (isBuffer(where)) {
        BufData* b = (BufData*)AS_INSTANCE(where)->foreign;
        if (!b->ptr) return vm_raise(vm.valueError, "%s(): the buffer was freed", fname);
        if (offset < 0 || (b->size >= 0 && offset + size > b->size))
            return vm_raise(vm.indexError, "%s(): offset %lld out of range for a %lld-byte buffer", fname, (long long)offset, (long long)b->size);
        *out = b->ptr + offset;
        return true;
    }
    uintptr_t addr;
    if (IS_INT(where)) addr = (uintptr_t)AS_INT(where);
    else if (!objectAddress(where, &addr)) return vm_raise(vm.typeError, "%s() needs an address or a Buffer, not %s", fname, valueTypeName(where));
    if (addr == 0) return vm_raise(vm.valueError, "%s(): NULL pointer", fname);
    *out = (unsigned char*)addr + offset;
    return true;
}

/* alloc(size) */
NATIVE(f_alloc) {
    UNUSED;
    int64_t n;
    if (!intArg(args[0], "alloc", &n)) return false;
    if (n < 0 || n > ((int64_t)1 << 40)) return vm_raise(vm.valueError, "alloc(): bad size %lld", (long long)n);
    unsigned char* p = (unsigned char*)calloc((size_t)(n > 0 ? n : 1), 1);
    if (!p) return vm_raise(vm.ioError, "alloc(): out of memory");
    RETURN(makeBuffer(p, n, true));
}

/* buffer(data) copies a str or byte list (NUL-terminated); buffer(address, size) views memory */
NATIVE(f_buffer) {
    if (IS_INT(args[0])) {
        int64_t n = -1;
        if (argc > 1 && !IS_NIL(args[1]) && !intArg(args[1], "buffer", &n)) return false;
        RETURN(makeBuffer((unsigned char*)(uintptr_t)AS_INT(args[0]), n, false));
    }
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "buffer()", &data, &len)) return false;
    data[len] = '\0';
    RETURN(makeBuffer(data, len + (IS_STRING(args[0]) ? 1 : 0), true));
}

/* read(where, type, offset=0) */
NATIVE(f_read) {
    int t;
    int64_t off = 0;
    if (!typeArg(args[1], &t)) return false;
    if (argc > 2 && !intArg(args[2], "read", &off)) return false;
    if (t == FT_VOID) return vm_raise(vm.valueError, "read(): cannot read void");
    unsigned char* p;
    if (!memAt(args[0], off, typeSizes[t], "read", &p)) return false;
    RETURN(loadValue(p, t));
}

/* write(where, type, value, offset=0) */
NATIVE(f_write) {
    int t;
    int64_t off = 0;
    if (!typeArg(args[1], &t)) return false;
    if (argc > 3 && !intArg(args[3], "write", &off)) return false;
    unsigned char* p;
    if (!memAt(args[0], off, typeSizes[t], "write", &p)) return false;
    if (!storeValue(p, t, args[2], "write")) return false;
    RETURN(NIL_VAL);
}

/* string(where, n=nil, offset=0): a NUL-terminated (or n-byte) string */
NATIVE(f_string) {
    int64_t n = -1, off = 0;
    if (argc > 1 && !IS_NIL(args[1]) && !intArg(args[1], "string", &n)) return false;
    if (argc > 2 && !intArg(args[2], "string", &off)) return false;
    if (IS_NIL(args[0])) RETURN(NIL_VAL);
    unsigned char* p;
    if (!memAt(args[0], off, n > 0 ? (int)n : 0, "string", &p)) return false;
    if (n < 0) {
        int64_t limit = -1;
        if (isBuffer(args[0])) {
            BufData* b = (BufData*)AS_INSTANCE(args[0])->foreign;
            if (b->size >= 0) limit = b->size - off;
        }
        n = 0;
        while ((limit < 0 || n < limit) && p[n]) n++;
    }
    RETURN(OBJ_VAL(copyString((const char*)p, (int)n)));
}

/* tobytes(where, n, offset=0): n bytes as a list of ints */
NATIVE(f_tobytes) {
    int64_t n = -1, off = 0;
    if (argc > 1 && !IS_NIL(args[1]) && !intArg(args[1], "tobytes", &n)) return false;
    if (argc > 2 && !intArg(args[2], "tobytes", &off)) return false;
    if (n < 0) {
        if (!isBuffer(args[0]) || ((BufData*)AS_INSTANCE(args[0])->foreign)->size < 0)
            return vm_raise(vm.valueError, "tobytes(): give the number of bytes");
        n = ((BufData*)AS_INSTANCE(args[0])->foreign)->size - off;
    }
    unsigned char* p;
    if (!memAt(args[0], off, (int)n, "tobytes", &p)) return false;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int64_t i = 0; i < n; i++) listAppend(l, INT_VAL(p[i]));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(f_sizeof) {
    UNUSED;
    int t;
    if (!typeArg(args[0], &t)) return false;
    RETURN(INT_VAL(typeSizes[t]));
}

NATIVE(f_addressof) {
    UNUSED;
    uintptr_t a;
    if (IS_INT(args[0])) RETURN(args[0]);
    if (IS_STRING(args[0])) RETURN(INT_VAL((int64_t)(uintptr_t)AS_CSTRING(args[0])));
    if (!objectAddress(args[0], &a)) return vm_raise(vm.typeError, "addressof() needs a Buffer, function, callback or struct, not %s", valueTypeName(args[0]));
    RETURN(INT_VAL((int64_t)a));
}

NATIVE(f_errno) { UNUSED; RETURN(INT_VAL(savedErrno)); }
NATIVE(f_last_error) { UNUSED; RETURN(INT_VAL((int64_t)savedLastError)); }

NATIVE(buf_len) {
    UNUSED;
    BufData* b = (BufData*)AS_INSTANCE(args[0])->foreign;
    if (!b || b->size < 0) return vm_raise(vm.typeError, "this buffer has no known size");
    RETURN(INT_VAL(b->size));
}

NATIVE(buf_getitem) {
    UNUSED;
    int64_t i;
    if (!intArg(args[1], "Buffer[]", &i)) return false;
    BufData* b = (BufData*)AS_INSTANCE(args[0])->foreign;
    if (b && b->size >= 0 && i < 0) i += b->size;
    unsigned char* p;
    if (!memAt(args[0], i, 1, "Buffer[]", &p)) return false;
    RETURN(INT_VAL(*p));
}

NATIVE(buf_setitem) {
    UNUSED;
    int64_t i;
    if (!intArg(args[1], "Buffer[]", &i)) return false;
    if (!IS_INT(args[2]) || AS_INT(args[2]) < 0 || AS_INT(args[2]) > 255) return vm_raise(vm.valueError, "a byte must be an int in range(256)");
    BufData* b = (BufData*)AS_INSTANCE(args[0])->foreign;
    if (b && b->size >= 0 && i < 0) i += b->size;
    unsigned char* p;
    if (!memAt(args[0], i, 1, "Buffer[]", &p)) return false;
    *p = (unsigned char)AS_INT(args[2]);
    RETURN(NIL_VAL);
}

/* Buffer.read(type, offset=0) and friends: the module functions with the buffer first */
NATIVE(buf_read) { return f_read(argc, args, result); }
NATIVE(buf_write) { return f_write(argc, args, result); }
NATIVE(buf_string) { return f_string(argc, args, result); }
NATIVE(buf_tobytes) { return f_tobytes(argc, args, result); }

NATIVE(buf_free) {
    UNUSED;
    ObjInstance* in = AS_INSTANCE(args[0]);
    BufData* b = (BufData*)in->foreign;
    if (b && b->owned && b->ptr) {
        free(b->ptr);
        b->ptr = NULL;
        b->size = 0;
        defineValue(&in->fields, "address", INT_VAL(0));
        defineValue(&in->fields, "size", INT_VAL(0));
    }
    RETURN(NIL_VAL);
}

NATIVE(buf_repr) {
    UNUSED;
    BufData* b = (BufData*)AS_INSTANCE(args[0])->foreign;
    char buf[96];
    if (b && b->size >= 0) snprintf(buf, sizeof buf, "<ffi.Buffer %lld bytes at %p>", (long long)b->size, (void*)(b ? b->ptr : NULL));
    else snprintf(buf, sizeof buf, "<ffi.Buffer at %p>", (void*)(b ? b->ptr : NULL));
    RETURN(OBJ_VAL(cstr(buf)));
}

/* ------------------------------------------------------------------ */
/* libraries                                                           */
/* ------------------------------------------------------------------ */

/* _dlopen(path or nil, global=false) -> handle */
NATIVE(f_dlopen) {
    const char* path = NULL;
    if (argc > 0 && !IS_NIL(args[0])) {
        if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "library path must be a str");
        path = AS_CSTRING(args[0]);
    }
    bool global = argc > 1 && !isFalsey(args[1]);
    char err[512] = "";
    void* h = dynlib_openEx(path, global ? DYNLIB_GLOBAL : 0, err, sizeof err);
    if (!h) return vm_raise(vm.ioError, "%s", err[0] ? err : "cannot load library");
    RETURN(INT_VAL((int64_t)(uintptr_t)h));
}

NATIVE(f_dlsym) {
    UNUSED;
    if (!IS_INT(args[0]) || !IS_STRING(args[1])) return vm_raise(vm.typeError, "_dlsym(handle, name)");
    void* p = dynlib_symbol((void*)(uintptr_t)AS_INT(args[0]), AS_CSTRING(args[1]));
    RETURN(p ? INT_VAL((int64_t)(uintptr_t)p) : NIL_VAL);
}

NATIVE(f_dlclose) {
    UNUSED;
    if (IS_INT(args[0])) dynlib_close((void*)(uintptr_t)AS_INT(args[0]));
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* functions compiled in, so tests can check every ABI path without a */
/* C compiler: ffi._selftest(name) gives their addresses              */
/* ------------------------------------------------------------------ */

#include <stdarg.h>

typedef struct {
    int32_t x;
    double y;
    char tag[8];
} SelfPoint;

static int64_t st_add(int64_t a, int64_t b) { return a + b; }
static double st_mix(int a, double b, float c, int16_t d, double e, uint8_t f) {
    return a + 10 * b + 100 * (double)c + 1000 * d + 10000 * e + 100000.0 * f;
}
static float st_fmul(float a, float b) { return a * b; }
static double st_many(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, double x, double y, float z,
                      double w, double v, double u, double t, double s, double r, double q, int k) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i + 10 * j + 11 * x + 12 * y + 13 * (double)z +
           14 * w + 15 * v + 16 * u + 17 * t + 18 * s + 19 * r + 20 * q + 21 * k;
}
static const char* st_greet(const char* name) {
    static char buf[128];
    snprintf(buf, sizeof buf, "hello, %s", name ? name : "nobody");
    return buf;
}
static int st_sum_ints(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    va_end(ap);
    return s;
}
static double st_sum_mixed(int n, ...) {
    /* pairs: an int, then a double */
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; i++) {
        s += va_arg(ap, int);
        s += va_arg(ap, double);
    }
    va_end(ap);
    return s;
}
static int64_t st_apply(int64_t (*cb)(int64_t, int64_t), int64_t a, int64_t b) { return cb(a, b) * 2; }
static double st_apply_fp(double (*cb)(int32_t, double), int32_t n, double x) { return cb(n, x) + 0.5; }
static int st_apply_many(int (*cb)(int, int, int), int times) {
    int s = 0;
    for (int i = 0; i < times; i++) s += cb(i, i * 2, i * 3);
    return s;
}
static void st_fill(int32_t* out, int n) {
    for (int i = 0; i < n; i++) out[i] = i * i;
}
static double st_point(const SelfPoint* p) { return p->x + p->y + (p->tag[0] == 'A' ? 1000 : 0); }
static void st_move(SelfPoint* p, int dx) {
    p->x += dx;
    p->y *= 2;
    memcpy(p->tag, "moved", 6);
}
static uint8_t st_ubyte(void) { return 200; }
static int8_t st_sbyte(void) { return -5; }
static int32_t st_neg32(void) { return -7; }
static uint64_t st_umax(void) { return UINT64_MAX; }
static bool st_not(bool b) { return !b; }
static void* st_null(void) { return NULL; }
static int16_t st_short(int16_t a, uint16_t b, int8_t c) { return (int16_t)(a + b + c); }

NATIVE(f_selftest) {
    UNUSED;
    static const struct { const char* name; void* fn; } table[] = {
        {"add", (void*)st_add}, {"mix", (void*)st_mix}, {"fmul", (void*)st_fmul}, {"many", (void*)st_many},
        {"greet", (void*)st_greet}, {"sum_ints", (void*)st_sum_ints}, {"sum_mixed", (void*)st_sum_mixed},
        {"apply", (void*)st_apply}, {"apply_fp", (void*)st_apply_fp}, {"apply_many", (void*)st_apply_many},
        {"fill", (void*)st_fill}, {"point", (void*)st_point}, {"move", (void*)st_move}, {"ubyte", (void*)st_ubyte},
        {"sbyte", (void*)st_sbyte}, {"neg32", (void*)st_neg32}, {"umax", (void*)st_umax}, {"not", (void*)st_not},
        {"null", (void*)st_null}, {"short", (void*)st_short}, {NULL, NULL}};
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "_selftest(name)");
    for (int i = 0; table[i].name; i++)
        if (!strcmp(table[i].name, AS_CSTRING(args[0]))) RETURN(INT_VAL((int64_t)(uintptr_t)table[i].fn));
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* the module                                                          */
/* ------------------------------------------------------------------ */

static ObjModule* initFfi(void) {
    ObjString* name = cstr("ffi");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    cfuncClass = defineNativeClass(g, "CFunction", NULL);
    bufferClass = defineNativeClass(g, "Buffer", NULL);
    callbackClass = defineNativeClass(g, "Callback", NULL);
    vm_addObjRoot((Obj**)&cfuncClass);
    vm_addObjRoot((Obj**)&bufferClass);
    vm_addObjRoot((Obj**)&callbackClass);
    cbFns = newList();
    vm_addObjRoot((Obj**)&cbFns);
    pendingError = NIL_VAL;
    vm_addValueRoot(&pendingError);

    defineNative(&cfuncClass->methods, "__call__", fn_call, 1, -1);
    defineNative(&cfuncClass->methods, "__repr__", fn_repr, 1, 1);
    defineNative(&callbackClass->methods, "free", cb_free, 1, 1);
    defineNative(&callbackClass->methods, "__repr__", cb_repr, 1, 1);
    Table* bm = &bufferClass->methods;
    defineNative(bm, "read", buf_read, 2, 3);
    defineNative(bm, "write", buf_write, 3, 4);
    defineNative(bm, "string", buf_string, 1, 3);
    defineNative(bm, "tobytes", buf_tobytes, 1, 3);
    defineNative(bm, "free", buf_free, 1, 1);
    defineNative(bm, "__len__", buf_len, 1, 1);
    defineNative(bm, "__getitem__", buf_getitem, 2, 2);
    defineNative(bm, "__setitem__", buf_setitem, 3, 3);
    defineNative(bm, "__repr__", buf_repr, 1, 1);

    defineNative(g, "_dlopen", f_dlopen, 0, 2);
    defineNative(g, "_dlsym", f_dlsym, 2, 2);
    defineNative(g, "_dlclose", f_dlclose, 1, 1);
    defineNative(g, "_func", f_func, 5, 5);
    defineNative(g, "_callback", f_callback, 3, 3);
    defineNative(g, "_selftest", f_selftest, 1, 1);
    defineNative(g, "alloc", f_alloc, 1, 1);
    defineNative(g, "buffer", f_buffer, 1, 2);
    defineNative(g, "read", f_read, 2, 3);
    defineNative(g, "write", f_write, 3, 4);
    defineNative(g, "string", f_string, 1, 3);
    defineNative(g, "tobytes", f_tobytes, 1, 3);
    defineNative(g, "sizeof", f_sizeof, 1, 1);
    defineNative(g, "addressof", f_addressof, 1, 1);
    defineNative(g, "errno", f_errno, 0, 0);
    defineNative(g, "last_error", f_last_error, 0, 0);
#ifdef FFI_NONE
    defineValue(g, "supported", BOOL_VAL(false));
#else
    defineValue(g, "supported", BOOL_VAL(true));
#endif
    defineValue(g, "platform", OBJ_VAL(cstr(FFI_PLATFORM)));
    vm_pop();
    vm_pop();
    return m;
}

void registerFfi(void) { registerNativeModule("ffi", initFfi); }
