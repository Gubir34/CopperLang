#ifndef COPPER_VALUE_H
#define COPPER_VALUE_H

#include "common.h"

typedef struct Obj Obj;
typedef struct ObjString ObjString;

typedef enum {
    VAL_NIL,
    VAL_BOOL,
    VAL_INT,
    VAL_FLOAT,
    VAL_OBJ,
} ValueType;

typedef struct {
    ValueType type;
    union {
        bool b;
        int64_t i;
        double f;
        Obj* obj;
    } as;
} Value;

static inline Value val_nil(void) { Value v; v.type = VAL_NIL; v.as.i = 0; return v; }
static inline Value val_bool(bool b) { Value v; v.type = VAL_BOOL; v.as.i = 0; v.as.b = b; return v; }
static inline Value val_int(int64_t i) { Value v; v.type = VAL_INT; v.as.i = i; return v; }
static inline Value val_float(double f) { Value v; v.type = VAL_FLOAT; v.as.f = f; return v; }
static inline Value val_obj(void* o) { Value v; v.type = VAL_OBJ; v.as.obj = (Obj*)o; return v; }

#define NIL_VAL         (val_nil())
#define BOOL_VAL(b)     (val_bool(b))
#define INT_VAL(i)      (val_int(i))
#define FLOAT_VAL(f)    (val_float(f))
#define OBJ_VAL(o)      (val_obj(o))

#define IS_NIL(v)       ((v).type == VAL_NIL)
#define IS_BOOL(v)      ((v).type == VAL_BOOL)
#define IS_INT(v)       ((v).type == VAL_INT)
#define IS_FLOAT(v)     ((v).type == VAL_FLOAT)
#define IS_NUMBER(v)    ((v).type == VAL_INT || (v).type == VAL_FLOAT)
#define IS_OBJ(v)       ((v).type == VAL_OBJ)

#define AS_BOOL(v)      ((v).as.b)
#define AS_INT(v)       ((v).as.i)
#define AS_FLOAT(v)     ((v).as.f)
#define AS_OBJ(v)       ((v).as.obj)
#define AS_NUMBER(v)    (IS_INT(v) ? (double)AS_INT(v) : AS_FLOAT(v))

typedef struct {
    int capacity;
    int count;
    Value* values;
} ValueArray;

void initValueArray(ValueArray* array);
void writeValueArray(ValueArray* array, Value value);
void freeValueArray(ValueArray* array);

bool valuesEqual(Value a, Value b);   /* == semantics (deep for lists/dicts) */
bool valuesIdentical(Value a, Value b); /* 'is' semantics */
bool isFalsey(Value v);
uint32_t hashValue(Value v);          /* caller must ensure hashable */
bool isHashable(Value v);
const char* valueTypeName(Value v);

#endif
