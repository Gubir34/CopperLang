#include <stdio.h>
#include <stdlib.h>

#include "memory.h"
#include "compiler.h"
#include "vm.h"

#define GC_HEAP_GROW_FACTOR 2

void* reallocate(void* pointer, size_t oldSize, size_t newSize) {
    vm.bytesAllocated += newSize;
    vm.bytesAllocated -= oldSize;
#ifdef COPPER_STRESS_GC
    if (newSize > oldSize) collectGarbage();
#else
    if (newSize > oldSize && vm.bytesAllocated > vm.nextGC) collectGarbage();
#endif
    if (newSize == 0) {
        free(pointer);
        return NULL;
    }
    void* result = realloc(pointer, newSize);
    if (result == NULL && newSize > oldSize) {
        collectGarbage();   /* small boards: free what can be freed, then try again */
        result = realloc(pointer, newSize);
    }
    if (result == NULL) {
        fprintf(stderr, "copper: out of memory\n");
        exit(70);
    }
    return result;
}

void markObject(Obj* object) {
    if (object == NULL || object->marked) return;
    object->marked = true;
    if (vm.grayCapacity < vm.grayCount + 1) {
        vm.grayCapacity = GROW_CAPACITY(vm.grayCapacity);
        vm.grayStack = (Obj**)realloc(vm.grayStack, sizeof(Obj*) * vm.grayCapacity);
        if (vm.grayStack == NULL) exit(70);
    }
    vm.grayStack[vm.grayCount++] = object;
}

void markValue(Value value) {
    if (IS_OBJ(value)) markObject(AS_OBJ(value));
}

static void markArray(ValueArray* array) {
    for (int i = 0; i < array->count; i++) markValue(array->values[i]);
}

static void blackenObject(Obj* object) {
    switch (object->type) {
        case OBJ_STRING:
        case OBJ_NATIVE:
        case OBJ_RANGE:
            break;
        case OBJ_LIST:
            markArray(&((ObjList*)object)->items);
            break;
        case OBJ_DICT:
            markTable(&((ObjDict*)object)->table);
            break;
        case OBJ_FUNCTION: {
            ObjFunction* f = (ObjFunction*)object;
            markObject((Obj*)f->name);
            markObject((Obj*)f->module);
            markObject((Obj*)f->ownerClass);
            markObject((Obj*)f->doc);
            markObject((Obj*)f->annotations);
            int n = paramSlots(f);
            if (f->paramNames) for (int i = 0; i < n; i++) markObject((Obj*)f->paramNames[i]);
            markArray(&f->chunk.constants);
            break;
        }
        case OBJ_CLOSURE: {
            ObjClosure* c = (ObjClosure*)object;
            markObject((Obj*)c->function);
            for (int i = 0; i < c->upvalueCount; i++) markObject((Obj*)c->upvalues[i]);
            for (int i = 0; i < c->numDefaults; i++) markValue(c->defaults[i]);
            break;
        }
        case OBJ_UPVALUE:
            markValue(((ObjUpvalue*)object)->closed);
            markObject(((ObjUpvalue*)object)->owner);   /* keeps the storage of a generator's local alive */
            break;
        case OBJ_CLASS: {
            ObjClass* k = (ObjClass*)object;
            markObject((Obj*)k->name);
            markObject((Obj*)k->superclass);
            markTable(&k->methods);
            break;
        }
        case OBJ_INSTANCE: {
            ObjInstance* in = (ObjInstance*)object;
            markObject((Obj*)in->klass);
            markTable(&in->fields);
            break;
        }
        case OBJ_BOUND_METHOD: {
            ObjBoundMethod* b = (ObjBoundMethod*)object;
            markValue(b->receiver);
            markValue(b->method);
            break;
        }
        case OBJ_MODULE: {
            ObjModule* m = (ObjModule*)object;
            markObject((Obj*)m->name);
            markObject((Obj*)m->path);
            markTable(&m->globals);
            break;
        }
        case OBJ_ITERATOR:
            markValue(((ObjIterator*)object)->source);
            break;
        case OBJ_TUPLE:
            markArray(&((ObjTuple*)object)->items);
            break;
        case OBJ_SET:
            markTable(&((ObjSet*)object)->table);
            break;
        case OBJ_GENERATOR: {
            ObjGenerator* g = (ObjGenerator*)object;
            markObject((Obj*)g->closure);
            for (int i = 0; i < g->stackCount; i++) markValue(g->stack[i]);
            for (ObjUpvalue* u = g->openUpvalues; u != NULL; u = u->next) markObject((Obj*)u);
            break;
        }
    }
}

static void freeObject(Obj* object) {
    switch (object->type) {
        case OBJ_STRING: {
            ObjString* s = (ObjString*)object;
            reallocate(object, sizeof(ObjString) + s->length + 1, 0);
            break;
        }
        case OBJ_LIST:
            freeValueArray(&((ObjList*)object)->items);
            FREE(ObjList, object);
            break;
        case OBJ_DICT:
            freeTable(&((ObjDict*)object)->table);
            FREE(ObjDict, object);
            break;
        case OBJ_FUNCTION: {
            ObjFunction* f = (ObjFunction*)object;
            freeChunk(&f->chunk);
            if (f->paramNames) FREE_ARRAY(ObjString*, f->paramNames, paramSlots(f) > 0 ? paramSlots(f) : 1);
            FREE(ObjFunction, object);
            break;
        }
        case OBJ_CLOSURE: {
            ObjClosure* c = (ObjClosure*)object;
            FREE_ARRAY(ObjUpvalue*, c->upvalues, c->upvalueCount);
            if (c->defaults) FREE_ARRAY(Value, c->defaults, c->numDefaults);
            FREE(ObjClosure, object);
            break;
        }
        case OBJ_UPVALUE: FREE(ObjUpvalue, object); break;
        case OBJ_NATIVE: FREE(ObjNative, object); break;
        case OBJ_CLASS:
            freeTable(&((ObjClass*)object)->methods);
            FREE(ObjClass, object);
            break;
        case OBJ_INSTANCE: {
            ObjInstance* in = (ObjInstance*)object;
            if (in->foreign && in->foreignFree) in->foreignFree(in->foreign);
            freeTable(&in->fields);
            FREE(ObjInstance, object);
            break;
        }
        case OBJ_BOUND_METHOD: FREE(ObjBoundMethod, object); break;
        case OBJ_MODULE:
            freeTable(&((ObjModule*)object)->globals);
            FREE(ObjModule, object);
            break;
        case OBJ_RANGE: FREE(ObjRange, object); break;
        case OBJ_ITERATOR: FREE(ObjIterator, object); break;
        case OBJ_TUPLE:
            if (((ObjTuple*)object)->items.values)
                FREE_ARRAY(Value, ((ObjTuple*)object)->items.values, ((ObjTuple*)object)->items.capacity);
            FREE(ObjTuple, object);
            break;
        case OBJ_SET:
            freeTable(&((ObjSet*)object)->table);
            FREE(ObjSet, object);
            break;
        case OBJ_GENERATOR: {
            ObjGenerator* g = (ObjGenerator*)object;
            if (g->stack) FREE_ARRAY(Value, g->stack, g->stackCapacity);
            if (g->handlers) FREE_ARRAY(GenHandler, g->handlers, g->handlerCapacity);
            FREE(ObjGenerator, object);
            break;
        }
    }
}

static void markRoots(void) {
    for (Value* slot = vm.stack; slot < vm.stackTop; slot++) markValue(*slot);
    for (int i = 0; i < vm.frameCount; i++) markObject((Obj*)vm.frames[i].closure);
    for (ObjUpvalue* u = vm.openUpvalues; u != NULL; u = u->next) markObject((Obj*)u);
    for (int i = 0; i < vm.tempRootCount; i++) markValue(vm.tempRoots[i]);
    for (int i = 0; i < vm.objRootCount; i++)
        if (*vm.objRoots[i]) markObject(*vm.objRoots[i]);
    for (int i = 0; i < vm.valueRootCount; i++) markValue(*vm.valueRoots[i]);
    markTable(&vm.builtins);
    markTable(&vm.modules);
    markTable(&vm.bundled);
    markTable(&vm.stringMethods);
    markTable(&vm.listMethods);
    markTable(&vm.dictMethods);
    markTable(&vm.tupleMethods);
    markTable(&vm.setMethods);
    markTable(&vm.generatorMethods);
    for (int i = 0; i < vm.frameCount; i++) markObject((Obj*)vm.frames[i].generator);
    markObject((Obj*)vm.initString);
    markObject((Obj*)vm.mainString);
    markObject((Obj*)vm.fgetString);
    markObject((Obj*)vm.fsetString);
    markObject((Obj*)vm.propertyClass);
    markObject((Obj*)vm.staticMethodClass);
    markObject((Obj*)vm.classMethodClass);
    markObject((Obj*)vm.objectClass);
    markObject((Obj*)vm.argv);
    markObject((Obj*)vm.kwargs);
    markValue(vm.exception);
    ObjClass** classes[] = {
        &vm.errorClass, &vm.typeError, &vm.valueError, &vm.indexError, &vm.keyError,
        &vm.zeroDivError, &vm.nameError, &vm.attrError, &vm.ioError, &vm.importError,
        &vm.assertError, &vm.recursionError, &vm.stopIteration,
    };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) markObject((Obj*)*classes[i]);
    markCompilerRoots();
}

static void traceReferences(void) {
    while (vm.grayCount > 0) {
        Obj* object = vm.grayStack[--vm.grayCount];
        blackenObject(object);
    }
}

static void sweep(void) {
    Obj* previous = NULL;
    Obj* object = vm.objects;
    while (object != NULL) {
        if (object->marked) {
            object->marked = false;
            previous = object;
            object = object->next;
        } else {
            Obj* unreached = object;
            object = object->next;
            if (previous != NULL) previous->next = object;
            else vm.objects = object;
            freeObject(unreached);
        }
    }
}

static bool gcRunning = false;

void collectGarbage(void) {
    if (gcRunning) return;
    gcRunning = true;
    markRoots();
    traceReferences();
    tableRemoveWhite(&vm.strings);
    sweep();
    vm.nextGC = vm.bytesAllocated * GC_HEAP_GROW_FACTOR;
    if (vm.nextGC < GC_MIN_HEAP) vm.nextGC = GC_MIN_HEAP;
    gcRunning = false;
}

void freeObjects(void) {
    Obj* object = vm.objects;
    while (object != NULL) {
        Obj* next = object->next;
        freeObject(object);
        object = next;
    }
    vm.objects = NULL;
    free(vm.grayStack);
    vm.grayStack = NULL;
}
