/* tuple, set and generator builtins: tuple(), set(), next() and their methods */
#include <string.h>

#include "builtins.h"
#include "memory.h"
#include "object.h"
#include "vm.h"

/* calls fn(item, ctx) for each item of any iterable (generators run lazily) */
static bool forEach(Value iterable, bool (*fn)(Value item, void* ctx), void* ctx) {
    if (IS_SEQ(iterable)) {
        ObjList* l = AS_LIST(iterable);
        for (int i = 0; i < l->items.count; i++)
            if (!fn(l->items.values[i], ctx)) return false;
        return true;
    }
    Value it;
    if (!vm_getIter(iterable, &it)) return false;
    vm_pushRoot(it);
    for (;;) {
        Value v;
        int r = vm_iterNext(it, &v);
        if (r < 0) { vm_popRoot(); return false; }
        if (r == 0) break;
        vm_pushRoot(v);
        bool ok = fn(v, ctx);
        vm_popRoot();
        if (!ok) { vm_popRoot(); return false; }
    }
    vm_popRoot();
    return true;
}

/* ------------------------------------------------------------------ */
/* tuple                                                               */
/* ------------------------------------------------------------------ */

static bool appendItem(Value item, void* ctx) {
    listAppend((ObjList*)ctx, item);
    return true;
}

bool n_tuple(int argc, Value* args, Value* result) {
    if (argc == 0) RETURN(OBJ_VAL(newTuple(0, NULL)));
    if (IS_TUPLE(args[0])) RETURN(args[0]);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    if (!forEach(args[0], appendItem, l)) { vm_popRoot(); return false; }
    ObjTuple* t = newTuple(l->items.count, l->items.values);
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(t_count) {
    UNUSED;
    ObjList* l = AS_LIST(args[0]);
    int64_t n = 0;
    for (int i = 0; i < l->items.count; i++) {
        bool eq;
        if (!vm_equals(l->items.values[i], args[1], &eq)) return false;
        if (eq) n++;
    }
    RETURN(INT_VAL(n));
}

NATIVE(t_index) {
    UNUSED;
    ObjList* l = AS_LIST(args[0]);
    for (int i = 0; i < l->items.count; i++) {
        bool eq;
        if (!vm_equals(l->items.values[i], args[1], &eq)) return false;
        if (eq) RETURN(INT_VAL(i));
    }
    ObjString* r = vm_repr(args[1]);
    return vm_raise(vm.valueError, "tuple.index(%s): value not in tuple", r ? r->chars : "?");
}

/* ------------------------------------------------------------------ */
/* set                                                                 */
/* ------------------------------------------------------------------ */

#define SELF_SET (AS_SET(args[0]))

static bool setAdd(ObjSet* s, Value v) {
    if (!isHashable(v)) return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(v));
    tableSet(&s->table, v, BOOL_VAL(true));
    return true;
}

static bool addItem(Value item, void* ctx) { return setAdd((ObjSet*)ctx, item); }

static bool has(ObjSet* s, Value v) {
    Value dummy;
    return isHashable(v) && tableGet(&s->table, v, &dummy);
}

/* other as a set: itself, or a new set of its items (rooted by the caller through *out) */
static bool asSet(Value other, ObjSet** out) {
    if (IS_SET(other)) { *out = AS_SET(other); return true; }
    ObjSet* s = newSet();
    vm_pushRoot(OBJ_VAL(s));
    bool ok = forEach(other, addItem, s);
    vm_popRoot();
    *out = s;
    return ok;
}

static ObjSet* copySet(ObjSet* src) {
    ObjSet* s = newSet();
    vm_pushRoot(OBJ_VAL(s));
    tableAddAll(&src->table, &s->table);
    vm_popRoot();
    return s;
}

bool n_set(int argc, Value* args, Value* result) {
    ObjSet* s = newSet();
    if (argc == 0) RETURN(OBJ_VAL(s));
    vm_pushRoot(OBJ_VAL(s));
    bool ok = forEach(args[0], addItem, s);
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(s));
}

NATIVE(set_add) {
    UNUSED;
    if (!setAdd(SELF_SET, args[1])) return false;
    RETURN(NIL_VAL);
}

NATIVE(set_remove) {
    UNUSED;
    if (!isHashable(args[1]) || !tableDelete(&SELF_SET->table, args[1])) {
        ObjString* r = vm_repr(args[1]);
        return vm_raise(vm.keyError, "%s", r ? r->chars : "?");
    }
    RETURN(NIL_VAL);
}

NATIVE(set_discard) {
    UNUSED;
    if (isHashable(args[1])) tableDelete(&SELF_SET->table, args[1]);
    RETURN(NIL_VAL);
}

NATIVE(set_pop) {
    UNUSED;
    Table* t = &SELF_SET->table;
    for (int i = 0; i < t->entryCount; i++) {
        if (!t->entries[i].live) continue;
        Value v = t->entries[i].key;
        tableDelete(t, v);
        RETURN(v);
    }
    return vm_raise(vm.keyError, "pop from an empty set");
}

NATIVE(set_clear) {
    UNUSED;
    freeTable(&SELF_SET->table);
    initTable(&SELF_SET->table);
    RETURN(NIL_VAL);
}

NATIVE(set_copy) {
    UNUSED;
    RETURN(OBJ_VAL(copySet(SELF_SET)));
}

typedef enum { S_UNION, S_INTER, S_DIFF, S_SYMDIFF } SetKind;

/* result = self <op> other; in place when target is self */
static bool combine(ObjSet* target, ObjSet* self, Value otherV, SetKind kind) {
    ObjSet* other;
    if (!asSet(otherV, &other)) return false;
    vm_pushRoot(OBJ_VAL(other));
    ObjSet* out = newSet();
    vm_pushRoot(OBJ_VAL(out));
    Table* a = &self->table;
    for (int i = 0; i < a->entryCount; i++) {
        if (!a->entries[i].live) continue;
        Value k = a->entries[i].key;
        bool inOther = has(other, k);
        if (kind == S_UNION || (kind == S_INTER && inOther) || ((kind == S_DIFF || kind == S_SYMDIFF) && !inOther))
            tableSet(&out->table, k, BOOL_VAL(true));
    }
    if (kind == S_UNION || kind == S_SYMDIFF) {
        Table* b = &other->table;
        for (int i = 0; i < b->entryCount; i++)
            if (b->entries[i].live && (kind == S_UNION || !has(self, b->entries[i].key)))
                tableSet(&out->table, b->entries[i].key, BOOL_VAL(true));
    }
    freeTable(&target->table);
    initTable(&target->table);
    tableAddAll(&out->table, &target->table);
    vm_popRoot();
    vm_popRoot();
    return true;
}

static bool setOperation(int argc, Value* args, Value* result, SetKind kind, bool inPlace) {
    ObjSet* target = inPlace ? SELF_SET : copySet(SELF_SET);
    vm_pushRoot(OBJ_VAL(target));
    for (int i = 1; i < argc; i++) {
        if (!combine(target, target, args[i], kind)) { vm_popRoot(); return false; }
    }
    vm_popRoot();
    RETURN(inPlace ? NIL_VAL : OBJ_VAL(target));
}

NATIVE(set_union) { return setOperation(argc, args, result, S_UNION, false); }
NATIVE(set_intersection) { return setOperation(argc, args, result, S_INTER, false); }
NATIVE(set_difference) { return setOperation(argc, args, result, S_DIFF, false); }
NATIVE(set_symmetric_difference) { return setOperation(argc, args, result, S_SYMDIFF, false); }
NATIVE(set_update) { return setOperation(argc, args, result, S_UNION, true); }
NATIVE(set_intersection_update) { return setOperation(argc, args, result, S_INTER, true); }
NATIVE(set_difference_update) { return setOperation(argc, args, result, S_DIFF, true); }
NATIVE(set_symmetric_difference_update) { return setOperation(argc, args, result, S_SYMDIFF, true); }

static bool subset(ObjSet* a, ObjSet* b) {
    for (int i = 0; i < a->table.entryCount; i++)
        if (a->table.entries[i].live && !has(b, a->table.entries[i].key)) return false;
    return true;
}

static bool relation(Value* args, Value* result, int which) {
    ObjSet* other;
    if (!asSet(args[1], &other)) return false;
    bool r;
    if (which == 0) r = subset(SELF_SET, other);
    else if (which == 1) r = subset(other, SELF_SET);
    else {
        r = true;
        for (int i = 0; i < other->table.entryCount && r; i++)
            if (other->table.entries[i].live && has(SELF_SET, other->table.entries[i].key)) r = false;
    }
    RETURN(BOOL_VAL(r));
}

NATIVE(set_issubset) { UNUSED; return relation(args, result, 0); }
NATIVE(set_issuperset) { UNUSED; return relation(args, result, 1); }
NATIVE(set_isdisjoint) { UNUSED; return relation(args, result, 2); }

/* ------------------------------------------------------------------ */
/* iterators and generators                                            */
/* ------------------------------------------------------------------ */

static bool raiseStop(Value value) {
    vm_pushRoot(value);   /* the value may be new: the allocations below can collect */
    ObjInstance* e = newInstance(vm.stopIteration);
    vm_pushRoot(OBJ_VAL(e));
    defineValue(&e->fields, "message", OBJ_VAL(cstr("")));
    ObjString* key = cstr("value");
    vm_pushRoot(OBJ_VAL(key));
    tableSetStr(&e->fields, key, value);
    vm_popRoot();
    vm_popRoot();
    vm_popRoot();
    return vm_raiseValue(OBJ_VAL(e));
}

/* next(iterator[, default]) */
NATIVE(n_next) {
    Value it = args[0];
    Value v = NIL_VAL;
    int r;
    if (IS_ITERATOR(it) || IS_GENERATOR(it)) {
        r = vm_iterNext(it, &v);
        if (r < 0) return false;
    } else if (IS_INSTANCE(it)) {
        if (!vm_callMethod(it, cstr("__next__"), 0, NULL, &v)) {
            bool stop = IS_INSTANCE(vm.exception) &&
                        classIsSubclass(AS_INSTANCE(vm.exception)->klass, vm.stopIteration);
            if (!stop || argc < 2) return false;
            vm.exception = NIL_VAL;
            RETURN(args[1]);
        }
        RETURN(v);
    } else {
        return vm_raise(vm.typeError, "'%s' object is not an iterator", valueTypeName(it));
    }
    if (r == 1) RETURN(v);
    if (argc > 1) RETURN(args[1]);
    return raiseStop(NIL_VAL);
}

NATIVE(g_send) {
    UNUSED;
    Value v;
    int r = vm_resumeGenerator(AS_GENERATOR(args[0]), args[1], &v);
    if (r < 0) return false;
    if (r == 0) return raiseStop(v);
    RETURN(v);
}

NATIVE(g_close) {
    UNUSED;
    vm_closeGenerator(AS_GENERATOR(args[0]));
    RETURN(NIL_VAL);
}

NATIVE(g_next) {
    UNUSED;
    Value v;
    int r = vm_resumeGenerator(AS_GENERATOR(args[0]), NIL_VAL, &v);
    if (r < 0) return false;
    if (r == 0) return raiseStop(v);
    RETURN(v);
}

void initCollections(void) {
    Table* b = &vm.builtins;
    defineNative(b, "tuple", n_tuple, 0, 1);
    defineNative(b, "set", n_set, 0, 1);
    defineNative(b, "next", n_next, 1, 2);

    Table* t = &vm.tupleMethods;
    defineNative(t, "count", t_count, 2, 2);
    defineNative(t, "index", t_index, 2, 2);

    Table* s = &vm.setMethods;
    defineNative(s, "add", set_add, 2, 2);
    defineNative(s, "remove", set_remove, 2, 2);
    defineNative(s, "discard", set_discard, 2, 2);
    defineNative(s, "pop", set_pop, 1, 1);
    defineNative(s, "clear", set_clear, 1, 1);
    defineNative(s, "copy", set_copy, 1, 1);
    defineNative(s, "union", set_union, 1, -1);
    defineNative(s, "intersection", set_intersection, 1, -1);
    defineNative(s, "difference", set_difference, 1, -1);
    defineNative(s, "symmetric_difference", set_symmetric_difference, 2, 2);
    defineNative(s, "update", set_update, 1, -1);
    defineNative(s, "intersection_update", set_intersection_update, 1, -1);
    defineNative(s, "difference_update", set_difference_update, 1, -1);
    defineNative(s, "symmetric_difference_update", set_symmetric_difference_update, 2, 2);
    defineNative(s, "issubset", set_issubset, 2, 2);
    defineNative(s, "issuperset", set_issuperset, 2, 2);
    defineNative(s, "isdisjoint", set_isdisjoint, 2, 2);

    Table* g = &vm.generatorMethods;
    defineNative(g, "send", g_send, 2, 2);
    defineNative(g, "close", g_close, 1, 1);
    defineNative(g, "__next__", g_next, 1, 1);
}
