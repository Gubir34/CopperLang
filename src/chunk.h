#ifndef COPPER_CHUNK_H
#define COPPER_CHUNK_H

#include "common.h"
#include "value.h"

/* Operand notation: u8 = 1 byte, u16 = 2 bytes big endian */
typedef enum {
    OP_CONSTANT,        /* u16 const */
    OP_NIL,
    OP_TRUE,
    OP_FALSE,
    OP_POP,
    OP_DUP,
    OP_DUP2,
    OP_SWAP,
    OP_ROT3,            /* [a b c] -> [b c a] */

    OP_GET_LOCAL,       /* u8 slot */
    OP_SET_LOCAL,       /* u8 slot (pops) */
    OP_GET_GLOBAL,      /* u16 name */
    OP_SET_GLOBAL,      /* u16 name (pops) */
    OP_GET_UPVALUE,     /* u8 */
    OP_SET_UPVALUE,     /* u8 (pops) */

    OP_GET_ATTR,        /* u16 name: [obj] -> [value] */
    OP_SET_ATTR,        /* u16 name: [obj value] -> [] */
    OP_GET_INDEX,       /* [obj idx] -> [value] */
    OP_SET_INDEX,       /* [obj idx value] -> [] */
    OP_DEL_INDEX,       /* [obj idx] -> [] */
    OP_SLICE,           /* [obj a b c] -> [value] */
    OP_GET_SUPER,       /* u16 name: [self] -> [bound] */

    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_FLOORDIV, OP_MOD, OP_POW,
    OP_BAND, OP_BOR, OP_BXOR,
    OP_NEG, OP_BNOT, OP_NOT,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_IN, OP_IS,

    OP_JUMP,            /* u16 forward */
    OP_JUMP_IF_FALSE,   /* u16 (no pop) */
    OP_JUMP_IF_TRUE,    /* u16 (no pop) */
    OP_POP_JUMP_IF_FALSE, /* u16 (pops) */
    OP_LOOP,            /* u16 backward */

    OP_CALL,            /* u8 argc */
    OP_CALL_KW,         /* u8 argc, u16 const(list of kw names for trailing args) */
    OP_INVOKE,          /* u16 name, u8 argc */
    OP_CLOSURE,         /* u16 fn const, u8 numDefaults, then (u8 isLocal, u8 index) * upvalues */
    OP_RETURN,

    OP_CLASS,           /* u16 name */
    OP_INHERIT,         /* [class super] -> [class] */
    OP_METHOD,          /* u16 name: [class value] -> [class] */

    OP_BUILD_LIST,      /* u16 count */
    OP_BUILD_DICT,      /* u16 pair count */
    OP_LIST_APPEND,     /* u8 depth: list is depth slots below the value */
    OP_DICT_SET,        /* u8 depth */
    OP_GET_ITER,
    OP_FOR_ITER,        /* u16 jump on exhaustion (pops iterator) */
    OP_UNPACK,          /* u8 count: pushes items so that the first item is on top */

    OP_IMPORT,          /* u16 name -> [module] */
    OP_IMPORT_FROM,     /* u16 name: [module] -> [module value] */
    OP_IMPORT_STAR,     /* [module] -> [] */

    OP_TRY,             /* u16 handler offset */
    OP_END_TRY,
    OP_RAISE,           /* [value] */
    OP_EXC_MATCH,       /* [exc type] -> [exc bool] */

    OP_FORMAT,          /* u16 spec const (0xFFFF = none): [value] -> [string] */
    OP_BUILD_STRING,    /* u16 count */
    OP_PRINT_EXPR,      /* REPL echo */
    OP_LIST_EXTEND,     /* [list iterable] -> [list] (items appended) */
    OP_CALL_SPREAD,     /* [callee argList] -> call with the list's items as arguments */
    OP_BUILD_TUPLE,     /* u16 count */
    OP_BUILD_SET,       /* u16 count */
    OP_SET_ADD,         /* u8 depth: set is depth slots below the value */
    OP_YIELD,           /* [value] -> suspends the generator; on resume [sent] */
    OP_GET_YIELD_FROM_ITER, /* [iterable] -> [generator or iterator] */
    OP_YIELD_FROM,      /* [it sent] -> [result] when it is exhausted, else yields its next item */
    OP_CALL_EX,         /* [callee argList kwDict] -> call with spread positional and keyword arguments */
    OP_DICT_UPDATE,     /* u8 mode: [dict mapping] -> [dict]; mode 1 (call **kw): str keys, no repeats */
    OP_UNPACK_EX,       /* u8 before, u8 after: a, *b, c = seq; pushes so that the first item is on top */
    OP_WITH_ENTER,      /* [manager] -> [exit value]: exit is bound __exit__, value is __enter__() */
    OP_WITH_EXIT_EXC,   /* [exit exc] -> [] if exit(type, exc, nil) is true, else re-raises exc */
    OP_SHL, OP_SHR,
    OP_SET_SLICE,       /* [value obj a b c] -> [] */
    OP_DEL_SLICE,       /* [obj a b c] -> [] */
    OP_LIST_TO_TUPLE,   /* [list] -> [tuple] */
    OP_COUNT_
} OpCode;

typedef struct {
    int count;
    int capacity;
    uint8_t* code;
    int* lines;
    ValueArray constants;
} Chunk;

void initChunk(Chunk* chunk);
void freeChunk(Chunk* chunk);
void writeChunk(Chunk* chunk, uint8_t byte, int line);
int addConstant(Chunk* chunk, Value value);

#endif
