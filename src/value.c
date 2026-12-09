#include <math.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "value.h"
#include "vm.h"

void initValueArray(ValueArray* array) {
    array->values = NULL;
    array->capacity = 0;
    array->count = 0;
}

void writeValueArray(ValueArray* array, Value value) {
    if (array->capacity < array->count + 1) {
        int old = array->capacity;
        array->capacity = GROW_CAPACITY(old);
        array->values = GROW_ARRAY(Value, array->values, old, array->capacity);
    }
    array->values[array->count++] = value;
}

void freeValueArray(ValueArray* array) {
    FREE_ARRAY(Value, array->values, array->capacity);
    initValueArray(array);
}

bool valuesIdentical(Value a, Value b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case VAL_NIL: return true;
        case VAL_BOOL: return AS_BOOL(a) == AS_BOOL(b);
        case VAL_INT: return AS_INT(a) == AS_INT(b);
        case VAL_FLOAT: return AS_FLOAT(a) == AS_FLOAT(b);
        case VAL_OBJ: return AS_OBJ(a) == AS_OBJ(b);
    }
    return false;
}

bool valuesEqual(Value a, Value b) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) {
        if (IS_INT(a) && IS_INT(b)) return AS_INT(a) == AS_INT(b);
        return AS_NUMBER(a) == AS_NUMBER(b);
    }
    if (IS_BOOL(a) && IS_BOOL(b)) return AS_BOOL(a) == AS_BOOL(b);
    if (a.type != b.type) return false;
    if (IS_NIL(a)) return true;
    if (!IS_OBJ(a)) return false;
    if (AS_OBJ(a) == AS_OBJ(b)) return true;
    if (OBJ_TYPE(a) != OBJ_TYPE(b)) return false;
    switch (OBJ_TYPE(a)) {
        case OBJ_STRING: {
            /* interned, but compare anyway for safety */
            ObjString* x = AS_STRING(a);
            ObjString* y = AS_STRING(b);
            return x->length == y->length && x->hash == y->hash &&
                   memcmp(x->chars, y->chars, x->length) == 0;
        }
        case OBJ_LIST:
        case OBJ_TUPLE: {
            ObjList* x = AS_LIST(a);
            ObjList* y = AS_LIST(b);
            if (x->items.count != y->items.count) return false;
            for (int i = 0; i < x->items.count; i++)
                if (!valuesEqual(x->items.values[i], y->items.values[i])) return false;
            return true;
        }
        case OBJ_SET: {
            Table* x = &AS_SET(a)->table;
            Table* y = &AS_SET(b)->table;
            if (x->count != y->count) return false;
            for (int i = 0; i < x->entryCount; i++) {
                Value other;
                if (x->entries[i].live && !tableGet(y, x->entries[i].key, &other)) return false;
            }
            return true;
        }
        case OBJ_DICT: {
            Table* x = &AS_DICT(a)->table;
            Table* y = &AS_DICT(b)->table;
            if (x->count != y->count) return false;
            for (int i = 0; i < x->entryCount; i++) {
                Entry* e = &x->entries[i];
                if (!e->live) continue;
                Value other;
                if (!tableGet(y, e->key, &other)) return false;
                if (!valuesEqual(e->value, other)) return false;
            }
            return true;
        }
        case OBJ_RANGE: {
            ObjRange* x = AS_RANGE(a);
            ObjRange* y = AS_RANGE(b);
            return x->start == y->start && x->stop == y->stop && x->step == y->step;
        }
        default:
            return false;
    }
}

bool isFalsey(Value v) {
    switch (v.type) {
        case VAL_NIL: return true;
        case VAL_BOOL: return !AS_BOOL(v);
        case VAL_INT: return AS_INT(v) == 0;
        case VAL_FLOAT: return AS_FLOAT(v) == 0.0;
        case VAL_OBJ:
            switch (OBJ_TYPE(v)) {
                case OBJ_STRING: return AS_STRING(v)->length == 0;
                case OBJ_LIST:
                case OBJ_TUPLE: return AS_LIST(v)->items.count == 0;
                case OBJ_DICT: return AS_DICT(v)->table.count == 0;
                case OBJ_SET: return AS_SET(v)->table.count == 0;
                case OBJ_RANGE: return rangeLength(AS_RANGE(v)) == 0;
                default: return false;
            }
    }
    return false;
}

static uint32_t hashInt(int64_t i) {
    uint64_t x = (uint64_t)i;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)x;
}

bool isHashable(Value v) {
    if (!IS_OBJ(v)) return true;
    switch (OBJ_TYPE(v)) {
        case OBJ_LIST:
        case OBJ_DICT:
        case OBJ_SET:
            return false;
        case OBJ_TUPLE: {
            ObjTuple* t = AS_TUPLE(v);
            for (int i = 0; i < t->items.count; i++)
                if (!isHashable(t->items.values[i])) return false;
            return true;
        }
        default:
            return true;
    }
}

uint32_t hashValue(Value v) {
    switch (v.type) {
        case VAL_NIL: return 0x9e3779b9u;
        case VAL_BOOL: return hashInt(AS_BOOL(v) ? 1 : 0);
        case VAL_INT: return hashInt(AS_INT(v));
        case VAL_FLOAT: {
            double f = AS_FLOAT(v);
            if (f == floor(f) && fabs(f) < 9.2e18) return hashInt((int64_t)f);
            uint64_t bits;
            memcpy(&bits, &f, sizeof bits);
            return hashInt((int64_t)bits);
        }
        case VAL_OBJ:
            if (OBJ_TYPE(v) == OBJ_STRING) return AS_STRING(v)->hash;
            if (OBJ_TYPE(v) == OBJ_TUPLE) {
                /* equal tuples hash alike: combine the items */
                ObjTuple* t = AS_TUPLE(v);
                uint32_t h = 0x345678u;
                for (int i = 0; i < t->items.count; i++) h = (h ^ hashValue(t->items.values[i])) * 1000003u;
                return h ^ (uint32_t)t->items.count;
            }
            if (OBJ_TYPE(v) == OBJ_RANGE) {
                ObjRange* r = AS_RANGE(v);
                return hashInt(r->start) ^ (hashInt(r->stop) * 31u) ^ (hashInt(r->step) * 961u);
            }
            if (OBJ_TYPE(v) == OBJ_INSTANCE && AS_INSTANCE(v)->klass->hasHash) {
                uint32_t h;
                if (vm_instanceHash(v, &h)) return h;
            }
            return hashInt((int64_t)(intptr_t)AS_OBJ(v));
    }
    return 0;
}

const char* valueTypeName(Value v) {
    switch (v.type) {
        case VAL_NIL: return "nil";
        case VAL_BOOL: return "bool";
        case VAL_INT: return "int";
        case VAL_FLOAT: return "float";
        case VAL_OBJ:
            switch (OBJ_TYPE(v)) {
                case OBJ_STRING: return "str";
                case OBJ_LIST: return "list";
                case OBJ_DICT: return "dict";
                case OBJ_FUNCTION:
                case OBJ_CLOSURE:
                case OBJ_BOUND_METHOD: return "function";
                case OBJ_NATIVE: return "builtin";
                case OBJ_CLASS: return "class";
                case OBJ_INSTANCE: return AS_INSTANCE(v)->klass->name->chars;
                case OBJ_MODULE: return "module";
                case OBJ_RANGE: return "range";
                case OBJ_ITERATOR: return "iterator";
                case OBJ_UPVALUE: return "upvalue";
                case OBJ_TUPLE: return "tuple";
                case OBJ_SET: return "set";
                case OBJ_GENERATOR: return "generator";
            }
    }
    return "unknown";
}
