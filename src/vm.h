#ifndef COPPER_VM_H
#define COPPER_VM_H

#include "common.h"
#include "object.h"
#include "table.h"
#include "value.h"

/* limits: small boards (COPPER_EMBEDDED builds) define smaller ones */
#ifndef FRAMES_MAX
#define FRAMES_MAX 2048
#endif
#ifndef STACK_MAX
#define STACK_MAX (FRAMES_MAX * 64)
#endif
#ifndef HANDLERS_MAX
#define HANDLERS_MAX 512
#endif
/* the heap may grow to this before the first collection */
#ifndef GC_MIN_HEAP
#define GC_MIN_HEAP (1024 * 1024)
#endif

typedef struct {
    ObjClosure* closure;
    uint8_t* ip;
    Value* slots;
    ObjGenerator* generator;   /* the generator running in this frame, or NULL */
} CallFrame;

/* ---- interface for natively compiled code (see native.c, which emits the same layout) ---- */
#define COPPER_NATIVE_ABI 5
typedef struct {
    void* frame;        /* CallFrame* */
    Value* slots;
    Value* k;           /* constants */
    uint8_t* code;      /* bytecode (operands, line info, handler targets) */
    Value** sp;         /* &vm.stackTop */
    uint8_t** ip;       /* &frame->ip (kept current for tracebacks) */
} NativeCtx;
typedef bool (*NativeCodeFn)(const NativeCtx* ctx);
/* per-site cache of a global lookup, owned by the generated code */
typedef struct {
    void* table;        /* where the name was found: the module's globals or the builtins */
    void* globals;      /* for a builtin: the module globals that did not have it ... */
    uint32_t version;   /* ... and their version then */
    int32_t index;      /* entry index */
} GlobalCache;
typedef struct {
    int abi;
    int valueSize;
    bool (*exec)(void* frame, uint8_t* ip);   /* any instruction, through the interpreter */
    int (*handle)(void* frame);
    bool (*falsey)(Value v);
    int (*iterNext)(Value iter, Value* out);
    /* direct versions of frequent instructions; names are ObjString* constants */
    bool (*call)(void* frame, int argc);
    bool (*invoke)(void* frame, void* name, int argc);
    bool (*ret)(void* frame);
    bool (*getGlobal)(void* frame, void* name, GlobalCache* cache);
    bool (*setGlobal)(void* frame, void* name);
    bool (*getAttr)(void* name);
    bool (*setAttr)(void* name);
    bool (*getIndex)(void);
    bool (*setIndex)(void);
    Value (*getUpvalue)(void* frame, int index);
    void (*setUpvalue)(void* frame, int index, Value v);
    int* frameCount;   /* for the inline return of functions without closures or try */
    /* Values by pointer, for code that does not pass structs the C way (LLVM IR) */
    bool (*falseyP)(const Value* v);
    int (*iterNextP)(const Value* iter, Value* out);
    void (*getUpvalueP)(void* frame, int index, Value* out);
    void (*setUpvalueP)(void* frame, int index, const Value* v);
} NativeAPI;
const NativeAPI* vm_nativeApi(void);

typedef struct {
    int frameCount;
    uint8_t* ip;
    Value* stackTop;
} Handler;

typedef enum {
    INTERPRET_OK,
    INTERPRET_COMPILE_ERROR,
    INTERPRET_RUNTIME_ERROR,
} InterpretResult;

typedef struct {
    CallFrame frames[FRAMES_MAX];
    int frameCount;

    Value* stack;
    Value* stackTop;

    Handler handlers[HANDLERS_MAX];
    int handlerCount;

    Table strings;        /* interned strings */
    Table builtins;
    Table modules;        /* name -> ObjModule */
    Table bundled;        /* name -> ObjFunction (modules embedded by `copper build`) */
    Table stringMethods;
    Table listMethods;
    Table dictMethods;
    Table tupleMethods;
    Table setMethods;
    Table generatorMethods;
    ObjString* initString;
    ObjString* mainString;
    ObjString* fgetString;
    ObjString* fsetString;
    ObjClass* propertyClass;
    ObjClass* sliceClass;
    ObjClass* staticMethodClass;
    ObjClass* classMethodClass;
    ObjClass* objectClass;
    ObjUpvalue* openUpvalues;

    /* exceptions */
    Value exception;
    char* traceback;

    /* keyword args for the native currently being called (or NULL) */
    ObjDict* kwargs;

    /* builtin error classes */
    ObjClass* errorClass;
    ObjClass* typeError;
    ObjClass* valueError;
    ObjClass* indexError;
    ObjClass* keyError;
    ObjClass* zeroDivError;
    ObjClass* nameError;
    ObjClass* attrError;
    ObjClass* ioError;
    ObjClass* importError;
    ObjClass* assertError;
    ObjClass* recursionError;
    ObjClass* stopIteration;
    ObjClass* keyboardInterrupt;
    /* hooks a port may set: pollInterrupt() is asked now and then while loops run (true raises
       KeyboardInterrupt, e.g. Ctrl-C on a board's console); readLine() reads a line for input()
       (a malloc'd string without the newline, NULL at the end of input) */
    bool (*pollInterrupt)(void);
    int pollCountdown;
    char* (*readLine)(const char* prompt);

    ObjList* argv;
    char* mainDir;        /* directory of the main script, for imports */
    bool replMode;

    /* GC */
    size_t bytesAllocated;
    size_t nextGC;
    Obj* objects;
    int grayCount;
    int grayCapacity;
    Obj** grayStack;
    Value tempRoots[256];
    int tempRootCount;
    /* static C pointers native modules keep (classes, caches): marked on every GC */
    /* a __hash__ or __eq__ run from inside a dict/set operation raised: the table operation
       was abandoned and the exception is in vm.exception; consumed by callNative and the
       opcodes that touch tables */
    bool hookError;
    Obj** objRoots[64];
    int objRootCount;
    Value* valueRoots[32];
    int valueRootCount;
} VM;

extern VM vm;

void initVM(int argc, char** argv);
void freeVM(void);
InterpretResult interpret(const char* source, const char* path);
InterpretResult runMainFunction(ObjFunction* function);
ObjModule* newMainModule(const char* path);

void vm_push(Value value);
Value vm_pop(void);
Value vm_peek(int distance);
void vm_pushRoot(Value v);
void vm_popRoot(void);
/* register a static pointer that must survive GC for the rest of the run */
void vm_addObjRoot(Obj** slot);
void vm_addValueRoot(Value* slot);
/* dict/set keys whose class defines __hash__ (see vm.hookError) */
bool vm_instanceHash(Value v, uint32_t* out);
bool vm_userHash(Value v, Value* out, bool* found);
bool vm_callDunder0(Value v, const char* name, Value* out, bool* found);
/* slice objects: what a[start:stop:step] hands to an instance's __getitem__ */
Value vm_makeSlice(Value start, Value stop, Value step);
bool vm_isSlice(Value v);
void vm_sliceParts(Value slice, Value* start, Value* stop, Value* step);
bool vm_sliceIndices(Value vstart, Value vstop, Value vstep, int64_t len, int64_t* start, int64_t* stop, int64_t* step);
bool vm_hookEquals(Value a, Value b);
void vm_tableChangedError(void);

/* Call any callable from native code. Returns false if an exception escaped. */
bool vm_call(Value callee, int argc, Value* args, Value* result);
bool vm_callMethod(Value receiver, ObjString* name, int argc, Value* args, Value* result);
/* a dict, or a mapping (keys() and []) copied into a new one; pushed as a temporary root */
ObjDict* vm_mappingAsDict(Value m, bool* notMapping);

/* Raise an exception of class cls. Always returns false for convenient `return vm_raise(...)`. */
bool vm_raise(ObjClass* cls, const char* fmt, ...);
bool vm_raiseValue(Value exc);
void vm_printException(void);

/* Conversions that may call user code (__str__). NULL on exception. */
ObjString* vm_toString(Value v);
ObjString* vm_repr(Value v);

/* Attribute / iteration helpers usable from natives */
bool vm_getAttr(Value obj, ObjString* name, Value* out);
bool vm_setAttr(Value obj, ObjString* name, Value value);
bool vm_iterToList(Value iterable, ObjList** out);
/* iteration step by step: getIter makes an iterator, iterNext returns 1 (item), 0 (done), -1 (error) */
bool vm_getIter(Value iterable, Value* out);
int vm_iterNext(Value iterator, Value* out);
/* resumes a generator, sending it a value: 1 = yielded *out, 0 = finished (*out = return value), -1 = error */
int vm_resumeGenerator(ObjGenerator* g, Value sent, Value* out);
void vm_closeGenerator(ObjGenerator* g);
bool vm_compare(Value a, Value b, int* out);  /* -1, 0, 1 */
bool vm_binaryOp(uint8_t op, Value a, Value b, Value* out);   /* op: OP_ADD ... OP_SHR */
int vm_truth(Value v);   /* 1 true, 0 false, -1 exception (from __bool__ / __len__) */
ObjString* vm_format(Value v, ObjString* spec);              /* format(v, spec); NULL on exception */
bool vm_equals(Value a, Value b, bool* out);

void defineNative(Table* table, const char* name, NativeFn fn, int minArgs, int maxArgs);
void defineValue(Table* table, const char* name, Value value);
bool vm_isProperty(Value v);
void vm_classSetMember(ObjClass* k, ObjString* name, Value value);
/* defines a property on a native class; setter may be NULL (read-only) */
void defineProperty(ObjClass* k, const char* name, NativeFn getter, NativeFn setter);
ObjClass* defineNativeClass(Table* table, const char* name, ObjClass* super);

/* modules */
typedef ObjModule* (*NativeModuleInit)(void);
void registerNativeModule(const char* name, NativeModuleInit init);
ObjModule* vm_import(ObjString* name);
ObjModule* vm_importFrom(ObjString* name, const char* fromDir);
bool vm_isNativeModule(const char* name);   /* built in: native or embedded standard library */
/* Compile and run CopperLang source inside an existing module (used by native modules' preludes). */
bool vm_runSourceInModule(const char* source, const char* path, ObjModule* module);
/* runs a compiled top-level function in module (its functions are bound to it first) */
bool vm_runModuleFunction(ObjFunction* fn, ObjModule* module);

void initBuiltins(void);

#endif
