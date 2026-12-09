#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "table.h"
#include "vm.h"

#define ALLOCATE_OBJ(type, objectType) (type*)allocateObject(sizeof(type), objectType)

static Obj* allocateObject(size_t size, ObjType type) {
    Obj* object = (Obj*)reallocate(NULL, 0, size);
    object->type = type;
    object->marked = false;
    object->next = vm.objects;
    vm.objects = object;
    return object;
}

static uint32_t hashString(const char* key, int length) {
    uint32_t hash = 2166136261u;
    for (int i = 0; i < length; i++) {
        hash ^= (uint8_t)key[i];
        hash *= 16777619;
    }
    return hash;
}

static ObjString* allocateString(const char* chars, int length, uint32_t hash) {
    ObjString* s = (ObjString*)allocateObject(sizeof(ObjString) + length + 1, OBJ_STRING);
    s->length = length;
    s->hash = hash;
    memcpy(s->chars, chars, length);
    s->chars[length] = '\0';
    s->cpLength = utf8Count(chars, length);
    vm_pushRoot(OBJ_VAL(s));
    tableSet(&vm.strings, OBJ_VAL(s), NIL_VAL);
    vm_popRoot();
    return s;
}

ObjString* copyString(const char* chars, int length) {
    uint32_t hash = hashString(chars, length);
    ObjString* interned = tableFindString(&vm.strings, chars, length, hash);
    if (interned != NULL) return interned;
    return allocateString(chars, length, hash);
}

ObjString* takeString(char* chars, int length) {
    ObjString* s = copyString(chars, length);
    free(chars);
    return s;
}

ObjString* cstr(const char* chars) {
    return copyString(chars, (int)strlen(chars));
}

ObjList* newList(void) {
    ObjList* l = ALLOCATE_OBJ(ObjList, OBJ_LIST);
    initValueArray(&l->items);
    return l;
}

void listAppend(ObjList* list, Value v) {
    vm_pushRoot(v);
    writeValueArray(&list->items, v);
    vm_popRoot();
}

ObjDict* newDict(void) {
    ObjDict* d = ALLOCATE_OBJ(ObjDict, OBJ_DICT);
    initTable(&d->table);
    return d;
}

ObjFunction* newFunction(ObjModule* module) {
    ObjFunction* f = ALLOCATE_OBJ(ObjFunction, OBJ_FUNCTION);
    f->arity = 0;
    f->numDefaults = 0;
    f->hasRest = false;
    f->isMethod = false;
    f->hasKwargs = false;
    f->isGenerator = false;
    f->kwOnlyCount = 0;
    f->kwDefaults = 0;
    f->simpleParams = true;
    f->nativeCode = NULL;
    f->upvalueCount = 0;
    f->name = NULL;
    f->paramNames = NULL;
    f->doc = NULL;
    f->annotations = NULL;
    f->module = module;
    f->ownerClass = NULL;
    initChunk(&f->chunk);
    return f;
}

ObjClosure* newClosure(ObjFunction* function) {
    vm_pushRoot(OBJ_VAL(function));
    ObjUpvalue** upvalues = ALLOCATE(ObjUpvalue*, function->upvalueCount);
    for (int i = 0; i < function->upvalueCount; i++) upvalues[i] = NULL;
    ObjClosure* c = ALLOCATE_OBJ(ObjClosure, OBJ_CLOSURE);
    vm_popRoot();
    c->function = function;
    c->upvalues = upvalues;
    c->upvalueCount = function->upvalueCount;
    c->defaults = NULL;
    c->numDefaults = 0;
    return c;
}

ObjUpvalue* newUpvalue(Value* slot) {
    ObjUpvalue* u = ALLOCATE_OBJ(ObjUpvalue, OBJ_UPVALUE);
    u->closed = NIL_VAL;
    u->location = slot;
    u->next = NULL;
    u->owner = NULL;
    return u;
}

ObjNative* newNative(NativeFn function, const char* name, int minArgs, int maxArgs) {
    ObjNative* n = ALLOCATE_OBJ(ObjNative, OBJ_NATIVE);
    n->function = function;
    n->name = name;
    n->minArgs = minArgs;
    n->maxArgs = maxArgs;
    return n;
}

ObjClass* newClass(ObjString* name) {
    vm_pushRoot(OBJ_VAL(name));
    ObjClass* k = ALLOCATE_OBJ(ObjClass, OBJ_CLASS);
    vm_popRoot();
    k->name = name;
    k->superclass = NULL;
    k->hasProperties = false;
    k->hasSetattr = false;
    k->hasTruth = false;
    k->hasHash = false;
    initTable(&k->methods);
    return k;
}

ObjInstance* newInstance(ObjClass* klass) {
    vm_pushRoot(OBJ_VAL(klass));
    ObjInstance* in = ALLOCATE_OBJ(ObjInstance, OBJ_INSTANCE);
    vm_popRoot();
    in->klass = klass;
    in->foreign = NULL;
    in->foreignFree = NULL;
    initTable(&in->fields);
    return in;
}

ObjBoundMethod* newBoundMethod(Value receiver, Value method) {
    vm_pushRoot(receiver);
    vm_pushRoot(method);
    ObjBoundMethod* b = ALLOCATE_OBJ(ObjBoundMethod, OBJ_BOUND_METHOD);
    vm_popRoot();
    vm_popRoot();
    b->receiver = receiver;
    b->method = method;
    return b;
}

ObjModule* newModule(ObjString* name, ObjString* path) {
    vm_pushRoot(OBJ_VAL(name));
    if (path) vm_pushRoot(OBJ_VAL(path));
    ObjModule* m = ALLOCATE_OBJ(ObjModule, OBJ_MODULE);
    if (path) vm_popRoot();
    vm_popRoot();
    m->name = name;
    m->path = path;
    initTable(&m->globals);
    return m;
}

/* exact even at the edges of int64 (the difference is taken unsigned) */
static int64_t computeRangeLength(int64_t start, int64_t stop, int64_t step) {
    uint64_t diff, s;
    if (step > 0 && start < stop) {
        diff = (uint64_t)stop - (uint64_t)start;
        s = (uint64_t)step;
    } else if (step < 0 && start > stop) {
        diff = (uint64_t)start - (uint64_t)stop;
        s = (uint64_t)0 - (uint64_t)step;
    } else {
        return 0;
    }
    uint64_t n = (diff - 1) / s + 1;
    return n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
}

ObjRange* newRange(int64_t start, int64_t stop, int64_t step) {
    ObjRange* r = ALLOCATE_OBJ(ObjRange, OBJ_RANGE);
    r->start = start;
    r->stop = stop;
    r->step = step;
    r->length = computeRangeLength(start, stop, step);
    return r;
}

ObjIterator* newIterator(Value source) {
    vm_pushRoot(source);
    ObjIterator* it = ALLOCATE_OBJ(ObjIterator, OBJ_ITERATOR);
    vm_popRoot();
    it->source = source;
    it->index = 0;
    return it;
}

ObjTuple* newTuple(int count, const Value* items) {
    /* the items must stay reachable elsewhere until this returns */
    Value* values = count > 0 ? ALLOCATE(Value, count) : NULL;
    for (int i = 0; i < count; i++) values[i] = items ? items[i] : NIL_VAL;
    ObjTuple* t = ALLOCATE_OBJ(ObjTuple, OBJ_TUPLE);
    t->items.values = values;
    t->items.capacity = count;
    t->items.count = count;
    return t;
}

ObjSet* newSet(void) {
    ObjSet* s = ALLOCATE_OBJ(ObjSet, OBJ_SET);
    initTable(&s->table);
    return s;
}

ObjGenerator* newGenerator(ObjClosure* closure) {
    vm_pushRoot(OBJ_VAL(closure));
    ObjGenerator* g = ALLOCATE_OBJ(ObjGenerator, OBJ_GENERATOR);
    vm_popRoot();
    g->closure = closure;
    g->ip = closure->function->chunk.code;
    g->state = GEN_CREATED;
    g->stack = NULL;
    g->stackCount = g->stackCapacity = 0;
    g->openUpvalues = NULL;
    g->handlers = NULL;
    g->handlerCount = g->handlerCapacity = 0;
    return g;
}

int64_t rangeLength(ObjRange* r) { return r->length; }

bool classIsSubclass(ObjClass* klass, ObjClass* base) {
    for (ObjClass* k = klass; k != NULL; k = k->superclass)
        if (k == base) return true;
    return false;
}

Value classFindMethod(ObjClass* klass, ObjString* name, bool* found) {
    Value v;
    for (ObjClass* k = klass; k != NULL; k = k->superclass) {
        if (tableGetStr(&k->methods, name, &v)) {
            *found = true;
            return v;
        }
    }
    *found = false;
    return NIL_VAL;
}

/* ---------- utf-8 ---------- */

int utf8Decode(const char* s, int len, int* outCp) {
    const unsigned char* u = (const unsigned char*)s;
    if (len <= 0) { *outCp = 0; return 0; }
    if (u[0] < 0x80) { *outCp = u[0]; return 1; }
    if ((u[0] & 0xE0) == 0xC0 && len >= 2) { *outCp = ((u[0] & 0x1F) << 6) | (u[1] & 0x3F); return 2; }
    if ((u[0] & 0xF0) == 0xE0 && len >= 3) {
        *outCp = ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
        return 3;
    }
    if ((u[0] & 0xF8) == 0xF0 && len >= 4) {
        *outCp = ((u[0] & 0x07) << 18) | ((u[1] & 0x3F) << 12) | ((u[2] & 0x3F) << 6) | (u[3] & 0x3F);
        return 4;
    }
    *outCp = u[0];
    return 1;
}

int utf8Encode(int cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

int utf8Count(const char* s, int len) {
    int count = 0;
    for (int i = 0; i < len; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) count++;
    return count;
}

int utf8Offset(ObjString* s, int64_t cpIndex) {
    if (s->cpLength == s->length) return (int)cpIndex;
    int i = 0;
    int64_t cp = 0;
    while (i < s->length && cp < cpIndex) {
        i++;
        while (i < s->length && ((unsigned char)s->chars[i] & 0xC0) == 0x80) i++;
        cp++;
    }
    return i;
}
