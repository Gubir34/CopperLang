#ifndef COPPER_OBJECT_H
#define COPPER_OBJECT_H

#include "common.h"
#include "value.h"
#include "table.h"
#include "chunk.h"

typedef enum {
    OBJ_STRING,
    OBJ_LIST,
    OBJ_DICT,
    OBJ_FUNCTION,
    OBJ_CLOSURE,
    OBJ_UPVALUE,
    OBJ_NATIVE,
    OBJ_CLASS,
    OBJ_INSTANCE,
    OBJ_BOUND_METHOD,
    OBJ_MODULE,
    OBJ_RANGE,
    OBJ_ITERATOR,
    OBJ_TUPLE,
    OBJ_SET,
    OBJ_GENERATOR,
} ObjType;

struct Obj {
    ObjType type;
    bool marked;
    struct Obj* next;
};

struct ObjString {
    Obj obj;
    int length;        /* bytes */
    int cpLength;      /* utf-8 code points */
    uint32_t hash;
    char chars[];
};

typedef struct {
    Obj obj;
    ValueArray items;
} ObjList;

/* a tuple is laid out like a list (only its type differs), so code that only reads the items
   handles both through AS_LIST; tuples are never changed after they are built */
typedef ObjList ObjTuple;

typedef struct {
    Obj obj;
    Table table;     /* the members are the keys */
} ObjSet;

typedef struct {
    Obj obj;
    Table table;
} ObjDict;

typedef struct ObjModule ObjModule;

typedef struct {
    Obj obj;
    int arity;           /* number of positional parameters (excluding *rest) */
    int numDefaults;     /* trailing positional params that have defaults */
    bool hasRest;        /* *args collects extra positionals */
    bool isMethod;       /* defined in a class body: slot 0 is self */
    bool hasKwargs;      /* **kwargs collects extra keyword arguments */
    bool isGenerator;    /* contains yield: a call returns a generator */
    bool simpleParams;   /* no *rest, keyword-only parameters or **kwargs */
    int kwOnlyCount;     /* keyword-only parameters (after *rest or a bare *) */
    uint64_t kwDefaults; /* bit i: keyword-only parameter i has a default */
    int upvalueCount;
    Chunk chunk;
    ObjString* name;
    ObjString** paramNames;  /* paramSlots() entries: positional, *rest, keyword-only, **kwargs */
    ObjString* doc;          /* the docstring, or NULL */
    ObjDict* annotations;    /* parameter (and "return") annotations as source text, or NULL */
    ObjModule* module;
    struct ObjClass* ownerClass;  /* set for methods, used by super */
    void* nativeCode;    /* compiled C version (copper build --native), or NULL */
} ObjFunction;

typedef struct ObjUpvalue {
    Obj obj;
    Value* location;
    Value closed;
    struct ObjUpvalue* next;
    Obj* owner;          /* the suspended generator whose saved stack location points into */
} ObjUpvalue;

typedef struct {
    Obj obj;
    ObjFunction* function;
    ObjUpvalue** upvalues;
    int upvalueCount;
    Value* defaults;
    int numDefaults;
} ObjClosure;

/* Natives return false when they raised an exception (via vm_raise*). */
typedef bool (*NativeFn)(int argc, Value* args, Value* result);

typedef struct {
    Obj obj;
    NativeFn function;
    const char* name;
    int minArgs;   /* -1 = unchecked */
    int maxArgs;   /* -1 = variadic */
} ObjNative;

typedef struct ObjClass {
    Obj obj;
    ObjString* name;
    struct ObjClass* superclass;
    Table methods;   /* methods and class attributes */
    bool hasProperties;  /* some method-table entry (here or inherited) is a property */
    bool hasSetattr;     /* __setattr__ defined here or inherited: attribute stores go through it */
    bool hasTruth;       /* __bool__ or __len__ defined here or inherited: they decide truth */
    bool hasHash;        /* __hash__ defined here or inherited: dict/set keys use __hash__ and __eq__ */
} ObjClass;

typedef void (*ForeignFree)(void* data);

typedef struct {
    Obj obj;
    ObjClass* klass;
    Table fields;
    void* foreign;          /* native payload (gui widgets, ...) */
    ForeignFree foreignFree;
} ObjInstance;

typedef struct {
    Obj obj;
    Value receiver;
    Value method;   /* closure or native */
} ObjBoundMethod;

struct ObjModule {
    Obj obj;
    ObjString* name;
    ObjString* path;
    Table globals;
};

typedef struct {
    Obj obj;
    int64_t start, stop, step;
    int64_t length;   /* number of items, computed once */
} ObjRange;

typedef struct {
    Obj obj;
    Value source;
    int64_t index;    /* element index or byte offset for strings */
} ObjIterator;

typedef enum { GEN_CREATED, GEN_SUSPENDED, GEN_RUNNING, GEN_DONE } GenState;

/* try blocks open in a suspended generator: stack position relative to its frame */
typedef struct {
    uint8_t* ip;
    int stackOffset;
} GenHandler;

/* a generator keeps its frame's stack slice (slot 0 onwards) while it is suspended; it is
   copied back onto the VM stack when the generator resumes */
typedef struct ObjGenerator {
    Obj obj;
    ObjClosure* closure;
    uint8_t* ip;
    GenState state;
    Value* stack;
    int stackCount, stackCapacity;
    ObjUpvalue* openUpvalues;   /* upvalues pointing into stack, highest first */
    GenHandler* handlers;
    int handlerCount, handlerCapacity;
} ObjGenerator;

#define OBJ_TYPE(v)        (AS_OBJ(v)->type)
static inline bool isObjType(Value v, ObjType t) { return IS_OBJ(v) && AS_OBJ(v)->type == t; }

#define IS_STRING(v)       isObjType(v, OBJ_STRING)
#define IS_LIST(v)         isObjType(v, OBJ_LIST)
#define IS_DICT(v)         isObjType(v, OBJ_DICT)
#define IS_FUNCTION(v)     isObjType(v, OBJ_FUNCTION)
#define IS_CLOSURE(v)      isObjType(v, OBJ_CLOSURE)
#define IS_NATIVE(v)       isObjType(v, OBJ_NATIVE)
#define IS_CLASS(v)        isObjType(v, OBJ_CLASS)
#define IS_INSTANCE(v)     isObjType(v, OBJ_INSTANCE)
#define IS_BOUND_METHOD(v) isObjType(v, OBJ_BOUND_METHOD)
#define IS_MODULE(v)       isObjType(v, OBJ_MODULE)
#define IS_RANGE(v)        isObjType(v, OBJ_RANGE)
#define IS_ITERATOR(v)     isObjType(v, OBJ_ITERATOR)
#define IS_TUPLE(v)        isObjType(v, OBJ_TUPLE)
#define IS_SET(v)          isObjType(v, OBJ_SET)
#define IS_GENERATOR(v)    isObjType(v, OBJ_GENERATOR)
/* list or tuple: the items are AS_LIST(v)->items */
static inline bool isSequence(Value v) { return IS_OBJ(v) && (AS_OBJ(v)->type == OBJ_LIST || AS_OBJ(v)->type == OBJ_TUPLE); }
#define IS_SEQ(v)          isSequence(v)

#define AS_STRING(v)       ((ObjString*)AS_OBJ(v))
#define AS_CSTRING(v)      (((ObjString*)AS_OBJ(v))->chars)
#define AS_LIST(v)         ((ObjList*)AS_OBJ(v))
#define AS_DICT(v)         ((ObjDict*)AS_OBJ(v))
#define AS_FUNCTION(v)     ((ObjFunction*)AS_OBJ(v))
#define AS_CLOSURE(v)      ((ObjClosure*)AS_OBJ(v))
#define AS_NATIVE(v)       ((ObjNative*)AS_OBJ(v))
#define AS_CLASS(v)        ((ObjClass*)AS_OBJ(v))
#define AS_INSTANCE(v)     ((ObjInstance*)AS_OBJ(v))
#define AS_BOUND_METHOD(v) ((ObjBoundMethod*)AS_OBJ(v))
#define AS_MODULE(v)       ((ObjModule*)AS_OBJ(v))
#define AS_RANGE(v)        ((ObjRange*)AS_OBJ(v))
#define AS_ITERATOR(v)     ((ObjIterator*)AS_OBJ(v))
#define AS_TUPLE(v)        ((ObjTuple*)AS_OBJ(v))
#define AS_SET(v)          ((ObjSet*)AS_OBJ(v))
#define AS_GENERATOR(v)    ((ObjGenerator*)AS_OBJ(v))

ObjString* copyString(const char* chars, int length);
ObjString* takeString(char* chars, int length);  /* takes ownership of malloc'd buffer (length+1) */
ObjString* cstr(const char* chars);
ObjList* newList(void);
ObjDict* newDict(void);
ObjFunction* newFunction(ObjModule* module);
ObjClosure* newClosure(ObjFunction* function);
ObjUpvalue* newUpvalue(Value* slot);
ObjNative* newNative(NativeFn function, const char* name, int minArgs, int maxArgs);
ObjClass* newClass(ObjString* name);
ObjInstance* newInstance(ObjClass* klass);
ObjBoundMethod* newBoundMethod(Value receiver, Value method);
ObjModule* newModule(ObjString* name, ObjString* path);
ObjRange* newRange(int64_t start, int64_t stop, int64_t step);
ObjIterator* newIterator(Value source);
ObjTuple* newTuple(int count, const Value* items);   /* items may be NULL: count nils */
ObjSet* newSet(void);
ObjGenerator* newGenerator(ObjClosure* closure);
/* stack slots taken by a function's parameters (not counting slot 0) */
static inline int paramSlots(ObjFunction* f) {
    return f->arity + (f->hasRest ? 1 : 0) + f->kwOnlyCount + (f->hasKwargs ? 1 : 0);
}

void listAppend(ObjList* list, Value v);
int64_t rangeLength(ObjRange* r);
bool classIsSubclass(ObjClass* klass, ObjClass* base);
Value classFindMethod(ObjClass* klass, ObjString* name, bool* found);

/* utf-8 helpers */
int utf8Decode(const char* s, int len, int* outCp);  /* returns byte length of sequence */
int utf8Encode(int cp, char* out);
int utf8Count(const char* s, int len);
int utf8Offset(ObjString* s, int64_t cpIndex);       /* byte offset of code point index */

#endif
