/* copper build --native: translates bytecode to C, compiles it into a shared library with
   the system C compiler and embeds that library in the executable.

   Every compiled function runs in a regular VM frame. Simple instructions (locals, constants,
   int/float arithmetic and comparisons, jumps, loops) become inline C; everything else is run
   by the interpreter's own implementation of that single instruction (NativeAPI.exec), so the
   semantics are exactly those of the VM. The generated code reaches the runtime only through
   the NativeAPI table it receives when it is loaded: building it needs a C compiler, but no
   CopperLang headers or libraries. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chunk.h"
#include "dynlib.h"
#include "native.h"
#include "platform.h"
#include "vm.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* functions, in the order shared by the generator and the loader      */
/* ------------------------------------------------------------------ */

void native_collect(ObjFunction* fn, NativeFnList* list) {
    if (list->count == list->capacity) {
        list->capacity = list->capacity ? list->capacity * 2 : 64;
        list->items = (ObjFunction**)realloc(list->items, sizeof(ObjFunction*) * (size_t)list->capacity);
    }
    list->items[list->count++] = fn;
    for (int i = 0; i < fn->chunk.constants.count; i++) {
        Value v = fn->chunk.constants.values[i];
        if (IS_FUNCTION(v)) native_collect(AS_FUNCTION(v), list);
    }
}

/* ties a library to the exact bytecode it was generated from */
static uint32_t fingerprint(ObjFunction** fns, int count) {
    uint32_t h = 2166136261u;
#define MIX(b) (h = (h ^ (uint8_t)(b)) * 16777619u)
    MIX(count); MIX(count >> 8); MIX(count >> 16);
    for (int i = 0; i < count; i++) {
        Chunk* c = &fns[i]->chunk;
        MIX(c->count); MIX(c->count >> 8); MIX(c->count >> 16);
        MIX(c->constants.count); MIX(c->constants.count >> 8);
        for (int k = 0; k < c->count; k++) MIX(c->code[k]);
    }
#undef MIX
    return h;
}

/* ------------------------------------------------------------------ */
/* instruction decoding                                                */
/* ------------------------------------------------------------------ */

static const char* const opNames[OP_COUNT_] = {
    [OP_CONSTANT] = "CONSTANT", [OP_NIL] = "NIL", [OP_TRUE] = "TRUE", [OP_FALSE] = "FALSE",
    [OP_POP] = "POP", [OP_DUP] = "DUP", [OP_DUP2] = "DUP2", [OP_SWAP] = "SWAP", [OP_ROT3] = "ROT3",
    [OP_GET_LOCAL] = "GET_LOCAL", [OP_SET_LOCAL] = "SET_LOCAL", [OP_GET_GLOBAL] = "GET_GLOBAL",
    [OP_SET_GLOBAL] = "SET_GLOBAL", [OP_GET_UPVALUE] = "GET_UPVALUE", [OP_SET_UPVALUE] = "SET_UPVALUE",
    [OP_GET_ATTR] = "GET_ATTR", [OP_SET_ATTR] = "SET_ATTR", [OP_GET_INDEX] = "GET_INDEX",
    [OP_SET_INDEX] = "SET_INDEX", [OP_DEL_INDEX] = "DEL_INDEX", [OP_SLICE] = "SLICE",
    [OP_GET_SUPER] = "GET_SUPER", [OP_ADD] = "ADD", [OP_SUB] = "SUB", [OP_MUL] = "MUL", [OP_DIV] = "DIV",
    [OP_FLOORDIV] = "FLOORDIV", [OP_MOD] = "MOD", [OP_POW] = "POW", [OP_BAND] = "BAND", [OP_BOR] = "BOR",
    [OP_BXOR] = "BXOR", [OP_NEG] = "NEG", [OP_BNOT] = "BNOT", [OP_NOT] = "NOT", [OP_EQ] = "EQ",
    [OP_NE] = "NE", [OP_LT] = "LT", [OP_LE] = "LE", [OP_GT] = "GT", [OP_GE] = "GE", [OP_IN] = "IN",
    [OP_IS] = "IS", [OP_JUMP] = "JUMP", [OP_JUMP_IF_FALSE] = "JUMP_IF_FALSE",
    [OP_JUMP_IF_TRUE] = "JUMP_IF_TRUE", [OP_POP_JUMP_IF_FALSE] = "POP_JUMP_IF_FALSE", [OP_LOOP] = "LOOP",
    [OP_CALL] = "CALL", [OP_CALL_KW] = "CALL_KW", [OP_INVOKE] = "INVOKE", [OP_CLOSURE] = "CLOSURE",
    [OP_RETURN] = "RETURN", [OP_CLASS] = "CLASS", [OP_INHERIT] = "INHERIT", [OP_METHOD] = "METHOD",
    [OP_BUILD_LIST] = "BUILD_LIST", [OP_BUILD_DICT] = "BUILD_DICT", [OP_LIST_APPEND] = "LIST_APPEND",
    [OP_DICT_SET] = "DICT_SET", [OP_GET_ITER] = "GET_ITER", [OP_FOR_ITER] = "FOR_ITER",
    [OP_UNPACK] = "UNPACK", [OP_IMPORT] = "IMPORT", [OP_IMPORT_FROM] = "IMPORT_FROM",
    [OP_IMPORT_STAR] = "IMPORT_STAR", [OP_TRY] = "TRY", [OP_END_TRY] = "END_TRY", [OP_RAISE] = "RAISE",
    [OP_EXC_MATCH] = "EXC_MATCH", [OP_FORMAT] = "FORMAT", [OP_BUILD_STRING] = "BUILD_STRING",
    [OP_PRINT_EXPR] = "PRINT_EXPR", [OP_LIST_EXTEND] = "LIST_EXTEND", [OP_CALL_SPREAD] = "CALL_SPREAD",
    [OP_BUILD_TUPLE] = "BUILD_TUPLE", [OP_BUILD_SET] = "BUILD_SET", [OP_SET_ADD] = "SET_ADD",
    [OP_YIELD] = "YIELD", [OP_GET_YIELD_FROM_ITER] = "GET_YIELD_FROM_ITER", [OP_YIELD_FROM] = "YIELD_FROM",
    [OP_CALL_EX] = "CALL_EX", [OP_DICT_UPDATE] = "DICT_UPDATE", [OP_UNPACK_EX] = "UNPACK_EX",
    [OP_WITH_ENTER] = "WITH_ENTER", [OP_WITH_EXIT_EXC] = "WITH_EXIT_EXC", [OP_SHL] = "SHL", [OP_SHR] = "SHR",
    [OP_SET_SLICE] = "SET_SLICE", [OP_DEL_SLICE] = "DEL_SLICE", [OP_LIST_TO_TUPLE] = "LIST_TO_TUPLE",
};

static int u16at(const uint8_t* code, int off) { return (code[off] << 8) | code[off + 1]; }

/* total length (opcode + operands) of the instruction at off, 0 if malformed; see chunk.h */
static int instrLength(ObjFunction* f, int off) {
    const uint8_t* code = f->chunk.code;
    switch ((OpCode)code[off]) {
        case OP_CONSTANT: case OP_GET_GLOBAL: case OP_SET_GLOBAL: case OP_GET_ATTR: case OP_SET_ATTR:
        case OP_GET_SUPER: case OP_JUMP: case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
        case OP_POP_JUMP_IF_FALSE: case OP_LOOP: case OP_CLASS: case OP_METHOD: case OP_BUILD_LIST:
        case OP_BUILD_DICT: case OP_FOR_ITER: case OP_IMPORT: case OP_IMPORT_FROM: case OP_TRY:
        case OP_FORMAT: case OP_BUILD_STRING: case OP_BUILD_TUPLE: case OP_BUILD_SET: case OP_UNPACK_EX:
            return 3;
        case OP_GET_LOCAL: case OP_SET_LOCAL: case OP_GET_UPVALUE: case OP_SET_UPVALUE: case OP_CALL:
        case OP_LIST_APPEND: case OP_DICT_SET: case OP_UNPACK: case OP_SET_ADD: case OP_DICT_UPDATE:
            return 2;
        case OP_CALL_KW: case OP_INVOKE:
            return 4;
        case OP_CLOSURE: {
            if (off + 3 >= f->chunk.count) return 0;
            int k = u16at(code, off + 1);
            if (k >= f->chunk.constants.count || !IS_FUNCTION(f->chunk.constants.values[k])) return 0;
            return 4 + 2 * AS_FUNCTION(f->chunk.constants.values[k])->upvalueCount;
        }
        default:
            return 1;
    }
}

static bool isJump(uint8_t op) {
    return op == OP_JUMP || op == OP_JUMP_IF_FALSE || op == OP_JUMP_IF_TRUE || op == OP_POP_JUMP_IF_FALSE ||
           op == OP_FOR_ITER || op == OP_TRY || op == OP_LOOP;
}

/* where a jumping instruction (or the handler of a TRY) goes */
static int jumpTarget(const uint8_t* code, int off) {
    int d = u16at(code, off + 1);
    return code[off] == OP_LOOP ? off + 3 - d : off + 3 + d;
}

/* marks instruction starts and jump targets; false if the bytecode is not what we expect */
static bool analyze(ObjFunction* f, uint8_t* start, uint8_t* target) {
    const uint8_t* code = f->chunk.code;
    int n = f->chunk.count;
    for (int off = 0; off < n;) {
        if (code[off] >= OP_COUNT_) return false;
        int len = instrLength(f, off);
        if (len <= 0 || off + len > n) return false;
        start[off] = 1;
        off += len;
    }
    for (int off = 0; off < n; off += instrLength(f, off)) {
        if (!isJump(code[off])) continue;
        int t = jumpTarget(code, off);
        if (t < 0 || t >= n || !start[t]) return false;
        target[t] = 1;
    }
    return true;
}

/* how the instruction at off changes the stack depth when it falls through */
static int stackEffect(ObjFunction* f, int off) {
    const uint8_t* code = f->chunk.code;
    switch ((OpCode)code[off]) {
        case OP_CONSTANT: case OP_NIL: case OP_TRUE: case OP_FALSE: case OP_DUP: case OP_GET_LOCAL:
        case OP_GET_GLOBAL: case OP_GET_UPVALUE: case OP_CLASS: case OP_IMPORT: case OP_IMPORT_FROM:
        case OP_FOR_ITER: case OP_WITH_ENTER:
            return 1;
        case OP_DUP2:
            return 2;
        case OP_POP: case OP_SET_LOCAL: case OP_SET_GLOBAL: case OP_SET_UPVALUE: case OP_GET_INDEX:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_FLOORDIV: case OP_MOD: case OP_POW:
        case OP_BAND: case OP_BOR: case OP_BXOR: case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT:
        case OP_GE: case OP_IN: case OP_IS: case OP_POP_JUMP_IF_FALSE: case OP_INHERIT: case OP_METHOD:
        case OP_LIST_APPEND: case OP_IMPORT_STAR: case OP_RAISE: case OP_PRINT_EXPR: case OP_LIST_EXTEND:
        case OP_CALL_SPREAD: case OP_RETURN: case OP_SET_ADD: case OP_YIELD_FROM: case OP_DICT_UPDATE:
        case OP_SHL: case OP_SHR:
            return -1;
        case OP_SET_ATTR: case OP_DEL_INDEX: case OP_DICT_SET: case OP_CALL_EX: case OP_WITH_EXIT_EXC:
            return -2;
        case OP_SET_INDEX: case OP_SLICE:
            return -3;
        case OP_DEL_SLICE:
            return -4;
        case OP_SET_SLICE:
            return -5;
        case OP_CALL: case OP_CALL_KW:
            return -code[off + 1];
        case OP_INVOKE:
            return -code[off + 3];
        case OP_CLOSURE:
            return 1 - code[off + 3];
        case OP_BUILD_LIST: case OP_BUILD_STRING: case OP_BUILD_TUPLE: case OP_BUILD_SET:
            return 1 - u16at(code, off + 1);
        case OP_UNPACK_EX:
            return code[off + 1] + code[off + 2];
        case OP_BUILD_DICT:
            return 1 - 2 * u16at(code, off + 1);
        case OP_UNPACK:
            return code[off + 1] - 1;
        default:   /* SWAP ROT3 GET_ATTR GET_SUPER NEG BNOT NOT JUMP* LOOP GET_ITER TRY END_TRY EXC_MATCH FORMAT
                      YIELD GET_YIELD_FROM_ITER */
            return 0;
    }
}

static bool setDepth(int* depth, int at, int d) {
    if (depth[at] < 0) depth[at] = d;
    return depth[at] == d;
}

/* stack depth (values from the frame's slot 0) before each reachable instruction; -1 marks dead
   code. False if the bytecode does not have one consistent depth everywhere. */
static bool analyzeDepth(ObjFunction* f, int* depth) {
    const uint8_t* code = f->chunk.code;
    int n = f->chunk.count;
    for (int i = 0; i < n; i++) depth[i] = -1;
    if (n == 0) return false;
    depth[0] = 1 + paramSlots(f);
    for (int off = 0, next; off < n; off = next) {
        next = off + instrLength(f, off);
        int d = depth[off];
        if (d < 0) continue;
        uint8_t op = code[off];
        int after = d + stackEffect(f, off);
        if (after < 0) return false;
        if (isJump(op)) {
            int t = jumpTarget(code, off);
            int td = op == OP_FOR_ITER ? d - 1 : op == OP_TRY ? d + 1 : after;
            if (t <= off && depth[t] < 0) return false;   /* backward into code we called dead */
            if (!setDepth(depth, t, td)) return false;
        }
        if (op == OP_JUMP || op == OP_LOOP || op == OP_RETURN || op == OP_RAISE) continue;
        if (next >= n || !setDepth(depth, next, after)) return false;
    }
    return true;
}

/* the analysis, shared with the LLVM IR generator */
int native_instrLength(ObjFunction* f, int off) { return instrLength(f, off); }
bool native_isJump(uint8_t op) { return isJump(op); }
int native_jumpTarget(const uint8_t* code, int off) { return jumpTarget(code, off); }
bool native_analyze(ObjFunction* f, uint8_t* start, uint8_t* target) { return analyze(f, start, target); }
bool native_analyzeDepth(ObjFunction* f, int* depth) { return analyzeDepth(f, depth); }
uint32_t native_fingerprint(ObjFunction** fns, int count) { return fingerprint(fns, count); }
const char* native_opName(int op) { return op >= 0 && op < OP_COUNT_ && opNames[op] ? opNames[op] : "?"; }

/* ------------------------------------------------------------------ */
/* C generation                                                        */
/* ------------------------------------------------------------------ */

static const char* preamble =
    "/* generated by `copper build --native`; do not edit */\n"
    "#include <stdint.h>\n"
    "#include <stdbool.h>\n"
    "#include <stddef.h>\n"
    "#if defined(_WIN32)\n"
    "#define CPR_EXPORT __declspec(dllexport)\n"
    "#else\n"
    "#define CPR_EXPORT __attribute__((visibility(\"default\")))\n"
    "#endif\n"
    "\n"
    "/* runtime ABI: must match vm.h / value.h */\n"
    "typedef enum { VAL_NIL, VAL_BOOL, VAL_INT, VAL_FLOAT, VAL_OBJ } ValueType;\n"
    "typedef struct { ValueType type; union { bool b; int64_t i; double f; void* obj; } as; } Value;\n"
    "typedef struct { void* frame; Value* slots; Value* k; uint8_t* code; Value** sp; uint8_t** ip; } NativeCtx;\n"
    "typedef struct { void* table; void* globals; uint32_t version; int32_t index; } GlobalCache;\n"
    "typedef struct {\n"
    "    int abi, valueSize;\n"
    "    bool (*exec)(void* frame, uint8_t* ip);   /* runs one instruction in the VM */\n"
    "    int (*handle)(void* frame);               /* after an exception: handler offset or -1 */\n"
    "    bool (*falsey)(Value v);\n"
    "    int (*iterNext)(Value iter, Value* out);  /* 1 item, 0 done, -1 exception */\n"
    "    bool (*call)(void* frame, int argc);\n"
    "    bool (*invoke)(void* frame, void* name, int argc);\n"
    "    bool (*ret)(void* frame);\n"
    "    bool (*getGlobal)(void* frame, void* name, GlobalCache* cache);\n"
    "    bool (*setGlobal)(void* frame, void* name);\n"
    "    bool (*getAttr)(void* name);\n"
    "    bool (*setAttr)(void* name);\n"
    "    bool (*getIndex)(void);\n"
    "    bool (*setIndex)(void);\n"
    "    Value (*getUpvalue)(void* frame, int index);\n"
    "    void (*setUpvalue)(void* frame, int index, Value v);\n"
    "    int* frameCount;\n"
    "    bool (*falseyP)(const Value* v);\n"
    "    int (*iterNextP)(const Value* iter, Value* out);\n"
    "    void (*getUpvalueP)(void* frame, int index, Value* out);\n"
    "    void (*setUpvalueP)(void* frame, int index, const Value* v);\n"
    "} NativeAPI;\n"
    "static const NativeAPI* api;\n"
    "\n"
    "/* the stack pointer lives in a local: it is written back (with the instruction pointer, for\n"
    "   tracebacks) before every call into the runtime and reloaded afterwards */\n"
    "#define EXEC(o) do { *spp = sp; if (!A->exec(frame, code + (o))) goto exc; sp = *spp; } while (0)\n"
    "#define RT(next, call) do { *spp = sp; *ipp = code + (next); if (!(call)) goto exc; sp = *spp; } while (0)\n"
    "#define IS(v, t) ((v).type == (t))\n"
    "#define NUMERIC(v) ((v).type == VAL_INT || (v).type == VAL_FLOAT)\n"
    "#define NUM(v) ((v).type == VAL_INT ? (double)(v).as.i : (v).as.f)\n"
    "static Value mkbool(bool b) { Value v; v.type = VAL_BOOL; v.as.i = 0; v.as.b = b; return v; }\n"
    "static Value mknil(void) { Value v; v.type = VAL_NIL; v.as.i = 0; return v; }\n"
    "static Value mkfloat(double f) { Value v; v.type = VAL_FLOAT; v.as.f = f; return v; }\n"
    "static Value mkint(int64_t i) { Value v; v.type = VAL_INT; v.as.i = i; return v; }\n"
    "static bool falsey(Value v) {\n"
    "    if (v.type == VAL_BOOL) return !v.as.b;\n"
    "    if (v.type == VAL_NIL) return true;\n"
    "    if (v.type == VAL_INT) return v.as.i == 0;\n"
    "    return api->falsey(v);\n"
    "}\n"
    "#if defined(__GNUC__) || defined(__clang__)\n"
    "#define ADD_OV(a, b, r) __builtin_add_overflow(a, b, r)\n"
    "#define SUB_OV(a, b, r) __builtin_sub_overflow(a, b, r)\n"
    "#define MUL_OV(a, b, r) __builtin_mul_overflow(a, b, r)\n"
    "#else\n"
    "static int ADD_OV(int64_t a, int64_t b, int64_t* r) {\n"
    "    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return 1;\n"
    "    *r = a + b; return 0;\n"
    "}\n"
    "static int SUB_OV(int64_t a, int64_t b, int64_t* r) {\n"
    "    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return 1;\n"
    "    *r = a - b; return 0;\n"
    "}\n"
    "static int MUL_OV(int64_t a, int64_t b, int64_t* r) {\n"
    "    if (a > 0) { if (b > 0 ? a > INT64_MAX / b : b < INT64_MIN / a) return 1; }\n"
    "    else if (b > 0) { if (a < INT64_MIN / b) return 1; }\n"
    "    else if (a != 0 && b < INT64_MAX / a) return 1;\n"
    "    *r = a * b; return 0;\n"
    "}\n"
    "#endif\n"
    "\n";

typedef struct {
    int* items;
    int count, capacity;
} IntList;

static void intAdd(IntList* s, int v) {
    for (int i = 0; i < s->count; i++)
        if (s->items[i] == v) return;
    if (s->count == s->capacity) {
        s->capacity = s->capacity ? s->capacity * 2 : 16;
        s->items = (int*)realloc(s->items, sizeof(int) * (size_t)s->capacity);
    }
    s->items[s->count++] = v;
}

static const char* cmpOp(OpCode op) {
    switch (op) {
        case OP_LT: return "<";
        case OP_LE: return "<=";
        case OP_GT: return ">";
        case OP_GE: return ">=";
        case OP_EQ: return "==";
        default: return "!=";
    }
}

/* ---- virtual operand stack ----
   Values made by inline instructions stay in C locals instead of the VM stack: entry i of the
   virtual stack lives in t<i>, and constants are not even loaded until they are needed. The
   entries sit on top of the real VM stack (sp). Before anything that calls into the runtime they
   are written to the VM stack ("flushed"): the runtime takes its operands from there and the
   garbage collector only sees values that are there. Jump targets start with no entries. */
#define VMAX 16

typedef struct {
    bool isConst;   /* the constant K[k], not loaded */
    int k;
} VEntry;

typedef struct {
    StrBuf* o;
    ObjFunction* f;
    VEntry e[VMAX];
    int n;          /* entries above the real stack */
    int temps;      /* how many t<i> the function needs */
} VStack;

/* the pieces of C that read an entry */
typedef struct {
    char x[32];                 /* the Value */
    char isInt[40], i[48];      /* int test / payload */
    char isFloat[40], fl[32];
    char numeric[40], num[64];  /* int or float / as double */
    char b[32];                 /* bool payload */
} Opnd;

static void opnd(VStack* v, int pos, Opnd* p) {
    if (v->e[pos].isConst) {
        int k = v->e[pos].k;
        Value c = v->f->chunk.constants.values[k];
        snprintf(p->x, sizeof p->x, "K[%d]", k);
        strcpy(p->isInt, IS_INT(c) ? "1" : "0");
        strcpy(p->isFloat, IS_FLOAT(c) ? "1" : "0");
        strcpy(p->numeric, IS_INT(c) || IS_FLOAT(c) ? "1" : "0");
        if (IS_INT(c)) {
            /* a literal lets the C compiler fold it (x % 7 becomes a multiplication) */
            if (AS_INT(c) == INT64_MIN) strcpy(p->i, "(-9223372036854775807LL - 1)");
            else snprintf(p->i, sizeof p->i, "(%lldLL)", (long long)AS_INT(c));
            snprintf(p->num, sizeof p->num, "((double)%s)", p->i);
        } else {
            strcpy(p->i, "0");
            if (IS_FLOAT(c)) snprintf(p->num, sizeof p->num, "K[%d].as.f", k);
            else strcpy(p->num, "0.0");
        }
        if (IS_FLOAT(c)) snprintf(p->fl, sizeof p->fl, "K[%d].as.f", k);
        else strcpy(p->fl, "0.0");
        snprintf(p->b, sizeof p->b, "K[%d].as.b", k);
    } else {
        snprintf(p->x, sizeof p->x, "t%d", pos);
        snprintf(p->isInt, sizeof p->isInt, "IS(t%d, VAL_INT)", pos);
        snprintf(p->i, sizeof p->i, "t%d.as.i", pos);
        snprintf(p->isFloat, sizeof p->isFloat, "IS(t%d, VAL_FLOAT)", pos);
        snprintf(p->fl, sizeof p->fl, "t%d.as.f", pos);
        snprintf(p->numeric, sizeof p->numeric, "NUMERIC(t%d)", pos);
        snprintf(p->num, sizeof p->num, "NUM(t%d)", pos);
        snprintf(p->b, sizeof p->b, "t%d.as.b", pos);
    }
}

static void vTrack(VStack* v) {
    if (v->n > v->temps) v->temps = v->n;
}

/* writes the bottom m entries to the VM stack */
static void vStore(VStack* v, int m) {
    for (int i = 0; i < m; i++) {
        Opnd p;
        opnd(v, i, &p);
        sb_printf(v->o, " sp[%d] = %s;", i, p.x);
    }
    sb_printf(v->o, " sp += %d;", m);
}

static void vFlush(VStack* v) {
    if (v->n == 0) return;
    sb_puts(v->o, "   ");
    vStore(v, v->n);
    sb_puts(v->o, "\n");
    v->n = 0;
}

/* flushes all but the top `keep` entries */
static void vFlushBelow(VStack* v, int keep) {
    int m = v->n - keep;
    if (m <= 0) return;
    sb_puts(v->o, "   ");
    vStore(v, m);
    for (int j = 0; j < keep; j++) {
        v->e[j] = v->e[j + m];
        if (!v->e[j].isConst) sb_printf(v->o, " t%d = t%d;", j, j + m);
    }
    sb_puts(v->o, "\n");
    v->n = keep;
}

/* makes the top k values entries, taking them from the VM stack when needed */
static void vNeed(VStack* v, int k) {
    int m = k - v->n;
    if (m <= 0) return;
    sb_puts(v->o, "   ");
    for (int j = v->n - 1; j >= 0; j--) {
        v->e[j + m] = v->e[j];
        if (!v->e[j].isConst) sb_printf(v->o, " t%d = t%d;", j + m, j);
    }
    for (int j = 0; j < m; j++) {
        v->e[j].isConst = false;
        sb_printf(v->o, " t%d = sp[%d];", j, j - m);
    }
    sb_printf(v->o, " sp -= %d;\n", m);
    v->n = k;
    vTrack(v);
}

/* a new entry; the caller assigns t<returned index> */
static int vPush(VStack* v) {
    if (v->n == VMAX) vFlush(v);
    v->e[v->n].isConst = false;
    v->n++;
    vTrack(v);
    return v->n - 1;
}

static void vMaterialize(VStack* v, int i) {
    if (!v->e[i].isConst) return;
    sb_printf(v->o, "    t%d = K[%d];\n", i, v->e[i].k);
    v->e[i].isConst = false;
}

/* slow path of an instruction whose `pops` operands are the only entries: the interpreter runs
   it on the VM stack and its result comes back into t0 */
static void vSlow(VStack* v, int off, int pops) {
    sb_puts(v->o, "{");
    vStore(v, pops);
    sb_printf(v->o, " EXEC(%d); t0 = *--sp; }", off);
}

/* +, -, *: int fast path (overflow goes to the VM, which switches to float) and float path */
static void emitArith(VStack* v, int off, const char* ov, char op) {
    vNeed(v, 2);
    vFlushBelow(v, 2);
    Opnd a, b;
    opnd(v, 0, &a);
    opnd(v, 1, &b);
    sb_puts(v->o, "    { int64_t r;\n");
    sb_printf(v->o, "      if (%s && %s && !%s(%s, %s, &r)) t0 = mkint(r);\n", a.isInt, b.isInt, ov, a.i, b.i);
    sb_printf(v->o, "      else if (%s && %s) t0 = mkfloat(%s %c %s);\n", a.numeric, b.numeric, a.num, op, b.num);
    sb_puts(v->o, "      else ");
    vSlow(v, off, 2);
    sb_puts(v->o, " }\n");
    v->n = 1;
    v->e[0].isConst = false;
}

/* whether entry pos is a constant, and which */
static bool vConst(VStack* v, int pos, Value* c) {
    if (!v->e[pos].isConst) return false;
    *c = v->f->chunk.constants.values[v->e[pos].k];
    return true;
}

/* an operation whose inline path can never run (a constant zero divisor, a constant string
   operand) is emitted as the VM call alone: smaller, and MSVC rejects a constant division by
   zero even in a dead branch (C2124) */
static void emitSlowOnly(VStack* v, int off, int pops) {
    sb_puts(v->o, "    ");
    vSlow(v, off, pops);
    sb_puts(v->o, "\n");
    v->n = 1;
    v->e[0].isConst = false;
}

static void emitDiv(VStack* v, int off) {
    vNeed(v, 2);
    vFlushBelow(v, 2);
    Value c;
    if ((vConst(v, 0, &c) && !IS_INT(c) && !IS_FLOAT(c)) ||
        (vConst(v, 1, &c) && (IS_INT(c) ? AS_INT(c) == 0 : !IS_FLOAT(c) || AS_FLOAT(c) == 0.0))) {
        emitSlowOnly(v, off, 2);
        return;
    }
    Opnd a, b;
    opnd(v, 0, &a);
    opnd(v, 1, &b);
    sb_printf(v->o, "    if (%s && %s && %s != 0.0) t0 = mkfloat(%s / %s);\n    else ", a.numeric, b.numeric, b.num, a.num, b.num);
    vSlow(v, off, 2);
    sb_puts(v->o, "\n");
    v->n = 1;
    v->e[0].isConst = false;
}

/* // and %: ints with floor semantics; zero, -1 and floats go to the VM */
static void emitFloorOp(VStack* v, int off, bool mod) {
    vNeed(v, 2);
    vFlushBelow(v, 2);
    Value c;
    if ((vConst(v, 0, &c) && !IS_INT(c)) ||
        (vConst(v, 1, &c) && (!IS_INT(c) || AS_INT(c) == 0 || AS_INT(c) == -1))) {
        emitSlowOnly(v, off, 2);   /* also "..." % args, the string formatting */
        return;
    }
    Opnd a, b;
    opnd(v, 0, &a);
    opnd(v, 1, &b);
    sb_printf(v->o, "    if (%s && %s && %s != 0 && %s != -1) {\n", a.isInt, b.isInt, b.i, b.i);
    sb_printf(v->o, "      int64_t x = %s, y = %s, q = x / y, m = x %% y;\n", a.i, b.i);
    sb_printf(v->o, "      if (m != 0 && ((m < 0) != (y < 0))) { q--; m += y; }\n      t0 = mkint(%s);\n    } else ", mod ? "m" : "q");
    vSlow(v, off, 2);
    sb_puts(v->o, "\n");
    v->n = 1;
    v->e[0].isConst = false;
}

static void emitNeg(VStack* v, int off) {
    vNeed(v, 1);
    vFlushBelow(v, 1);
    Value c;
    if (vConst(v, 0, &c) && !IS_FLOAT(c) && (!IS_INT(c) || AS_INT(c) == INT64_MIN)) {
        emitSlowOnly(v, off, 1);
        return;
    }
    Opnd a;
    opnd(v, 0, &a);
    sb_printf(v->o, "    if (%s && %s != INT64_MIN) t0 = mkint(-%s);\n", a.isInt, a.i, a.i);
    sb_printf(v->o, "    else if (%s) t0 = mkfloat(-%s);\n    else ", a.isFloat, a.fl);
    vSlow(v, off, 1);
    sb_puts(v->o, "\n");
    v->n = 1;
    v->e[0].isConst = false;
}

/* comparison; with jumpTo >= 0 it is fused with the POP_JUMP_IF_FALSE that follows it */
static void emitCompare(VStack* v, int off, OpCode op, int jumpTo) {
    const char* c = cmpOp(op);
    bool eq = op == OP_EQ || op == OP_NE;
    vNeed(v, 2);
    vFlushBelow(v, 2);
    Opnd a, b;
    opnd(v, 0, &a);
    opnd(v, 1, &b);
    const char* set = jumpTo >= 0 ? "r = (" : "t0 = mkbool(";
    sb_puts(v->o, jumpTo >= 0 ? "    { bool r;\n" : "    {\n");
    sb_printf(v->o, "      if (%s && %s) %s%s %s %s);\n", a.isInt, b.isInt, set, a.i, c, b.i);
    if (eq) {
        sb_printf(v->o, "      else if (%s && %s) %s%s %s %s);\n", a.numeric, b.numeric, set, a.num, c, b.num);
        sb_printf(v->o, "      else if (IS(%s, VAL_BOOL) && IS(%s, VAL_BOOL)) %s%s %s %s);\n", a.x, b.x, set, a.b, c, b.b);
        sb_printf(v->o, "      else if (IS(%s, VAL_NIL) && IS(%s, VAL_NIL)) %s0 %s 0);\n", a.x, b.x, set, c);
    } else {
        sb_printf(v->o, "      else if (%s && %s) %s%s %s %s);\n", a.isFloat, b.isFloat, set, a.fl, c, b.fl);
    }
    if (jumpTo >= 0) {
        sb_puts(v->o, "      else {");
        vStore(v, 2);
        sb_printf(v->o, " EXEC(%d); r = !falsey(*--sp); }\n      if (!r) goto L%d; }\n", off, jumpTo);
        v->n = 0;
    } else {
        sb_puts(v->o, "      else ");
        vSlow(v, off, 2);
        sb_puts(v->o, " }\n");
        v->n = 1;
        v->e[0].isConst = false;
    }
}

/* `is` never calls user code: always inline */
static void emitIs(VStack* v, int jumpTo) {
    vNeed(v, 2);
    if (jumpTo >= 0) vFlushBelow(v, 2);
    int pa = v->n - 2;
    Opnd a, b;
    opnd(v, pa, &a);
    opnd(v, pa + 1, &b);
    sb_printf(v->o, "    { bool r = %s.type == %s.type && (%s.type == VAL_NIL || (%s.type == VAL_BOOL ? %s.as.b == %s.as.b :\n",
              a.x, b.x, a.x, a.x, a.x, b.x);
    sb_printf(v->o, "        %s.type == VAL_FLOAT ? %s.as.f == %s.as.f : %s.type == VAL_OBJ ? %s.as.obj == %s.as.obj : %s.as.i == %s.as.i));\n",
              a.x, a.x, b.x, a.x, a.x, b.x, a.x, b.x);
    if (jumpTo >= 0) {
        sb_printf(v->o, "      if (!r) goto L%d; }\n", jumpTo);
        v->n = 0;
    } else {
        sb_printf(v->o, "      t%d = mkbool(r); }\n", pa);
        v->n = pa + 1;
        v->e[pa].isConst = false;
    }
}

/* copies entry `from` to a new entry on top */
static void vDupEntry(VStack* v, int from) {
    VEntry e = v->e[from];
    int to = vPush(v);
    v->e[to] = e;
    if (!e.isConst) sb_printf(v->o, "    t%d = t%d;\n", to, from);
}

/* depth: from analyzeDepth, or NULL when it failed: then nothing stays in C locals between
   instructions (every instruction leaves its results on the VM stack) */
static void emitFunction(StrBuf* out, ObjFunction* f, int index, const uint8_t* target, const int* depth) {
    const uint8_t* code = f->chunk.code;
    int n = f->chunk.count;
    IntList handlers = {NULL, 0, 0};
    StrBuf body;
    sb_init(&body);
    VStack vs;
    memset(&vs, 0, sizeof vs);
    vs.o = &body;
    vs.f = f;
    VStack* v = &vs;
    StrBuf* o = &body;

    /* without try blocks and without closures over its locals, returning needs no handler or
       upvalue bookkeeping: it is done inline */
    bool simpleReturn = true;
    for (int off = 0; off < n; off += instrLength(f, off)) {
        if (code[off] == OP_TRY) simpleReturn = false;
        if (code[off] == OP_CLOSURE) {
            int count = AS_FUNCTION(f->chunk.constants.values[u16at(code, off + 1)])->upvalueCount;
            for (int i = 0; i < count; i++)
                if (code[off + 4 + 2 * i]) simpleReturn = false;
        }
    }

    for (int off = 0; off < n;) {
        OpCode op = (OpCode)code[off];
        int next = off + instrLength(f, off);
        if (depth && depth[off] < 0) {   /* unreachable */
            off = next;
            continue;
        }
        if (target[off]) {
            vFlush(v);
            sb_printf(o, "L%d: ;\n", off);
        }
        /* a local whose slot is still an entry (locals start as pushed values) must be in memory */
        if ((op == OP_GET_LOCAL || op == OP_SET_LOCAL) && depth && code[off + 1] >= depth[off] - v->n) vFlush(v);
        sb_printf(o, "    /* %d: %s, line %d */\n", off, opNames[op] ? opNames[op] : "?", f->chunk.lines[off]);
        switch (op) {
            case OP_CONSTANT: {
                VEntry e = {true, u16at(code, off + 1)};
                if (v->n == VMAX) vFlush(v);
                v->e[v->n++] = e;
                vTrack(v);
                break;
            }
            case OP_NIL: sb_printf(o, "    t%d = mknil();\n", vPush(v)); break;
            case OP_TRUE: sb_printf(o, "    t%d = mkbool(1);\n", vPush(v)); break;
            case OP_FALSE: sb_printf(o, "    t%d = mkbool(0);\n", vPush(v)); break;
            case OP_POP:
                if (v->n > 0) v->n--;
                else sb_puts(o, "    sp--;\n");
                break;
            case OP_DUP:
                if (v->n + 1 > VMAX) vFlush(v);
                vNeed(v, 1);
                vDupEntry(v, v->n - 1);
                break;
            case OP_DUP2:
                if (v->n + 2 > VMAX) vFlush(v);
                vNeed(v, 2);
                vDupEntry(v, v->n - 2);
                vDupEntry(v, v->n - 2);
                break;
            case OP_SWAP: {
                vNeed(v, 2);
                int a = v->n - 2;
                vMaterialize(v, a);
                vMaterialize(v, a + 1);
                sb_printf(o, "    { Value x = t%d; t%d = t%d; t%d = x; }\n", a, a, a + 1, a + 1);
                break;
            }
            case OP_ROT3: {   /* [a b c] -> [b c a] */
                vNeed(v, 3);
                int a = v->n - 3;
                for (int i = 0; i < 3; i++) vMaterialize(v, a + i);
                sb_printf(o, "    { Value x = t%d; t%d = t%d; t%d = t%d; t%d = x; }\n", a, a, a + 1, a + 1, a + 2, a + 2);
                break;
            }
            case OP_GET_LOCAL: sb_printf(o, "    t%d = slots[%d];\n", vPush(v), code[off + 1]); break;
            case OP_SET_LOCAL: {
                vNeed(v, 1);
                Opnd p;
                opnd(v, v->n - 1, &p);
                sb_printf(o, "    slots[%d] = %s;\n", code[off + 1], p.x);
                v->n--;
                break;
            }
            case OP_GET_UPVALUE: sb_printf(o, "    t%d = A->getUpvalue(frame, %d);\n", vPush(v), code[off + 1]); break;
            case OP_SET_UPVALUE: {
                vNeed(v, 1);
                Opnd p;
                opnd(v, v->n - 1, &p);
                sb_printf(o, "    A->setUpvalue(frame, %d, %s);\n", code[off + 1], p.x);
                v->n--;
                break;
            }

            case OP_ADD: emitArith(v, off, "ADD_OV", '+'); break;
            case OP_SUB: emitArith(v, off, "SUB_OV", '-'); break;
            case OP_MUL: emitArith(v, off, "MUL_OV", '*'); break;
            case OP_DIV: emitDiv(v, off); break;
            case OP_FLOORDIV: emitFloorOp(v, off, false); break;
            case OP_MOD: emitFloorOp(v, off, true); break;
            case OP_NEG: emitNeg(v, off); break;
            case OP_NOT: {
                vNeed(v, 1);
                int pos = v->n - 1;
                Opnd p;
                opnd(v, pos, &p);
                sb_printf(o, "    t%d = mkbool(falsey(%s));\n", pos, p.x);
                v->e[pos].isConst = false;
                break;
            }
            case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: case OP_IS: {
                int jumpTo = -1;
                if (next < n && code[next] == OP_POP_JUMP_IF_FALSE && !target[next]) {
                    jumpTo = jumpTarget(code, next);
                    next += 3;
                }
                if (op == OP_IS) emitIs(v, jumpTo);
                else emitCompare(v, off, op, jumpTo);
                break;
            }

            case OP_JUMP: case OP_LOOP:
                vFlush(v);
                sb_printf(o, "    goto L%d;\n", jumpTarget(code, off));
                break;
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: {
                /* `and` / `or`: the value stays on the stack */
                vNeed(v, 1);
                vFlushBelow(v, 1);
                Opnd p;
                opnd(v, 0, &p);
                sb_printf(o, "    if (%sfalsey(%s)) { sp[0] = %s; sp++; goto L%d; }\n", op == OP_JUMP_IF_TRUE ? "!" : "",
                          p.x, p.x, jumpTarget(code, off));
                break;
            }
            case OP_POP_JUMP_IF_FALSE: {
                vNeed(v, 1);
                vFlushBelow(v, 1);
                Opnd p;
                opnd(v, 0, &p);
                sb_printf(o, "    if (falsey(%s)) goto L%d;\n", p.x, jumpTarget(code, off));
                v->n = 0;
                break;
            }
            case OP_FOR_ITER:
                vFlush(v);
                sb_printf(o, "    { Value x; int r; *spp = sp; *ipp = code + %d; r = A->iterNext(sp[-1], &x); sp = *spp;\n", next);
                sb_printf(o, "      if (r < 0) goto exc;\n      if (r == 0) { sp--; goto L%d; }\n", jumpTarget(code, off));
                sb_printf(o, "      t%d = x; }\n", vPush(v));
                break;

            /* runtime calls: everything goes to the VM stack first */
            case OP_GET_GLOBAL:
                vFlush(v);
                sb_printf(o, "    { static GlobalCache gc = {0, 0, 0, -1}; RT(%d, A->getGlobal(frame, K[%d].as.obj, &gc)); }\n",
                          next, u16at(code, off + 1));
                break;
            case OP_SET_GLOBAL:
                vFlush(v);
                sb_printf(o, "    RT(%d, A->setGlobal(frame, K[%d].as.obj));\n", next, u16at(code, off + 1));
                break;
            case OP_GET_ATTR:
                vFlush(v);
                sb_printf(o, "    RT(%d, A->getAttr(K[%d].as.obj));\n", next, u16at(code, off + 1));
                break;
            case OP_SET_ATTR:
                vFlush(v);
                sb_printf(o, "    RT(%d, A->setAttr(K[%d].as.obj));\n", next, u16at(code, off + 1));
                break;
            case OP_GET_INDEX: vFlush(v); sb_printf(o, "    RT(%d, A->getIndex());\n", next); break;
            case OP_SET_INDEX: vFlush(v); sb_printf(o, "    RT(%d, A->setIndex());\n", next); break;
            case OP_CALL: vFlush(v); sb_printf(o, "    RT(%d, A->call(frame, %d));\n", next, code[off + 1]); break;
            case OP_INVOKE:
                vFlush(v);
                sb_printf(o, "    RT(%d, A->invoke(frame, K[%d].as.obj, %d));\n", next, u16at(code, off + 1), code[off + 3]);
                break;
            case OP_RETURN:
                if (simpleReturn) {
                    vNeed(v, 1);
                    Opnd p;
                    opnd(v, v->n - 1, &p);
                    sb_printf(o, "    slots[0] = %s; *spp = slots + 1; (*A->frameCount)--; return true;\n", p.x);
                    v->n = 0;
                } else {
                    vFlush(v);
                    sb_puts(o, "    *spp = sp; return A->ret(frame);\n");
                }
                break;
            case OP_TRY:
                vFlush(v);
                intAdd(&handlers, jumpTarget(code, off));
                sb_printf(o, "    EXEC(%d);\n", off);
                break;
            default:
                vFlush(v);
                sb_printf(o, "    EXEC(%d);\n", off);
                break;
        }
        if (!depth) vFlush(v);
        off = next;
    }

    sb_printf(out, "/* %s (line %d) */\n", f->name ? f->name->chars : "<module>", n > 0 ? f->chunk.lines[0] : 0);
    sb_printf(out, "static bool f%d(const NativeCtx* c) {\n", index);
    sb_puts(out, "    const NativeAPI* const A = api;\n    void* const frame = c->frame;\n");
    sb_puts(out, "    Value* const slots = c->slots;\n    const Value* const K = c->k;\n    uint8_t* const code = c->code;\n");
    sb_puts(out, "    Value** const spp = c->sp;\n    uint8_t** const ipp = c->ip;\n    Value* sp = *spp;\n");
    if (vs.temps > 0) {
        sb_puts(out, "    Value");
        for (int i = 0; i < vs.temps; i++) sb_printf(out, "%s t%d", i ? "," : "", i);
        sb_puts(out, ";\n");
    }
    sb_puts(out, "    (void)slots; (void)K; (void)code; (void)ipp; (void)frame;\n");
    sb_append(out, body.data ? body.data : "", body.length);
    sb_free(&body);
    sb_puts(out, "    return false;  /* not reached: every function ends with RETURN */\n");
    sb_puts(out, "exc:\n    { int t = A->handle(frame); sp = *spp;\n      switch (t) {\n");
    for (int i = 0; i < handlers.count; i++) sb_printf(out, "        case %d: goto L%d;\n", handlers.items[i], handlers.items[i]);
    sb_puts(out, "        default: return false;\n      } }\n}\n\n");
    free(handlers.items);
}

bool native_generate(ObjFunction** fns, int count, StrBuf* out) {
    sb_puts(out, preamble);
    for (int i = 0; i < count; i++) {
        ObjFunction* f = fns[i];
        if (f->isGenerator) continue;   /* a generator's frame is suspended mid-way: it stays bytecode */
        size_t n = (size_t)(f->chunk.count > 0 ? f->chunk.count : 1);
        uint8_t* start = (uint8_t*)calloc(n, 1);
        uint8_t* target = (uint8_t*)calloc(n, 1);
        int* depth = (int*)malloc(sizeof(int) * n);
        bool ok = analyze(f, start, target);
        if (ok) emitFunction(out, f, i, target, analyzeDepth(f, depth) ? depth : NULL);
        free(start);
        free(target);
        free(depth);
        if (!ok) return false;
    }
    sb_printf(out, "static bool (*const table[%d])(const NativeCtx*) = {", count > 0 ? count : 1);
    for (int i = 0; i < count; i++) {
        sb_puts(out, i % 16 ? ", " : (i ? ",\n    " : "\n    "));
        if (fns[i]->isGenerator) sb_puts(out, "0");
        else sb_printf(out, "f%d", i);
    }
    if (count == 0) sb_puts(out, "0");
    sb_puts(out, "\n};\n\n");
    sb_printf(out,
              "CPR_EXPORT int copper_native_init(const void* runtime, int count, uint32_t fingerprint, void** out) {\n"
              "    const NativeAPI* a = (const NativeAPI*)runtime;\n"
              "    int i;\n"
              "    if (a->abi != %d || a->valueSize != (int)sizeof(Value)) return 1;\n"
              "    if (count != %d || fingerprint != %uu) return 2;\n"
              "    api = a;\n"
              "    for (i = 0; i < count; i++) out[i] = (void*)table[i];\n"
              "    return 0;\n"
              "}\n",
              COPPER_NATIVE_ABI, count, (unsigned)fingerprint(fns, count));
    return true;
}

/* ------------------------------------------------------------------ */
/* loading                                                             */
/* ------------------------------------------------------------------ */

typedef int (*NativeInitFn)(const void* runtime, int count, uint32_t fingerprint, void** out);

bool native_load(const char* lib, size_t libSize, ObjFunction** fns, int count, bool bind, char* err,
                 size_t errSize) {
    void* h = dynlib_openBytes(lib, libSize, "native", err, errSize);
    if (!h) return false;
    NativeInitFn init = (NativeInitFn)dynlib_symbol(h, "copper_native_init");
    if (!init) {
        snprintf(err, errSize, "copper_native_init not found in the native library");
        return false;
    }
    void** table = (void**)malloc(sizeof(void*) * (size_t)(count > 0 ? count : 1));
    int rc = init(vm_nativeApi(), count, fingerprint(fns, count), table);
    if (rc != 0) {
        snprintf(err, errSize, "%s", rc == 1 ? "native code built for another runtime version"
                                             : "native code does not match the program");
        free(table);
        return false;
    }
    if (bind)
        for (int i = 0; i < count; i++) fns[i]->nativeCode = table[i];
    free(table);
    return true;
}

/* ------------------------------------------------------------------ */
/* C compiler                                                          */
/* ------------------------------------------------------------------ */

static const char* baseName(const char* path) {
    const char* base = path;
    for (const char* p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static bool isMsvc(const char* cc) {
    const char* b = baseName(cc);
    return strcmp(b, "cl") == 0 || strcmp(b, "cl.exe") == 0 || strcmp(b, "clang-cl") == 0 ||
           strcmp(b, "clang-cl.exe") == 0;
}

/* runs a shell command; output is redirected by the caller */
static int shell(const char* cmd) {
#ifdef _WIN32
    /* cmd.exe /c drops the first and the last quote of a line that starts with one */
    size_t n = strlen(cmd) + 3;
    char* wrapped = (char*)malloc(n);
    snprintf(wrapped, n, "\"%s\"", cmd);
    int r = platform_system(wrapped);
    free(wrapped);
    return r;
#else
    return platform_system(cmd);
#endif
}

/* the compiler as it goes on a command line: on POSIX $CC may carry arguments ("ccache gcc"),
   on Windows a path may contain spaces */
static void compilerWord(const char* cc, char* buf, size_t size) {
#ifdef _WIN32
    if (strchr(cc, ' ') && !strchr(cc, '"')) snprintf(buf, size, "\"%s\"", cc);
    else snprintf(buf, size, "%s", cc);
#else
    snprintf(buf, size, "%s", cc);
#endif
}

static bool compilerWorks(const char* cc) {
    char word[1024], cmd[1200];
    compilerWord(cc, word, sizeof word);
#ifdef _WIN32
    if (isMsvc(cc)) {
        if (strchr(cc, '\\') || strchr(cc, '/')) return platform_fileExists(cc);
        snprintf(cmd, sizeof cmd, "where %s >nul 2>nul", cc);
    } else {
        snprintf(cmd, sizeof cmd, "%s --version >nul 2>nul", word);
    }
#else
    snprintf(cmd, sizeof cmd, "%s --version >/dev/null 2>&1", word);
#endif
    return shell(cmd) == 0;
}

bool native_compilerWorks(const char* cc) { return compilerWorks(cc); }

char* native_findCompiler(const char* requested) {
    const char* candidates[4];
    int n = 0;
    if (requested && *requested) {
        candidates[n++] = requested;
    } else {
        const char* env = getenv("CC");
        if (env && *env) candidates[n++] = env;
#ifdef _WIN32
        candidates[n++] = "cl";
#else
        candidates[n++] = "cc";
#endif
        candidates[n++] = "gcc";
        candidates[n++] = "clang";
    }
    for (int i = 0; i < n; i++) {
        if (compilerWorks(candidates[i])) {
            char* r = (char*)malloc(strlen(candidates[i]) + 1);
            strcpy(r, candidates[i]);
            return r;
        }
    }
    return NULL;
}

static char* joinPath(const char* dir, const char* name) {
    size_t n = strlen(dir) + strlen(name) + 2;
    char* p = (char*)malloc(n);
    snprintf(p, n, "%s%c%s", dir, PATH_SEP, name);
    return p;
}

bool native_compile(const char* csrc, size_t length, const char* cc, bool ir, bool showErrors, char** lib,
                    size_t* libSize) {
    static int counter = 0;
    char* tmp = dynlib_tempDir();
    char name[64];
    snprintf(name, sizeof name, "copper_native_%d_%d", (int)getpid(), counter++);
    char* dir = joinPath(tmp, name);
    free(tmp);
    if (!platform_mkdir(dir)) {
        fprintf(stderr, "copper build: cannot create the directory '%s'\n", dir);
        free(dir);
        return false;
    }
    char* cfile = joinPath(dir, ir ? "program.ll" : "program.c");   /* clang takes .ll files as LLVM IR */
    char* obj = joinPath(dir, "program.obj");
#ifdef _WIN32
    char* out = joinPath(dir, "program.dll");
#else
    char* out = joinPath(dir, "program.so");
#endif
    char* log = joinPath(dir, "compile.log");

    bool ok = platform_writeFile(cfile, csrc, length, false);
    if (ok) {
        char word[1024];
        compilerWord(cc, word, sizeof word);
        size_t size = strlen(word) + strlen(cfile) + strlen(obj) + strlen(out) + strlen(log) + 256;
        char* cmd = (char*)malloc(size);
        if (isMsvc(cc))
            snprintf(cmd, size, "%s /nologo /O2 /LD /w \"%s\" /Fo\"%s\" /Fe\"%s\" /link /NOLOGO > \"%s\" 2>&1", word,
                     cfile, obj, out, log);
        else
#ifdef _WIN32
            snprintf(cmd, size, "%s -O2 -shared -w -o \"%s\" \"%s\" > \"%s\" 2>&1", word, out, cfile, log);
#else
            snprintf(cmd, size, "%s -O2 -shared -fPIC -w -o '%s' '%s' > '%s' 2>&1", word, out, cfile, log);
#endif
        ok = shell(cmd) == 0;
        free(cmd);
        if (!ok && showErrors) {
            char* text = platform_readFile(log, NULL);
            fprintf(stderr, "copper build: the C compiler (%s) failed:\n%s\n", cc, text ? text : "");
            free(text);
        }
    }
    if (ok) {
        *lib = platform_readFile(out, libSize);
        ok = *lib != NULL;
        if (!ok && showErrors) fprintf(stderr, "copper build: the C compiler produced no library\n");
    }

    /* MSVC also leaves an import library and an export file behind */
    const char* files[] = {"program.c", "program.ll", "program.obj", "program.so", "program.dll", "program.lib",
                           "program.exp", "compile.log", NULL};
    for (int i = 0; files[i]; i++) {
        char* p = joinPath(dir, files[i]);
        if (platform_fileExists(p)) platform_remove(p);
        free(p);
    }
    platform_remove(dir);
    free(cfile);
    free(obj);
    free(out);
    free(log);
    free(dir);
    return ok;
}
