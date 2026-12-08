#ifndef COPPER_VM_H
#define COPPER_VM_H

#include "common.h"
#include "object.h"
#include "table.h"
#include "value.h"

#define FRAMES_MAX 2048
#define STACK_MAX (FRAMES_MAX * 64)
#define HANDLERS_MAX 512

typedef struct {
    ObjClosure* closure;
    uint8_t* ip;
    Value* slots;
} CallFrame;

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
    ObjString* initString;
    ObjString* mainString;
    ObjString* fgetString;
    ObjString* fsetString;
    ObjClass* propertyClass;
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

/* Call any callable from native code. Returns false if an exception escaped. */
bool vm_call(Value callee, int argc, Value* args, Value* result);
bool vm_callMethod(Value receiver, ObjString* name, int argc, Value* args, Value* result);

/* Raise an exception of class cls. Always returns false for convenient `return vm_raise(...)`. */
bool vm_raise(ObjClass* cls, const char* fmt, ...);
bool vm_raiseValue(Value exc);
void vm_printException(void);

/* Conversions that may call user code (__str__). NULL on exception. */
ObjString* vm_toString(Value v);
ObjString* vm_repr(Value v);

/* Attribute / iteration helpers usable from natives */
bool vm_getAttr(Value obj, ObjString* name, Value* out);
bool vm_iterToList(Value iterable, ObjList** out);
bool vm_compare(Value a, Value b, int* out);  /* -1, 0, 1 */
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
/* Compile and run CopperLang source inside an existing module (used by native modules' preludes). */
bool vm_runSourceInModule(const char* source, const char* path, ObjModule* module);

void initBuiltins(void);

#endif
