#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler.h"
#include "lexer.h"
#include "memory.h"
#include "object.h"

/* ------------------------------------------------------------------ */
/* Parser state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    Token* toks;
    int count;
    int pos;
    const char* path;
    jmp_buf onError;
    bool repl;
    int leftStart;      /* token index where the current left operand began */
    int leftCode;       /* chunk offset where the current left operand began */
} Parser;

typedef enum {
    PREC_NONE,
    PREC_TERNARY,
    PREC_OR,
    PREC_AND,
    PREC_NOT,
    PREC_COMPARISON,
    PREC_BOR,
    PREC_BXOR,
    PREC_BAND,
    PREC_SHIFT,
    PREC_TERM,
    PREC_FACTOR,
    PREC_UNARY,
    PREC_POWER,
    PREC_CALL,
    PREC_PRIMARY,
} Precedence;

typedef void (*ParseFn)(void);

typedef struct {
    ParseFn prefix;
    ParseFn infix;
    Precedence precedence;
} ParseRule;

typedef struct {
    const char* name;
    int length;
    bool captured;
} Local;

typedef struct {
    uint8_t index;
    bool isLocal;
} UpvalueDesc;

typedef enum {
    TYPE_SCRIPT,
    TYPE_FUNCTION,
    TYPE_METHOD,
    TYPE_INIT,
    TYPE_LAMBDA,
} FunctionType;

/* a construct whose clean-up code must run when return, break or continue leave it: the
   finally block of a try (compiled again at each exit) or the __exit__ call of a with */
typedef struct Unwind {
    struct Unwind* enclosing;
    bool isWith;
    int bodyPos;         /* finally: token index of the ':' that starts its block */
    int slot;            /* with: stack slot of the bound __exit__ */
    int tryDepth;        /* handlers open outside the construct */
} Unwind;

typedef struct Loop {
    struct Loop* enclosing;
    int start;
    int breakBase;       /* where this loop's breaks start in the compiler's break list */
    int tryDepth;        /* compiler tryDepth when loop started */
    int tempsAtBreak;    /* temps to pop on break */
    int tempsAtContinue; /* temps to pop on continue */
    Unwind* unwind;      /* clean-ups open when the loop started */
} Loop;

typedef struct {
    const char* name;
    int length;
} NameRef;

/* forward jumps waiting for their target: a growing list (nested statements use it last in, first out) */
typedef struct {
    int* items;
    int count;
    int capacity;
} JumpList;

typedef struct Compiler {
    struct Compiler* enclosing;
    ObjFunction* function;
    FunctionType type;
    Local locals[UINT8_COUNT];
    int localCount;
    UpvalueDesc upvalues[UINT8_COUNT];
    NameRef globalNames[UINT8_COUNT];
    int globalCount;
    NameRef nonlocalNames[UINT8_COUNT];
    int nonlocalCount;
    Loop* loop;
    int tryDepth;
    int temps;           /* hidden values on the stack (iterators, match subjects, ...) */
    Unwind* unwind;      /* innermost finally / with */
    JumpList breaks;     /* the breaks of the open loops */
    JumpList ends;       /* the exits of open if / try / match statements and chained comparisons */
} Compiler;

static Parser P;
static Compiler* current = NULL;
static ObjModule* compilingModule = NULL;

/* heap blocks (f-string sources/token lists) freed after compile */
typedef struct { char* src; TokenList toks; } SubSource;
static SubSource* subSources = NULL;
static int subCount = 0, subCap = 0;

/* import names for `copper build` */
static char** importNames = NULL;
static int importCount = 0, importCap = 0;

/* ------------------------------------------------------------------ */
/* Errors / token helpers                                              */
/* ------------------------------------------------------------------ */

static Token* tok(int i) {
    if (i >= P.count) i = P.count - 1;
    return &P.toks[i];
}
#define CUR (tok(P.pos))
#define PREV (tok(P.pos - 1))

static char lastError[512];
static bool quietErrors;

void compilerSetQuiet(bool quiet) { quietErrors = quiet; }
const char* compilerLastError(void) { return lastError; }

static void errorAt(Token* t, const char* msg) {
    char detail[400];
    if (t->type == T_ERROR) {
        snprintf(detail, sizeof detail, "%.*s", t->length, t->start);
    } else if (t->type == T_EOF) {
        snprintf(detail, sizeof detail, "%s (at end of file)", msg);
    } else if (t->type == T_NEWLINE) {
        snprintf(detail, sizeof detail, "%s (at end of line)", msg);
    } else if (t->type == T_INDENT) {
        snprintf(detail, sizeof detail, "%s (unexpected indent)", msg);
    } else if (t->type == T_DEDENT) {
        snprintf(detail, sizeof detail, "%s (unexpected dedent)", msg);
    } else {
        snprintf(detail, sizeof detail, "%s (near '%.*s')", msg, t->length, t->start);
    }
    snprintf(lastError, sizeof lastError, "%s (%s, line %d)", detail, P.path ? P.path : "<input>", t->line);
    if (!quietErrors) fprintf(stderr, "%s:%d: SyntaxError: %s\n", P.path ? P.path : "<input>", t->line, detail);
    longjmp(P.onError, 1);
}

static void error(const char* msg) { errorAt(PREV, msg); }
static void errorAtCurrent(const char* msg) { errorAt(CUR, msg); }

static void advance(void) {
    if (CUR->type == T_ERROR) errorAtCurrent("");
    if (P.pos < P.count - 1) P.pos++;
    if (CUR->type == T_ERROR) errorAtCurrent("");
}

static bool check(TokenType t) { return CUR->type == t; }
static bool checkAt(int k, TokenType t) { return tok(P.pos + k)->type == t; }

static bool match(TokenType t) {
    if (!check(t)) return false;
    advance();
    return true;
}

static void consume(TokenType t, const char* msg) {
    if (check(t)) { advance(); return; }
    errorAtCurrent(msg);
}

static bool tokEq(Token* t, const char* s) {
    return t->length == (int)strlen(s) && memcmp(t->start, s, t->length) == 0;
}

static bool atStmtEnd(void) {
    TokenType t = CUR->type;
    return t == T_NEWLINE || t == T_SEMICOLON || t == T_EOF || t == T_DEDENT;
}

/* ------------------------------------------------------------------ */
/* Emitting                                                            */
/* ------------------------------------------------------------------ */

static Chunk* chunk(void) { return &current->function->chunk; }

static void emitByte(uint8_t b) { writeChunk(chunk(), b, PREV->line); }
static void emitBytes(uint8_t a, uint8_t b) { emitByte(a); emitByte(b); }
static void emitShort(uint16_t v) { emitByte((uint8_t)(v >> 8)); emitByte((uint8_t)(v & 0xff)); }

static uint16_t makeConstant(Value v) {
    int c = addConstant(chunk(), v);
    if (c > 0xFFFE) error("too many constants in one function");
    return (uint16_t)c;
}

static void emitConstant(Value v) {
    uint16_t c = makeConstant(v);   /* add first: v may be an unrooted fresh object */
    emitByte(OP_CONSTANT);
    emitShort(c);
}

static uint16_t nameConstant(const char* s, int len) {
    return makeConstant(OBJ_VAL(copyString(s, len)));
}

static uint16_t tokenConstant(Token* t) { return nameConstant(t->start, t->length); }

static int emitJump(uint8_t op) {
    emitByte(op);
    emitByte(0xff);
    emitByte(0xff);
    return chunk()->count - 2;
}

static void patchJump(int offset) {
    int jump = chunk()->count - offset - 2;
    if (jump > 0xFFFF) error("too much code to jump over");
    chunk()->code[offset] = (uint8_t)((jump >> 8) & 0xff);
    chunk()->code[offset + 1] = (uint8_t)(jump & 0xff);
}

static void emitLoop(int start) {
    emitByte(OP_LOOP);
    int offset = chunk()->count - start + 2;
    if (offset > 0xFFFF) error("loop body too large");
    emitShort((uint16_t)offset);
}

static void emitReturn(void) {
    if (current->type == TYPE_INIT) emitBytes(OP_GET_LOCAL, 0);
    else emitByte(OP_NIL);
    emitByte(OP_RETURN);
}

/* ------------------------------------------------------------------ */
/* Compiler / scopes                                                   */
/* ------------------------------------------------------------------ */

static void initCompiler(Compiler* c, FunctionType type, const char* name, int nameLen) {
    c->enclosing = current;
    c->function = NULL;
    c->type = type;
    c->localCount = 0;
    c->globalCount = 0;
    c->nonlocalCount = 0;
    c->loop = NULL;
    c->tryDepth = 0;
    c->temps = 0;
    c->unwind = NULL;
    c->breaks.items = c->ends.items = NULL;
    c->breaks.count = c->ends.count = 0;
    c->breaks.capacity = c->ends.capacity = 0;
    current = c;
    c->function = newFunction(compilingModule);
    c->function->name = copyString(name, nameLen);

    Local* local = &c->locals[c->localCount++];
    local->captured = false;
    if (type == TYPE_METHOD || type == TYPE_INIT) {
        c->function->isMethod = true;
        local->name = "self";
        local->length = 4;
    } else {
        local->name = "";
        local->length = 0;
    }
}

/* compilers live on the heap: a function nested in functions would take kilobytes of the C stack
   at each level (small boards have little) */
static Compiler* newCompiler(void) {
    Compiler* c = (Compiler*)malloc(sizeof(Compiler));
    if (!c) {
        fprintf(stderr, "copper: out of memory\n");
        exit(70);
    }
    return c;
}

static void freeCompiler(Compiler* c) {
    free(c->breaks.items);
    free(c->ends.items);
    free(c);
}

static void jumpAdd(JumpList* l, int jump) {
    if (l->count == l->capacity) {
        l->capacity = l->capacity ? l->capacity * 2 : 16;
        l->items = (int*)realloc(l->items, sizeof(int) * (size_t)l->capacity);
        if (!l->items) {
            fprintf(stderr, "copper: out of memory\n");
            exit(70);
        }
    }
    l->items[l->count++] = jump;
}

static void patchJump(int offset);

/* patches the jumps added since base, and forgets them */
static void jumpsPatchFrom(JumpList* l, int base) {
    for (int i = base; i < l->count; i++) patchJump(l->items[i]);
    l->count = base;
}

static ObjFunction* endCompiler(void) {
    emitReturn();
    ObjFunction* f = current->function;
    current = current->enclosing;
    return f;
}

static bool nameIn(NameRef* list, int count, const char* s, int len) {
    for (int i = 0; i < count; i++)
        if (list[i].length == len && memcmp(list[i].name, s, len) == 0) return true;
    return false;
}

static int resolveLocal(Compiler* c, const char* s, int len) {
    for (int i = c->localCount - 1; i >= 0; i--) {
        Local* l = &c->locals[i];
        if (l->length == len && len > 0 && memcmp(l->name, s, len) == 0) return i;
    }
    return -1;
}

static int addUpvalue(Compiler* c, uint8_t index, bool isLocal) {
    int count = c->function->upvalueCount;
    for (int i = 0; i < count; i++)
        if (c->upvalues[i].index == index && c->upvalues[i].isLocal == isLocal) return i;
    if (count == UINT8_COUNT) error("too many closure variables in function");
    c->upvalues[count].isLocal = isLocal;
    c->upvalues[count].index = index;
    return c->function->upvalueCount++;
}

static int resolveUpvalue(Compiler* c, const char* s, int len) {
    if (c->enclosing == NULL || c->enclosing->type == TYPE_SCRIPT) return -1;
    Compiler* e = c->enclosing;
    if (nameIn(e->globalNames, e->globalCount, s, len)) return -1;
    int local = resolveLocal(e, s, len);
    if (local != -1) {
        e->locals[local].captured = true;
        return addUpvalue(c, (uint8_t)local, true);
    }
    int up = resolveUpvalue(e, s, len);
    if (up != -1) return addUpvalue(c, (uint8_t)up, false);
    return -1;
}

static void addLocal(const char* s, int len) {
    if (current->localCount == UINT8_COUNT) error("too many local variables in function");
    Local* l = &current->locals[current->localCount++];
    l->name = s;
    l->length = len;
    l->captured = false;
}

static void emitLoadName(const char* s, int len) {
    if (current->type != TYPE_SCRIPT && !nameIn(current->globalNames, current->globalCount, s, len)) {
        int arg = resolveLocal(current, s, len);
        if (arg != -1) { emitBytes(OP_GET_LOCAL, (uint8_t)arg); return; }
        arg = resolveUpvalue(current, s, len);
        if (arg != -1) { emitBytes(OP_GET_UPVALUE, (uint8_t)arg); return; }
    }
    emitByte(OP_GET_GLOBAL);
    emitShort(nameConstant(s, len));
}

static void emitStoreName(const char* s, int len) {
    if (current->type != TYPE_SCRIPT && !nameIn(current->globalNames, current->globalCount, s, len)) {
        int arg = resolveLocal(current, s, len);
        if (arg != -1) { emitBytes(OP_SET_LOCAL, (uint8_t)arg); return; }
        arg = resolveUpvalue(current, s, len);
        if (arg != -1) { emitBytes(OP_SET_UPVALUE, (uint8_t)arg); return; }
    }
    emitByte(OP_SET_GLOBAL);
    emitShort(nameConstant(s, len));
}

/* ------------------------------------------------------------------ */
/* Pre-scan: find names assigned in a function body (Python scoping)   */
/* ------------------------------------------------------------------ */

static int skipDefBlock(int i) {
    /* i points at 'def' or 'class'; returns index of the first token after its body */
    int depth = 0;
    int j = i;
    while (j < P.count - 1) {
        TokenType t = tok(j)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (t == T_COLON && depth == 0) break;
        j++;
    }
    j++;
    if (tok(j)->type == T_NEWLINE && tok(j + 1)->type == T_INDENT) {
        j += 2;
        int level = 1;
        while (j < P.count - 1 && level > 0) {
            if (tok(j)->type == T_INDENT) level++;
            else if (tok(j)->type == T_DEDENT) level--;
            j++;
        }
        return j;
    }
    while (j < P.count - 1 && tok(j)->type != T_NEWLINE) j++;
    return j;
}

static int bodyEnd(int start) {
    /* start = token after ':' */
    if (tok(start)->type == T_NEWLINE && tok(start + 1)->type == T_INDENT) {
        int j = start + 2, level = 1;
        while (j < P.count - 1 && level > 0) {
            if (tok(j)->type == T_INDENT) level++;
            else if (tok(j)->type == T_DEDENT) level--;
            j++;
        }
        return j;
    }
    int j = start;
    while (j < P.count - 1 && tok(j)->type != T_NEWLINE) j++;
    return j;
}

static bool isAugOp(TokenType t) {
    return t == T_PLUSEQ || t == T_MINUSEQ || t == T_STAREQ || t == T_SLASHEQ || t == T_SLASHSLASHEQ ||
           t == T_PERCENTEQ || t == T_STARSTAREQ || t == T_AMPEQ || t == T_PIPEEQ || t == T_CARETEQ ||
           t == T_LSHIFTEQ || t == T_RSHIFTEQ;
}

static void prescanAdd(NameRef* cands, int* n, Token* t) {
    if (nameIn(cands, *n, t->start, t->length)) return;
    if (*n >= UINT8_COUNT) return;
    cands[*n].name = t->start;
    cands[*n].length = t->length;
    (*n)++;
}

/* index of the ':' that ends a Python-style lambda's parameter list starting at i */
static int skipLambdaParams(int i) {
    int depth = 0;
    for (int j = i + 1;; j++) {
        TokenType t = tok(j)->type;
        if (t == T_EOF || t == T_NEWLINE) return j - 1;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (t == T_COLON && depth == 0) return j;
    }
}

static void prescanBody(int start) {
    int end = bodyEnd(start);
    static NameRef cands[UINT8_COUNT];
    int n = 0;
    int depth = 0;
    bool inFrom = false;
    for (int i = start; i < end; i++) {
        Token* t = tok(i);
        switch (t->type) {
            case T_LPAREN: case T_LBRACKET: case T_LBRACE: depth++; break;
            case T_RPAREN: case T_RBRACKET: case T_RBRACE: depth--; break;
            case T_NEWLINE: case T_SEMICOLON: inFrom = false; break;
            case T_LAMBDA: i = skipLambdaParams(i); break;
            case T_DEF: case T_CLASS:
                if (tok(i + 1)->type == T_NAME) prescanAdd(cands, &n, tok(i + 1));
                i = skipDefBlock(i) - 1;
                break;
            case T_GLOBAL: case T_NONLOCAL: {
                bool g = t->type == T_GLOBAL;
                int j = i + 1;
                while (tok(j)->type == T_NAME) {
                    Token* nt = tok(j);
                    if (g) {
                        if (current->globalCount < UINT8_COUNT) {
                            current->globalNames[current->globalCount].name = nt->start;
                            current->globalNames[current->globalCount++].length = nt->length;
                        }
                    } else if (current->nonlocalCount < UINT8_COUNT) {
                        current->nonlocalNames[current->nonlocalCount].name = nt->start;
                        current->nonlocalNames[current->nonlocalCount++].length = nt->length;
                    }
                    j++;
                    if (tok(j)->type != T_COMMA) break;
                    j++;
                }
                i = j - 1;
                break;
            }
            case T_FOR: {
                int j = i + 1;
                while (j < end && tok(j)->type != T_IN) {
                    if (tok(j)->type == T_NAME && tok(j - 1)->type != T_DOT) prescanAdd(cands, &n, tok(j));
                    j++;
                }
                i = j;
                break;
            }
            case T_AS:
                if (tok(i + 1)->type == T_NAME) prescanAdd(cands, &n, tok(i + 1));
                break;
            case T_FROM: inFrom = true; break;
            case T_IMPORT: {
                int j = i + 1;
                if (inFrom) {
                    if (tok(j)->type == T_LPAREN) j++;
                    while (tok(j)->type == T_NAME) {
                        if (tok(j + 1)->type != T_AS) prescanAdd(cands, &n, tok(j));
                        j++;
                        if (tok(j)->type == T_AS) j += 2;
                        if (tok(j)->type != T_COMMA) break;
                        j++;
                    }
                } else {
                    for (;;) {   /* import a.b, c as d */
                        Token* last = NULL;
                        while (tok(j)->type == T_NAME) {
                            last = tok(j);
                            if (tok(j + 1)->type != T_DOT) break;
                            j += 2;
                        }
                        if (last && tok(j + 1)->type != T_AS) prescanAdd(cands, &n, last);
                        j++;
                        if (tok(j)->type == T_AS) j += 2;
                        if (tok(j)->type != T_COMMA) break;
                        j++;
                    }
                }
                break;
            }
            case T_NAME: {
                if (tok(i - 1)->type == T_DOT) break;
                TokenType nx = tok(i + 1)->type;
                if (nx == T_WALRUS) {
                    prescanAdd(cands, &n, t);
                    break;
                }
                if (depth != 0) break;
                TokenType pv = tok(i - 1)->type;
                bool stmtStart = i == start || pv == T_NEWLINE || pv == T_INDENT || pv == T_DEDENT || pv == T_SEMICOLON;
                if (nx == T_COLON && stmtStart) {
                    prescanAdd(cands, &n, t);   /* x: int = 0 (or a bare x: int) */
                } else if (nx == T_EQ || isAugOp(nx)) {
                    prescanAdd(cands, &n, t);
                } else if (nx == T_COMMA) {
                    /* tuple target? look for a top-level '=' later in the statement */
                    int d = 0;
                    for (int j = i + 1; j < end; j++) {
                        TokenType tt = tok(j)->type;
                        if (tt == T_LPAREN || tt == T_LBRACKET || tt == T_LBRACE) d++;
                        else if (tt == T_RPAREN || tt == T_RBRACKET || tt == T_RBRACE) d--;
                        else if (d == 0 && (tt == T_NEWLINE || tt == T_SEMICOLON || tt == T_COLON)) break;
                        else if (d == 0 && tt == T_EQ) { prescanAdd(cands, &n, t); break; }
                    }
                }
                break;
            }
            default: break;
        }
    }
    for (int i = 0; i < n; i++) {
        if (nameIn(current->globalNames, current->globalCount, cands[i].name, cands[i].length)) continue;
        if (nameIn(current->nonlocalNames, current->nonlocalCount, cands[i].name, cands[i].length)) continue;
        if (resolveLocal(current, cands[i].name, cands[i].length) != -1) continue;
        addLocal(cands[i].name, cands[i].length);
        emitByte(OP_NIL);
    }
}

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

static void expression(void);
static void parsePrecedence(Precedence prec);
static ParseRule* getRule(TokenType type);
static void statement(void);
static void block(void);
static void compileStoreTarget(int start, int end);
static void function(FunctionType type, Token* name);

#define MAX_KWONLY 64
#define MAX_PARAMS (MAX_ARGS + MAX_KWONLY + 2)

typedef struct {
    int defaultPos[MAX_ARGS + MAX_KWONLY];   /* positional defaults, then keyword-only ones */
    int numDefaults;
} ParamInfo;

static void emitClosure(ObjFunction* f, Compiler* fc, ParamInfo* info);
static void generatorExpression(int eltStart, int codeStart);

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decodes escapes in [s, s+len) into a malloc'd buffer. */
static char* decodeEscapes(const char* s, int len, bool raw, int* outLen) {
    char* buf = (char*)malloc(len + 1);
    int n = 0;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c != '\\' || raw || i + 1 >= len) { buf[n++] = c; continue; }
        char e = s[++i];
        switch (e) {
            case 'n': buf[n++] = '\n'; break;
            case 't': buf[n++] = '\t'; break;
            case 'r': buf[n++] = '\r'; break;
            case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
                int v = e - '0';   /* octal, up to three digits: \0, \012, \177 */
                for (int k = 0; k < 2 && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '7'; k++) v = v * 8 + (s[++i] - '0');
                n += utf8Encode(v, buf + n);
                break;
            }
            case 'a': buf[n++] = '\a'; break;
            case 'b': buf[n++] = '\b'; break;
            case 'f': buf[n++] = '\f'; break;
            case 'v': buf[n++] = '\v'; break;
            case 'e': buf[n++] = '\x1b'; break;
            case '\\': buf[n++] = '\\'; break;
            case '\'': buf[n++] = '\''; break;
            case '"': buf[n++] = '"'; break;
            case '{': buf[n++] = '\\'; buf[n++] = '{'; break; /* kept for f-strings */
            case '\n': break;
            case 'x': {
                int v = 0;
                for (int k = 0; k < 2 && i + 1 < len && hexVal(s[i + 1]) >= 0; k++) v = v * 16 + hexVal(s[++i]);
                n += utf8Encode(v, buf + n);
                break;
            }
            case 'U': {
                int v = 0;
                for (int k = 0; k < 8 && i + 1 < len && hexVal(s[i + 1]) >= 0; k++) v = v * 16 + hexVal(s[++i]);
                n += utf8Encode(v, buf + n);
                break;
            }
            case 'u': {
                int v = 0;
                if (i + 1 < len && s[i + 1] == '{') {
                    i++;
                    while (i + 1 < len && s[i + 1] != '}') v = v * 16 + hexVal(s[++i]);
                    i++;
                } else {
                    for (int k = 0; k < 4 && i + 1 < len && hexVal(s[i + 1]) >= 0; k++) v = v * 16 + hexVal(s[++i]);
                }
                n += utf8Encode(v, buf + n);
                break;
            }
            default:
                buf[n++] = '\\';
                buf[n++] = e;
        }
    }
    buf[n] = '\0';
    *outLen = n;
    return buf;
}

static void stringBody(Token* t, const char** body, int* len, bool* raw, bool* fstr) {
    const char* s = t->start;
    int l = t->length;
    *raw = false;
    *fstr = false;
    while (*s != '"' && *s != '\'') {
        if (*s == 'r' || *s == 'R') *raw = true;
        if (*s == 'f' || *s == 'F') *fstr = true;
        s++;
        l--;
    }
    int q = (l >= 6 && s[0] == s[1] && s[1] == s[2]) ? 3 : 1;
    *body = s + q;
    *len = l - 2 * q;
}

static void number(void) {
    Token* t = PREV;
    char buf[128];
    int n = 0;
    for (int i = 0; i < t->length && n < 127; i++)
        if (t->start[i] != '_') buf[n++] = t->start[i];
    buf[n] = '\0';
    if (t->type == T_FLOAT) {
        emitConstant(FLOAT_VAL(strtod(buf, NULL)));
        return;
    }
    int base = 10;
    const char* digits = buf;
    if (n > 2 && buf[0] == '0') {
        char b = buf[1] | 32;
        if (b == 'x') base = 16;
        else if (b == 'b') base = 2;
        else if (b == 'o') base = 8;
        if (base != 10) digits = buf + 2;
    }
    char* end;
    errno = 0;
    unsigned long long v = strtoull(digits, &end, base);
    if (*end != '\0') error("invalid number literal");
    if (v > (unsigned long long)INT64_MAX) emitConstant(FLOAT_VAL((double)v));
    else emitConstant(INT_VAL((int64_t)v));
}

static void compileFString(Token* t);

/* the decoded value of the plain (non-f) string literals tok(from) .. tok(to - 1), concatenated */
static ObjString* literalText(int from, int to) {
    char* acc = NULL;
    int accLen = 0;
    for (int i = from; i < to; i++) {
        const char* body; int len; bool raw, fs;
        stringBody(tok(i), &body, &len, &raw, &fs);
        int dlen;
        char* d = decodeEscapes(body, len, raw, &dlen);
        /* undo the f-string brace protection */
        int w = 0;
        for (int r = 0; r < dlen; r++) {
            if (d[r] == '\\' && r + 1 < dlen && d[r + 1] == '{') continue;
            d[w++] = d[r];
        }
        dlen = w;
        acc = (char*)realloc(acc, accLen + dlen + 1);
        memcpy(acc + accLen, d, dlen);
        accLen += dlen;
        free(d);
    }
    ObjString* s = copyString(acc ? acc : "", accLen);
    free(acc);
    return s;
}

/* a body starting at tok(pos) (after the ':') whose first statement is a plain string literal */
static ObjString* docstring(int pos) {
    if (tok(pos)->type != T_NEWLINE || tok(pos + 1)->type != T_INDENT) return NULL;
    int k = pos + 2;
    while (tok(k)->type == T_STRING) k++;
    if (k == pos + 2 || tok(k)->type != T_NEWLINE) return NULL;
    return literalText(pos + 2, k);
}

static void string(void) {
    /* concatenate adjacent literals; any f-string turns the whole thing into BUILD_STRING */
    int startPos = P.pos - 1;
    bool anyF = false;
    int k = startPos;
    while (tok(k)->type == T_STRING || tok(k)->type == T_FSTRING) {
        if (tok(k)->type == T_FSTRING) anyF = true;
        k++;
    }
    if (!anyF) {
        ObjString* s = literalText(startPos, k);
        P.pos = k;
        emitConstant(OBJ_VAL(s));
        return;
    }
    int parts = 0;
    for (int i = startPos; i < k; i++) {
        P.pos = i + 1;
        compileFString(tok(i));
        parts++;
    }
    P.pos = k;
    if (parts > 1) {
        emitByte(OP_BUILD_STRING);
        emitShort((uint16_t)parts);
    }
}

static void compileSubExpression(const char* src, int len, int line) {
    if (subCount + 1 > subCap) {
        subCap = subCap < 8 ? 8 : subCap * 2;
        subSources = (SubSource*)realloc(subSources, sizeof(SubSource) * subCap);
    }
    SubSource* ss = &subSources[subCount++];
    ss->src = (char*)malloc(len + 1);
    memcpy(ss->src, src, len);
    ss->src[len] = '\0';
    tokenize(ss->src, &ss->toks, line);

    Token* savedToks = P.toks;
    int savedCount = P.count, savedPos = P.pos;
    P.toks = ss->toks.tokens;
    P.count = ss->toks.count;
    P.pos = 0;
    if (CUR->type == T_ERROR) errorAtCurrent("");
    /* skip a leading INDENT that appears when the expression starts with spaces */
    while (check(T_INDENT)) advance();
    expression();
    while (check(T_NEWLINE) || check(T_DEDENT)) advance();
    if (!check(T_EOF)) errorAtCurrent("invalid expression in f-string");
    P.toks = savedToks;
    P.count = savedCount;
    P.pos = savedPos;
}

static void compileFString(Token* t) {
    const char* body; int len; bool raw, fs;
    stringBody(t, &body, &len, &raw, &fs);
    if (!fs) {
        int dlen;
        char* d = decodeEscapes(body, len, raw, &dlen);
        int w = 0;
        for (int r = 0; r < dlen; r++) {
            if (d[r] == '\\' && r + 1 < dlen && d[r + 1] == '{') continue;
            d[w++] = d[r];
        }
        emitConstant(OBJ_VAL(copyString(d, w)));
        free(d);
        return;
    }
    int pieces = 0;
    char* lit = (char*)malloc(len + 1);
    int litLen = 0;
    int i = 0;
    while (i < len) {
        char c = body[i];
        if (c == '{' && i + 1 < len && body[i + 1] == '{') { lit[litLen++] = '{'; i += 2; continue; }
        if (c == '}' && i + 1 < len && body[i + 1] == '}') { lit[litLen++] = '}'; i += 2; continue; }
        if (c == '\\' && i + 1 < len && body[i + 1] == '{' && !raw) { lit[litLen++] = '{'; i += 2; continue; }
        if (c == '{') {
            int depth = 0, j = i + 1, specAt = -1;
            char quote = 0;
            while (j < len) {
                char ch = body[j];
                if (quote) { if (ch == quote) quote = 0; }
                else if (ch == '\'' || ch == '"') quote = ch;
                else if (ch == '(' || ch == '[' || ch == '{') depth++;
                else if (ch == ')' || ch == ']' || ch == '}') {
                    if (ch == '}' && depth == 0) break;
                    depth--;
                } else if (ch == ':' && depth == 0 && specAt < 0) specAt = j;
                j++;
            }
            if (j >= len) error("unterminated '{' in f-string");
            if (litLen > 0) {
                int dlen;
                char* d = decodeEscapes(lit, litLen, raw, &dlen);
                emitConstant(OBJ_VAL(copyString(d, dlen)));
                free(d);
                pieces++;
                litLen = 0;
            }
            int exprEnd = specAt >= 0 ? specAt : j;
            bool reprFlag = false;
            if (exprEnd - (i + 1) >= 2 && body[exprEnd - 2] == '!' && body[exprEnd - 1] == 'r') {
                reprFlag = true;
                exprEnd -= 2;
            }
            if (exprEnd <= i + 1) error("empty expression in f-string");
            compileSubExpression(body + i + 1, exprEnd - (i + 1), t->line);
            emitByte(OP_FORMAT);
            if (reprFlag) emitShort(nameConstant("!r", 2));
            else if (specAt >= 0) emitShort(nameConstant(body + specAt + 1, j - specAt - 1));
            else emitShort(0xFFFF);
            pieces++;
            i = j + 1;
            continue;
        }
        lit[litLen++] = c;
        i++;
    }
    if (litLen > 0 || pieces == 0) {
        int dlen;
        char* d = decodeEscapes(lit, litLen, raw, &dlen);
        emitConstant(OBJ_VAL(copyString(d, dlen)));
        free(d);
        pieces++;
    }
    free(lit);
    if (pieces > 1) {
        emitByte(OP_BUILD_STRING);
        emitShort((uint16_t)pieces);
    }
}

static void literal(void) {
    switch (PREV->type) {
        case T_TRUE: emitByte(OP_TRUE); break;
        case T_FALSE: emitByte(OP_FALSE); break;
        case T_NIL: emitByte(OP_NIL); break;
        default: break;
    }
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

/* Class body namespace: names defined earlier in a class body are read from the class
   object (which stays in a fixed stack slot while the body runs), like Python. */
typedef struct {
    Compiler* owner;
    int slot;
    Token** members;
    int count;
} ClassCtx;
static ClassCtx classCtx = {NULL, 0, NULL, 0};

static bool loadClassMember(Token* name) {
    if (classCtx.owner != current) return false;
    for (int i = classCtx.count - 1; i >= 0; i--) {
        Token* m = classCtx.members[i];
        if (m->length == name->length && memcmp(m->start, name->start, (size_t)name->length) == 0) {
            emitBytes(OP_GET_LOCAL, (uint8_t)classCtx.slot);
            emitByte(OP_GET_ATTR);
            emitShort(tokenConstant(name));
            return true;
        }
    }
    return false;
}

static void lambda(void);

/* PREV is the name `fn` and CUR a '(': is this fn(params) => expr? (fn is otherwise a name) */
static bool fnLambdaAhead(void) {
    int depth = 0;
    for (int i = P.pos;; i++) {
        TokenType t = tok(i)->type;
        if (t == T_EOF || t == T_NEWLINE) return false;
        if (t == T_LPAREN) depth++;
        else if (t == T_RPAREN && --depth == 0) return tok(i + 1)->type == T_FATARROW;
    }
}

static void variable(void) {
    Token* name = PREV;
    if (tokEq(name, "fn") && check(T_LPAREN) && fnLambdaAhead()) {
        lambda();
        return;
    }
    if (tokEq(name, "super") && check(T_LPAREN) && checkAt(1, T_RPAREN) && checkAt(2, T_DOT)) {
        if (current->type != TYPE_METHOD && current->type != TYPE_INIT &&
            !(current->type == TYPE_LAMBDA && current->enclosing &&
              (current->enclosing->type == TYPE_METHOD || current->enclosing->type == TYPE_INIT)))
            error("'super()' can only be used inside a method");
        advance(); advance(); advance();
        consume(T_NAME, "expected method name after 'super().'");
        Token* m = PREV;
        emitLoadName("self", 4);
        emitByte(OP_GET_SUPER);
        emitShort(tokenConstant(m));
        return;
    }
    if (check(T_WALRUS)) {
        /* (name := value) stores and yields the value */
        advance();
        expression();
        emitByte(OP_DUP);
        emitStoreName(name->start, name->length);
        return;
    }
    if (loadClassMember(name)) return;
    emitLoadName(name->start, name->length);
}

static void unary(void) {
    TokenType op = PREV->type;
    parsePrecedence(op == T_NOT ? PREC_NOT : PREC_UNARY);
    switch (op) {
        case T_MINUS: emitByte(OP_NEG); break;
        case T_PLUS: break;
        case T_TILDE: emitByte(OP_BNOT); break;
        case T_NOT: emitByte(OP_NOT); break;
        default: break;
    }
}

static bool isComparison(TokenType t) {
    return t == T_EQEQ || t == T_NE || t == T_LT || t == T_LE || t == T_GT || t == T_GE ||
           t == T_IN || t == T_IS || (t == T_NOT);
}

static void emitCompareOp(TokenType op, bool negate) {
    switch (op) {
        case T_EQEQ: emitByte(OP_EQ); break;
        case T_NE: emitByte(OP_NE); break;
        case T_LT: emitByte(OP_LT); break;
        case T_LE: emitByte(OP_LE); break;
        case T_GT: emitByte(OP_GT); break;
        case T_GE: emitByte(OP_GE); break;
        case T_IN: emitByte(OP_IN); break;
        case T_IS: emitByte(OP_IS); break;
        default: break;
    }
    if (negate) emitByte(OP_NOT);
}

/* reads the comparison operator whose first token is PREV; returns op and negate flag */
static TokenType readCompareOp(bool* negate) {
    TokenType op = PREV->type;
    *negate = false;
    if (op == T_NOT) {
        consume(T_IN, "expected 'in' after 'not'");
        op = T_IN;
        *negate = true;
    } else if (op == T_IS && match(T_NOT)) {
        *negate = true;
    }
    return op;
}

static void comparison(void) {
    bool negate;
    TokenType op = readCompareOp(&negate);
    parsePrecedence(PREC_COMPARISON + 1);
    if (!isComparison(CUR->type) || (check(T_NOT) && !checkAt(1, T_IN))) {
        emitCompareOp(op, negate);
        return;
    }
    /* chained comparison: a < b < c  ==>  a < b and b < c (b evaluated once) */
    int failBase = current->ends.count;
    for (;;) {
        /* stack: [a b] */
        emitByte(OP_DUP);   /* a b b */
        emitByte(OP_ROT3);  /* b b a */
        emitByte(OP_SWAP);  /* b a b */
        emitCompareOp(op, negate); /* b r */
        jumpAdd(&current->ends, emitJump(OP_JUMP_IF_FALSE));
        emitByte(OP_POP);   /* b */
        advance();
        op = readCompareOp(&negate);
        parsePrecedence(PREC_COMPARISON + 1);  /* b c */
        if (!isComparison(CUR->type) || (check(T_NOT) && !checkAt(1, T_IN))) break;
    }
    emitCompareOp(op, negate);
    int end = emitJump(OP_JUMP);
    jumpsPatchFrom(&current->ends, failBase);
    emitByte(OP_SWAP);
    emitByte(OP_POP);
    patchJump(end);
}

static void binary(void) {
    TokenType op = PREV->type;
    ParseRule* rule = getRule(op);
    if (op == T_STARSTAR) parsePrecedence(PREC_UNARY);
    else parsePrecedence((Precedence)(rule->precedence + 1));
    switch (op) {
        case T_PLUS: emitByte(OP_ADD); break;
        case T_MINUS: emitByte(OP_SUB); break;
        case T_STAR: emitByte(OP_MUL); break;
        case T_SLASH: emitByte(OP_DIV); break;
        case T_SLASHSLASH: emitByte(OP_FLOORDIV); break;
        case T_PERCENT: emitByte(OP_MOD); break;
        case T_STARSTAR: emitByte(OP_POW); break;
        case T_AMP: emitByte(OP_BAND); break;
        case T_PIPE: emitByte(OP_BOR); break;
        case T_CARET: emitByte(OP_BXOR); break;
        case T_LSHIFT: emitByte(OP_SHL); break;
        case T_RSHIFT: emitByte(OP_SHR); break;
        default: break;
    }
}

/* a @ b: matrix multiplication, a.__matmul__(b) */
static void matmul(void) {
    uint16_t nc = nameConstant("__matmul__", 10);
    parsePrecedence((Precedence)(PREC_FACTOR + 1));
    emitByte(OP_INVOKE);
    emitShort(nc);
    emitByte(1);
}

static void and_(void) {
    int end = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP);
    parsePrecedence(PREC_AND + 1);
    patchJump(end);
}

static void or_(void) {
    int end = emitJump(OP_JUMP_IF_TRUE);
    emitByte(OP_POP);
    parsePrecedence(PREC_OR + 1);
    patchJump(end);
}

static void ternary(void) {
    /* left operand already compiled: discard it, compile condition first */
    int leftStart = P.leftStart;
    chunk()->count = P.leftCode;
    parsePrecedence(PREC_OR);
    int elseJump = emitJump(OP_POP_JUMP_IF_FALSE);
    int afterCond = P.pos;
    P.pos = leftStart;
    parsePrecedence(PREC_OR);
    P.pos = afterCond;
    int endJump = emitJump(OP_JUMP);
    patchJump(elseJump);
    consume(T_ELSE, "expected 'else' in conditional expression");
    parsePrecedence(PREC_TERNARY);
    patchJump(endJump);
}

static bool hasKwArgs(void) {
    /* CUR is first token after '(' */
    int depth = 0;
    for (int i = P.pos; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0 && t == T_NAME && tok(i + 1)->type == T_EQ) {
            return true;
        } else if (t == T_EOF) return false;
    }
    return false;
}

/* parses arguments up to ')'; returns positional+kw count; sets *kwList const index or -1 */
static int argumentList(int* kwConst) {
    int argc = 0;
    ObjList* kwNames = NULL;
    *kwConst = -1;
    if (!check(T_RPAREN)) {
        do {
            if (check(T_RPAREN)) break;
            if (check(T_NAME) && checkAt(1, T_EQ)) {
                Token* name = CUR;
                advance();
                advance();
                if (kwNames == NULL) {
                    kwNames = newList();
                    vm_pushRoot(OBJ_VAL(kwNames));
                }
                listAppend(kwNames, OBJ_VAL(copyString(name->start, name->length)));
                expression();
            } else {
                if (kwNames != NULL) error("positional argument follows keyword argument");
                int startPos = P.pos;
                int codeStart = chunk()->count;
                expression();
                if (check(T_FOR)) {
                    /* f(x for x in xs): the generator is the only argument */
                    if (argc != 0) errorAtCurrent("a generator expression argument needs parentheses here");
                    generatorExpression(startPos, codeStart);
                    if (!check(T_RPAREN)) errorAtCurrent("a generator expression argument needs parentheses here");
                }
            }
            if (argc == MAX_ARGS) error("too many arguments");
            argc++;
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after arguments");
    if (kwNames != NULL) {
        *kwConst = makeConstant(OBJ_VAL(kwNames));
        vm_popRoot();
    }
    return argc;
}

/* is there a starred argument, f(*xs), before the closing ')'? CUR is first token after '(' */
static bool hasStarArgs(void) {
    int depth = 0;
    for (int i = P.pos; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0 && (t == T_STAR || t == T_STARSTAR) && (i == P.pos || tok(i - 1)->type == T_COMMA)) {
            return true;
        } else if (t == T_EOF) return false;
    }
    return false;
}

/* f(a, *xs, b, k=1, **kw): positional arguments are collected into a list and keyword arguments
   into a dict, then spread into the call */
static void spreadCall(void) {
    emitByte(OP_BUILD_LIST);
    emitShort(0);
    bool kw = false;
    if (!check(T_RPAREN)) {
        do {
            if (check(T_RPAREN)) break;
            bool keyword = check(T_NAME) && checkAt(1, T_EQ);
            if (keyword || check(T_STARSTAR)) {
                if (!kw) {
                    emitByte(OP_BUILD_DICT);
                    emitShort(0);
                    kw = true;
                }
                if (match(T_STARSTAR)) {
                    expression();
                } else {
                    Token* name = CUR;
                    advance();
                    advance();
                    emitConstant(OBJ_VAL(copyString(name->start, name->length)));
                    expression();
                    emitByte(OP_BUILD_DICT);
                    emitShort(1);
                }
                emitBytes(OP_DICT_UPDATE, 1);   /* also catches a name given twice */
            } else {
                if (kw) errorAtCurrent("positional argument follows keyword argument");
                if (match(T_STAR)) {
                    expression();
                    emitByte(OP_LIST_EXTEND);
                } else {
                    expression();
                    emitBytes(OP_LIST_APPEND, 0);
                }
            }
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after arguments");
    emitByte(kw ? OP_CALL_EX : OP_CALL_SPREAD);
}

/* is there a *item (or **item when dict) directly inside the brackets that start at CUR? */
static bool hasStarItem(TokenType star) {
    int depth = 0;
    for (int i = P.pos; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_EOF) return false;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0 && t == star && (i == P.pos || tok(i - 1)->type == T_COMMA)) {
            return true;
        } else if (depth == 0 && t == T_LAMBDA) {
            i = skipLambdaParams(i);
        }
    }
    return false;
}

/* [a, *b, c] (also used for tuples): items go into a new list one by one; CUR is the first item */
static void starredItems(TokenType closer) {
    emitByte(OP_BUILD_LIST);
    emitShort(0);
    while (!check(closer)) {
        if (match(T_STAR)) {
            expression();
            emitByte(OP_LIST_EXTEND);
        } else {
            expression();
            emitBytes(OP_LIST_APPEND, 0);
        }
        if (!match(T_COMMA)) break;
    }
}

static void call(void) {
    if (hasStarArgs()) {
        spreadCall();
        return;
    }
    int kw;
    int argc = argumentList(&kw);
    if (kw >= 0) {
        emitBytes(OP_CALL_KW, (uint8_t)argc);
        emitShort((uint16_t)kw);
    } else {
        emitBytes(OP_CALL, (uint8_t)argc);
    }
}

static void dot(void) {
    if (!check(T_NAME) && !(CUR->type >= T_AND && CUR->type <= T_YIELD)) errorAtCurrent("expected attribute name after '.'");
    advance();
    Token* name = PREV;
    uint16_t nc = tokenConstant(name);
    if (check(T_LPAREN)) {
        advance();
        if (!hasKwArgs() && !hasStarArgs()) {
            int kw;
            int argc = argumentList(&kw);
            emitByte(OP_INVOKE);
            emitShort(nc);
            emitByte((uint8_t)argc);
            return;
        }
        emitByte(OP_GET_ATTR);
        emitShort(nc);
        call();
        return;
    }
    emitByte(OP_GET_ATTR);
    emitShort(nc);
}

/* the index inside [...]: x[a, b] indexes with the tuple (a, b) */
static void indexExpr(void) {
    expression();
    if (!check(T_COMMA)) return;
    int count = 1;
    while (match(T_COMMA)) {
        if (check(T_RBRACKET)) break;
        expression();
        count++;
    }
    emitByte(OP_BUILD_TUPLE);
    emitShort((uint16_t)count);
}

/* scans the subscript from CUR: is there a top-level ',' before its ']'? */
static bool subscriptHasComma(void) {
    int depth = 0;
    for (int i = P.pos;; i++) {
        TokenType t = tok(i)->type;
        if (t == T_EOF) return false;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0 && t == T_COMMA) {
            return true;
        }
    }
}

/* CUR starts one item of a subscript tuple: is it a slice (a top-level ':' before ',' or ']')? */
static bool subscriptItemIsSlice(void) {
    int depth = 0;
    for (int i = P.pos;; i++) {
        TokenType t = tok(i)->type;
        if (t == T_EOF || (depth == 0 && (t == T_COMMA || t == T_LAMBDA))) return false;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0 && t == T_COLON) {
            return true;
        }
    }
}

/* start:stop:step inside a subscript tuple, as a slice object */
static void sliceObject(void) {
    emitLoadName("__copper_slice__", 16);
    if (check(T_COLON)) emitByte(OP_NIL);
    else expression();
    consume(T_COLON, "expected ':'");
    if (check(T_COMMA) || check(T_RBRACKET) || check(T_COLON)) emitByte(OP_NIL);
    else expression();
    if (match(T_COLON)) {
        if (check(T_COMMA) || check(T_RBRACKET)) emitByte(OP_NIL);
        else expression();
    } else {
        emitByte(OP_NIL);
    }
    emitBytes(OP_CALL, 3);
}

/* what is inside [...] (CUR is the token after '['): an index, or start, stop and step of a slice
   (nil for missing parts). Returns true for a slice. The ']' is consumed. x[a, 1:2] indexes
   with the tuple (a, slice(1, 2, nil)). */
static bool indexOrSlice(void) {
    if (subscriptHasComma()) {
        int count = 0;
        while (!check(T_RBRACKET) && !check(T_EOF)) {
            if (subscriptItemIsSlice()) sliceObject();
            else expression();
            count++;
            if (!match(T_COMMA)) break;
        }
        emitByte(OP_BUILD_TUPLE);
        emitShort((uint16_t)count);
        consume(T_RBRACKET, "expected ']'");
        return false;
    }
    bool isSlice = false;
    if (check(T_COLON)) emitByte(OP_NIL);
    else indexExpr();
    if (match(T_COLON)) {
        isSlice = true;
        if (check(T_RBRACKET) || check(T_COLON)) emitByte(OP_NIL);
        else expression();
        if (match(T_COLON)) {
            if (check(T_RBRACKET)) emitByte(OP_NIL);
            else expression();
        } else {
            emitByte(OP_NIL);
        }
    }
    consume(T_RBRACKET, "expected ']'");
    return isSlice;
}

static void subscript(void) {
    emitByte(indexOrSlice() ? OP_SLICE : OP_GET_INDEX);
}

typedef enum { COMP_LIST, COMP_DICT, COMP_SET, COMP_GEN } CompKind;

/* comprehension: elt region [eltStart, eltEnd) ; CUR is 'for' */
static void compClauses(int eltStart, CompKind kind, int depth) {
    if (match(T_FOR)) {
        int targetStart = P.pos;
        int d = 0;
        while (!(d == 0 && check(T_IN))) {
            if (check(T_EOF)) errorAtCurrent("expected 'in' in comprehension");
            TokenType t = CUR->type;
            if (t == T_LPAREN || t == T_LBRACKET) d++;
            if (t == T_RPAREN || t == T_RBRACKET) d--;
            advance();
        }
        int targetEnd = P.pos;
        advance(); /* in */
        parsePrecedence(PREC_OR);
        emitByte(OP_GET_ITER);
        current->temps++;
        int loopStart = chunk()->count;
        int exitJump = emitJump(OP_FOR_ITER);
        int after = P.pos;
        compileStoreTarget(targetStart, targetEnd);
        P.pos = after;
        compClauses(eltStart, kind, depth + 1);
        emitLoop(loopStart);
        patchJump(exitJump);
        current->temps--;
        return;
    }
    if (match(T_IF)) {
        parsePrecedence(PREC_OR);
        int skip = emitJump(OP_POP_JUMP_IF_FALSE);
        compClauses(eltStart, kind, depth);
        patchJump(skip);
        return;
    }
    int after = P.pos;
    P.pos = eltStart;
    expression();
    switch (kind) {
        case COMP_DICT:
            consume(T_COLON, "expected ':'");
            expression();
            emitBytes(OP_DICT_SET, (uint8_t)depth);
            break;
        case COMP_SET: emitBytes(OP_SET_ADD, (uint8_t)depth); break;
        case COMP_GEN: emitByte(OP_YIELD); emitByte(OP_POP); break;
        default: emitBytes(OP_LIST_APPEND, (uint8_t)depth); break;
    }
    P.pos = after;
}

static void comprehension(int eltStart, int codeStart, CompKind kind, TokenType closer) {
    chunk()->count = codeStart;
    emitByte(kind == COMP_DICT ? OP_BUILD_DICT : kind == COMP_SET ? OP_BUILD_SET : OP_BUILD_LIST);
    emitShort(0);
    current->temps++;
    compClauses(eltStart, kind, 0);
    current->temps--;
    if (!check(closer)) errorAtCurrent("unexpected token in comprehension");
    advance();
}

/* adds the targets of every 'for' clause in [start, end) as locals of the current function */
static void addComprehensionTargets(int start, int end) {
    int depth = 0;
    for (int i = start; i < end; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (t == T_FOR && depth == 0) {
            for (i++; i < end && !(tok(i)->type == T_IN && depth == 0); i++) {
                Token* n = tok(i);
                TokenType tt = n->type;
                if (tt == T_LPAREN || tt == T_LBRACKET) depth++;
                else if (tt == T_RPAREN || tt == T_RBRACKET) depth--;
                else if (tt == T_NAME && tok(i - 1)->type != T_DOT && resolveLocal(current, n->start, n->length) < 0) {
                    addLocal(n->start, n->length);
                    emitByte(OP_NIL);
                }
            }
        }
    }
}

/* (elt for x in xs if c ...): a generator function that gets the iterator of the first iterable
   (evaluated here, in the enclosing scope) as its argument. CUR is the first 'for'; the closer
   is left for the caller. */
static void generatorExpression(int eltStart, int codeStart) {
    chunk()->count = codeStart;   /* the element was compiled once to find the 'for': drop it */
    int forPos = P.pos;
    int depth = 0, closerPos = P.pos;
    for (;; closerPos++) {
        TokenType t = tok(closerPos)->type;
        if (t == T_EOF) break;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (depth == 0) break;
            depth--;
        }
    }
    /* first clause: for <target> in <iterable> */
    int targetStart = forPos + 1, targetEnd = targetStart;
    depth = 0;
    while (targetEnd < closerPos && !(tok(targetEnd)->type == T_IN && depth == 0)) {
        TokenType t = tok(targetEnd)->type;
        if (t == T_LPAREN || t == T_LBRACKET) depth++;
        if (t == T_RPAREN || t == T_RBRACKET) depth--;
        targetEnd++;
    }
    if (targetEnd >= closerPos) errorAt(tok(forPos), "expected 'in' in generator expression");
    int iterStart = targetEnd + 1, iterEnd = iterStart;
    depth = 0;
    while (iterEnd < closerPos) {
        TokenType t = tok(iterEnd)->type;
        if (depth == 0 && (t == T_FOR || t == T_IF)) break;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        iterEnd++;
    }

    Compiler* c = newCompiler();
    initCompiler(c, TYPE_LAMBDA, "<genexpr>", 9);
    vm_pushRoot(OBJ_VAL(c->function));
    c->function->isGenerator = true;
    c->function->arity = 1;
    addLocal("", 0);   /* slot 1: the iterator, never found by name */
    ObjString* paramName = cstr(".0");
    vm_pushRoot(OBJ_VAL(paramName));
    ObjString** names = ALLOCATE(ObjString*, 1);   /* may collect: paramNames is still NULL */
    names[0] = paramName;
    c->function->paramNames = names;
    vm_popRoot();
    addComprehensionTargets(forPos, closerPos);
    emitBytes(OP_GET_LOCAL, 1);
    current->temps++;
    int loopStart = chunk()->count;
    int exitJump = emitJump(OP_FOR_ITER);
    compileStoreTarget(targetStart, targetEnd);
    P.pos = iterEnd;
    compClauses(eltStart, COMP_GEN, 0);
    emitLoop(loopStart);
    patchJump(exitJump);
    current->temps--;
    ObjFunction* f = endCompiler();
    ParamInfo info;
    info.numDefaults = 0;
    emitClosure(f, c, &info);
    freeCompiler(c);
    vm_popRoot();

    P.pos = iterStart;
    parsePrecedence(PREC_OR);
    if (P.pos != iterEnd) errorAtCurrent("unexpected token in generator expression");
    emitByte(OP_GET_ITER);
    emitBytes(OP_CALL, 1);
    P.pos = closerPos;
}

static void list(void) {
    int codeStart = chunk()->count;
    if (match(T_RBRACKET)) {
        emitByte(OP_BUILD_LIST);
        emitShort(0);
        return;
    }
    if (hasStarItem(T_STAR)) {
        starredItems(T_RBRACKET);
        consume(T_RBRACKET, "expected ']' after list items");
        return;
    }
    int eltStart = P.pos;
    expression();
    if (check(T_FOR)) {
        comprehension(eltStart, codeStart, COMP_LIST, T_RBRACKET);
        return;
    }
    int count = 1;
    while (match(T_COMMA)) {
        if (check(T_RBRACKET)) break;
        expression();
        count++;
    }
    consume(T_RBRACKET, "expected ']' after list items");
    emitByte(OP_BUILD_LIST);
    emitShort((uint16_t)count);
}

static void dict(void) {
    int codeStart = chunk()->count;
    if (match(T_RBRACE)) {
        emitByte(OP_BUILD_DICT);
        emitShort(0);
        return;
    }
    if (hasStarItem(T_STARSTAR)) {
        /* {**a, 'k': v, **b}: later keys win */
        emitByte(OP_BUILD_DICT);
        emitShort(0);
        while (!check(T_RBRACE)) {
            if (match(T_STARSTAR)) {
                expression();
                emitBytes(OP_DICT_UPDATE, 0);
            } else {
                expression();
                consume(T_COLON, "expected ':' after dict key");
                expression();
                emitBytes(OP_DICT_SET, 0);
            }
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACE, "expected '}' after dict items");
        return;
    }
    int eltStart = P.pos;
    expression();
    if (!check(T_COLON)) {
        /* set literal or set comprehension */
        if (check(T_FOR)) {
            comprehension(eltStart, codeStart, COMP_SET, T_RBRACE);
            return;
        }
        int count = 1;
        while (match(T_COMMA)) {
            if (check(T_RBRACE)) break;
            expression();
            count++;
        }
        consume(T_RBRACE, "expected '}' after set items");
        emitByte(OP_BUILD_SET);
        emitShort((uint16_t)count);
        return;
    }
    advance();
    expression();
    if (check(T_FOR)) {
        comprehension(eltStart, codeStart, COMP_DICT, T_RBRACE);
        return;
    }
    int count = 1;
    while (match(T_COMMA)) {
        if (check(T_RBRACE)) break;
        expression();
        consume(T_COLON, "expected ':' after dict key");
        expression();
        count++;
    }
    consume(T_RBRACE, "expected '}' after dict items");
    emitByte(OP_BUILD_DICT);
    emitShort((uint16_t)count);
}

static void grouping(void) {
    int codeStart = chunk()->count;
    if (match(T_RPAREN)) {
        emitByte(OP_BUILD_TUPLE);
        emitShort(0);
        return;
    }
    if (hasStarItem(T_STAR)) {
        starredItems(T_RPAREN);
        consume(T_RPAREN, "expected ')'");
        emitByte(OP_LIST_TO_TUPLE);
        return;
    }
    int eltStart = P.pos;
    expression();
    if (check(T_FOR)) {
        generatorExpression(eltStart, codeStart);
        consume(T_RPAREN, "expected ')' after generator expression");
        return;
    }
    if (match(T_RPAREN)) return;
    int count = 1;
    while (match(T_COMMA)) {
        if (check(T_RPAREN)) break;
        expression();
        count++;
    }
    consume(T_RPAREN, "expected ')'");
    emitByte(OP_BUILD_TUPLE);
    emitShort((uint16_t)count);
}

/* skip an expression's tokens (default parameter values, annotations: these also end at '=') */
static void skipExpressionEx(bool stopAtEq) {
    int depth = 0;
    for (;;) {
        TokenType t = CUR->type;
        if (t == T_EOF) return;
        if (depth == 0 && (t == T_COMMA || t == T_RPAREN || t == T_COLON || t == T_NEWLINE || t == T_FATARROW ||
                           (stopAtEq && t == T_EQ)))
            return;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        advance();
    }
}

static void skipExpression(void) { skipExpressionEx(false); }

/* the source text of tokens [from, to), or NULL when the range is empty */
static ObjString* tokenRangeText(int from, int to) {
    if (to <= from) return NULL;
    const char* s = tok(from)->start;
    const char* e = tok(to - 1)->start + tok(to - 1)->length;
    return copyString(s, (int)(e - s));
}

/* skip an annotation and keep its source text in the function's annotations (as with
   `from __future__ import annotations` in Python: the text, not the evaluated value) */
static void annotation(ObjFunction* f, ObjString* key, bool stopAtEq) {
    vm_pushRoot(OBJ_VAL(key));
    int from = P.pos;
    skipExpressionEx(stopAtEq);
    ObjString* text = tokenRangeText(from, P.pos);
    if (text != NULL) {
        vm_pushRoot(OBJ_VAL(text));
        if (f->annotations == NULL) f->annotations = newDict();
        tableSet(&f->annotations->table, OBJ_VAL(key), OBJ_VAL(text));
        vm_popRoot();
    }
    vm_popRoot();
}

/* (a, b=1, *args, c, d=2, **kwargs); a bare * starts keyword-only parameters and / is ignored.
   Locals and paramNames follow the slot order: positional, *args, keyword-only, **kwargs. */
static void parameters(ParamInfo* info, TokenType closer, bool isMethod) {
    ObjFunction* f = current->function;
    ObjString* names[MAX_PARAMS];
    int count = 0;
    int posDefaults = 0;
    bool sawSelf = !isMethod;
    bool kwOnly = false;
    info->numDefaults = 0;
    if (!check(closer)) {
        do {
            if (check(closer)) break;
            if (f->hasKwargs) errorAtCurrent("no parameters can follow **kwargs");
            if (match(T_SLASH)) continue;   /* positional-only marker */
            bool star = false, starstar = false;
            if (match(T_STARSTAR)) starstar = true;
            else if (match(T_STAR)) star = true;
            if (star) {
                if (kwOnly) error("only one '*' parameter allowed");
                kwOnly = true;
                if (!check(T_NAME)) continue;   /* bare '*' */
            }
            consume(T_NAME, starstar ? "expected parameter name after '**'" : "expected parameter name");
            Token* name = PREV;
            if (!sawSelf && !star && !starstar) {
                /* first parameter of a method is the receiver (slot 0) */
                current->locals[0].name = name->start;
                current->locals[0].length = name->length;
                sawSelf = true;
                if (match(T_EQ)) error("'self' parameter cannot have a default");
                continue;
            }
            if (resolveLocal(current, name->start, name->length) != -1) error("duplicate parameter name");
            if (count == MAX_PARAMS) error("too many parameters");
            addLocal(name->start, name->length);
            names[count++] = copyString(name->start, name->length);
            vm_pushRoot(OBJ_VAL(names[count - 1]));
            if (closer != T_COLON && match(T_COLON)) annotation(f, names[count - 1], true);   /* lambdas have none */
            if (star || starstar) {
                if (star) f->hasRest = true;
                else f->hasKwargs = true;
                if (check(T_EQ)) errorAtCurrent("a '*' or '**' parameter cannot have a default");
                continue;
            }
            int kwIndex = -1;
            if (kwOnly) {
                if (f->kwOnlyCount == MAX_KWONLY) error("too many keyword-only parameters");
                kwIndex = f->kwOnlyCount++;
            } else {
                if (f->arity == MAX_ARGS) error("too many parameters");
                f->arity++;
            }
            if (match(T_EQ)) {
                info->defaultPos[info->numDefaults++] = P.pos;
                if (kwOnly) f->kwDefaults |= (uint64_t)1 << kwIndex;
                else posDefaults++;
                skipExpression();
            } else if (!kwOnly && posDefaults > 0) {
                error("non-default parameter follows default parameter");
            }
        } while (match(T_COMMA));
    }
    if (isMethod && !sawSelf) error("methods need a 'self' parameter");
    f->numDefaults = posDefaults;
    f->simpleParams = !f->hasRest && !f->hasKwargs && f->kwOnlyCount == 0;
    f->paramNames = ALLOCATE(ObjString*, count > 0 ? count : 1);
    for (int i = 0; i < count; i++) f->paramNames[i] = names[i];
    for (int i = 0; i < count; i++) vm_popRoot();
}

static void emitClosure(ObjFunction* f, Compiler* fc, ParamInfo* info) {
    /* defaults are evaluated in the enclosing scope, at definition time */
    int saved = P.pos;
    for (int i = 0; i < info->numDefaults; i++) {
        P.pos = info->defaultPos[i];
        expression();
    }
    P.pos = saved;
    emitByte(OP_CLOSURE);
    emitShort(makeConstant(OBJ_VAL(f)));
    emitByte((uint8_t)info->numDefaults);
    for (int i = 0; i < f->upvalueCount; i++) {
        emitByte(fc->upvalues[i].isLocal ? 1 : 0);
        emitByte(fc->upvalues[i].index);
    }
}

static void lambda(void) {
    Compiler* c = newCompiler();
    initCompiler(c, TYPE_LAMBDA, "<lambda>", 8);
    vm_pushRoot(OBJ_VAL(c->function));
    ParamInfo info;
    consume(T_LPAREN, "expected '(' after 'fn'");
    parameters(&info, T_RPAREN, false);
    consume(T_RPAREN, "expected ')' after parameters");
    consume(T_FATARROW, "expected '=>' after lambda parameters");
    expression();
    emitByte(OP_RETURN);
    ObjFunction* f = current->function;
    current = current->enclosing;
    emitClosure(f, c, &info);
    freeCompiler(c);
    vm_popRoot();
}

/* Python-style: lambda x, y=1: expr */
static void pyLambda(void) {
    Compiler* c = newCompiler();
    initCompiler(c, TYPE_LAMBDA, "<lambda>", 8);
    vm_pushRoot(OBJ_VAL(c->function));
    ParamInfo info;
    parameters(&info, T_COLON, false);
    consume(T_COLON, "expected ':' after lambda parameters");
    expression();
    emitByte(OP_RETURN);
    ObjFunction* f = current->function;
    current = current->enclosing;
    emitClosure(f, c, &info);
    freeCompiler(c);
    vm_popRoot();
}

/* yield [value], yield a, b (a tuple where a statement or assignment could start), yield from it */
static void yieldExpr(void) {
    int at = P.pos - 1;
    if (current->type == TYPE_SCRIPT) error("'yield' outside function");
    current->function->isGenerator = true;
    if (match(T_FROM)) {
        expression();
        emitByte(OP_GET_YIELD_FROM_ITER);
        emitByte(OP_NIL);
        emitByte(OP_YIELD_FROM);
        return;
    }
    TokenType t = CUR->type;
    if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE || t == T_COMMA || t == T_COLON || t == T_EQ ||
        atStmtEnd()) {
        emitByte(OP_NIL);
        emitByte(OP_YIELD);
        return;
    }
    expression();
    TokenType before = at > 0 ? tok(at - 1)->type : T_NEWLINE;
    bool listContext = before == T_EQ || before == T_NEWLINE || before == T_INDENT || before == T_DEDENT ||
                       before == T_SEMICOLON || before == T_COLON || before == T_LPAREN || isAugOp(before);
    if (listContext && check(T_COMMA)) {
        int count = 1;
        while (match(T_COMMA)) {
            if (atStmtEnd() || check(T_RPAREN)) break;
            expression();
            count++;
        }
        emitByte(OP_BUILD_TUPLE);
        emitShort((uint16_t)count);
    }
    emitByte(OP_YIELD);
}

static ParseRule rules[T_EOF + 1];
static bool rulesReady = false;

static void initRules(void) {
    for (int i = 0; i <= T_EOF; i++) rules[i] = (ParseRule){NULL, NULL, PREC_NONE};
    rules[T_LPAREN] = (ParseRule){grouping, call, PREC_CALL};
    rules[T_LBRACKET] = (ParseRule){list, subscript, PREC_CALL};
    rules[T_LBRACE] = (ParseRule){dict, NULL, PREC_NONE};
    rules[T_DOT] = (ParseRule){NULL, dot, PREC_CALL};
    rules[T_MINUS] = (ParseRule){unary, binary, PREC_TERM};
    rules[T_PLUS] = (ParseRule){unary, binary, PREC_TERM};
    rules[T_TILDE] = (ParseRule){unary, NULL, PREC_NONE};
    rules[T_STAR] = (ParseRule){NULL, binary, PREC_FACTOR};
    rules[T_AT] = (ParseRule){NULL, matmul, PREC_FACTOR};
    rules[T_SLASH] = (ParseRule){NULL, binary, PREC_FACTOR};
    rules[T_SLASHSLASH] = (ParseRule){NULL, binary, PREC_FACTOR};
    rules[T_PERCENT] = (ParseRule){NULL, binary, PREC_FACTOR};
    rules[T_STARSTAR] = (ParseRule){NULL, binary, PREC_POWER};
    rules[T_AMP] = (ParseRule){NULL, binary, PREC_BAND};
    rules[T_PIPE] = (ParseRule){NULL, binary, PREC_BOR};
    rules[T_CARET] = (ParseRule){NULL, binary, PREC_BXOR};
    rules[T_LSHIFT] = (ParseRule){NULL, binary, PREC_SHIFT};
    rules[T_RSHIFT] = (ParseRule){NULL, binary, PREC_SHIFT};
    rules[T_EQEQ] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_NE] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_LT] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_LE] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_GT] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_GE] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_IN] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_IS] = (ParseRule){NULL, comparison, PREC_COMPARISON};
    rules[T_NOT] = (ParseRule){unary, comparison, PREC_COMPARISON};
    rules[T_AND] = (ParseRule){NULL, and_, PREC_AND};
    rules[T_OR] = (ParseRule){NULL, or_, PREC_OR};
    rules[T_IF] = (ParseRule){NULL, ternary, PREC_TERNARY};
    rules[T_NAME] = (ParseRule){variable, NULL, PREC_NONE};
    rules[T_INT] = (ParseRule){number, NULL, PREC_NONE};
    rules[T_FLOAT] = (ParseRule){number, NULL, PREC_NONE};
    rules[T_STRING] = (ParseRule){string, NULL, PREC_NONE};
    rules[T_FSTRING] = (ParseRule){string, NULL, PREC_NONE};
    rules[T_TRUE] = (ParseRule){literal, NULL, PREC_NONE};
    rules[T_FALSE] = (ParseRule){literal, NULL, PREC_NONE};
    rules[T_NIL] = (ParseRule){literal, NULL, PREC_NONE};
    rules[T_FN] = (ParseRule){lambda, NULL, PREC_NONE};
    rules[T_LAMBDA] = (ParseRule){pyLambda, NULL, PREC_NONE};
    rules[T_YIELD] = (ParseRule){yieldExpr, NULL, PREC_NONE};
    rulesReady = true;
}

static ParseRule* getRule(TokenType type) { return &rules[type]; }

static void parsePrecedence(Precedence prec) {
    int startPos = P.pos;
    int codeStart = chunk()->count;
    advance();
    ParseFn prefix = getRule(PREV->type)->prefix;
    if (prefix == NULL) {
        P.pos--;
        errorAtCurrent("expected an expression");
    }
    prefix();
    while (prec <= getRule(CUR->type)->precedence) {
        /* 'not' is only an infix operator as part of 'not in' */
        if (check(T_NOT) && !checkAt(1, T_IN)) break;
        advance();
        P.leftStart = startPos;
        P.leftCode = codeStart;
        getRule(PREV->type)->infix();
    }
}

static void expression(void) { parsePrecedence(PREC_TERNARY); }

/* is there a *item at the top level of the expression list starting at CUR? */
static bool exprListHasStar(void) {
    int depth = 0;
    for (int i = P.pos; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            if (--depth < 0) return false;
        } else if (depth == 0) {
            if (t == T_NEWLINE || t == T_SEMICOLON || t == T_EOF || t == T_DEDENT || t == T_EQ || t == T_COLON) return false;
            if (t == T_STAR && (i == P.pos || tok(i - 1)->type == T_COMMA)) return true;
            if (t == T_LAMBDA) return false;
        }
    }
    return false;
}

/* expression list: a, b, c -> tuple */
static void exprList(void) {
    if (exprListHasStar()) {
        /* x = *a, b */
        emitByte(OP_BUILD_LIST);
        emitShort(0);
        do {
            if (atStmtEnd() || check(T_EQ) || check(T_COLON)) break;
            if (match(T_STAR)) {
                expression();
                emitByte(OP_LIST_EXTEND);
            } else {
                expression();
                emitBytes(OP_LIST_APPEND, 0);
            }
        } while (match(T_COMMA));
        emitByte(OP_LIST_TO_TUPLE);
        return;
    }
    expression();
    if (!check(T_COMMA)) return;
    int count = 1;
    while (match(T_COMMA)) {
        if (atStmtEnd() || check(T_EQ) || check(T_COLON)) break;
        expression();
        count++;
    }
    emitByte(OP_BUILD_TUPLE);
    emitShort((uint16_t)count);
}

/* ------------------------------------------------------------------ */
/* Assignment targets                                                  */
/* ------------------------------------------------------------------ */

static int findTopLevel(int start, int end, TokenType type) {
    int depth = 0;
    for (int i = start; i < end; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (depth == 0 && t == type) return i;
    }
    return -1;
}

static int matchingClose(int open) {
    int depth = 0;
    for (int i = open; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) {
            depth--;
            if (depth == 0) return i;
        }
    }
    return -1;
}

/* value is on top of the stack; consumes it */
static void storeSingle(int start, int end) {
    if (end - start == 1 && tok(start)->type == T_NAME) {
        Token* t = tok(start);
        emitStoreName(t->start, t->length);
        return;
    }
    /* find the last top-level postfix operator */
    int depth = 0, last = -1;
    for (int i = start; i < end; i++) {
        TokenType t = tok(i)->type;
        if (depth == 0 && (t == T_DOT || t == T_LBRACKET) && i > start) last = i;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
    }
    if (last < 0) errorAt(tok(start), "cannot assign to this expression");
    /* compile the object part by temporarily ending the token stream at `last` */
    TokenType savedType = tok(last)->type;
    tok(last)->type = T_EOF;
    P.pos = start;
    parsePrecedence(PREC_CALL);
    if (P.pos != last) {
        tok(last)->type = savedType;
        errorAt(tok(start), "cannot assign to this expression");
    }
    tok(last)->type = savedType;
    if (savedType == T_DOT) {
        if (last + 2 != end || tok(last + 1)->type != T_NAME) errorAt(tok(last), "invalid assignment target");
        emitByte(OP_SWAP);
        emitByte(OP_SET_ATTR);
        emitShort(tokenConstant(tok(last + 1)));
    } else {
        int close = matchingClose(last);
        if (close + 1 != end) errorAt(tok(last), "invalid assignment target");
        P.pos = last + 1;
        if (indexOrSlice()) {
            emitByte(OP_SET_SLICE);   /* [value obj start stop step] */
        } else {
            emitByte(OP_ROT3);
            emitByte(OP_SET_INDEX);
        }
        if (P.pos != close + 1) errorAt(tok(last), "invalid assignment target");
    }
    P.pos = end;
}

static void compileStoreTarget(int start, int end) {
    if (start >= end) errorAt(tok(start), "missing assignment target");
    /* strip surrounding brackets if they wrap the whole target */
    TokenType first = tok(start)->type;
    if ((first == T_LPAREN || first == T_LBRACKET) && matchingClose(start) == end - 1) {
        if (findTopLevel(start + 1, end - 1, T_COMMA) >= 0 || first == T_LBRACKET) {
            start++;
            end--;
            goto tuple;
        }
    }
    if (findTopLevel(start, end, T_COMMA) < 0) {
        storeSingle(start, end);
        return;
    }
tuple: {
        int parts[MAX_ARGS + 1];
        int n = 0;
        parts[n++] = start;
        int depth = 0;
        for (int i = start; i < end; i++) {
            TokenType t = tok(i)->type;
            if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
            else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
            else if (depth == 0 && t == T_COMMA) {
                if (n >= MAX_ARGS) errorAt(tok(i), "too many assignment targets");
                parts[n++] = i + 1;
            }
        }
        parts[n] = end + 1;
        int count = n;
        if (parts[n - 1] >= end) count--; /* trailing comma */
        int star = -1;
        for (int i = 0; i < count; i++) {
            if (tok(parts[i])->type != T_STAR) continue;
            if (star >= 0) errorAt(tok(parts[i]), "multiple starred targets in assignment");
            star = i;
        }
        if (star >= 0) {
            /* a, *rest, z = seq */
            emitByte(OP_UNPACK_EX);
            emitByte((uint8_t)star);
            emitByte((uint8_t)(count - star - 1));
        } else {
            emitBytes(OP_UNPACK, (uint8_t)count);
        }
        for (int i = 0; i < count; i++) compileStoreTarget(parts[i] + (i == star ? 1 : 0), parts[i + 1] - 1);
        P.pos = end;
    }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static int simpleStmtEnd(int start) {
    int depth = 0;
    for (int i = start; i < P.count; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (t == T_EOF) return i;
        else if (depth <= 0 && (t == T_NEWLINE || t == T_SEMICOLON || t == T_DEDENT)) return i;
    }
    return P.count - 1;
}

static void expressionOrAssignment(void) {
    int start = P.pos;
    int end = simpleStmtEnd(start);
    int eqs[64];
    int ne = 0;
    int aug = -1;
    int annot = -1;
    int depth = 0;
    for (int i = start; i < end; i++) {
        TokenType t = tok(i)->type;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (depth == 0 && t == T_EQ) { if (ne < 64) eqs[ne++] = i; }
        else if (depth == 0 && isAugOp(t) && aug < 0 && ne == 0) aug = i;
        else if (depth == 0 && t == T_COLON && annot < 0 && ne == 0 && aug < 0) annot = i;
        else if (t == T_LAMBDA) i = skipLambdaParams(i);   /* 'lambda x=1: ...' defaults are not assignments */
    }

    if (annot >= 0) {
        /* target: annotation [= value]; the annotation is not evaluated */
        if (annot == start) errorAt(tok(annot), "expected a target before ':'");
        if (ne > 1) errorAt(tok(eqs[1]), "an annotated assignment has a single target");
        if (ne == 1) {
            P.pos = eqs[0] + 1;
            if (P.pos >= end) errorAt(tok(eqs[0]), "expected a value after '='");
            exprList();
            compileStoreTarget(start, annot);
        }
        P.pos = end;
        return;
    }

    if (aug >= 0) {
        TokenType opTok = tok(aug)->type;
        uint8_t op;
        switch (opTok) {
            case T_PLUSEQ: op = OP_ADD; break;
            case T_MINUSEQ: op = OP_SUB; break;
            case T_STAREQ: op = OP_MUL; break;
            case T_SLASHEQ: op = OP_DIV; break;
            case T_SLASHSLASHEQ: op = OP_FLOORDIV; break;
            case T_PERCENTEQ: op = OP_MOD; break;
            case T_AMPEQ: op = OP_BAND; break;
            case T_PIPEEQ: op = OP_BOR; break;
            case T_CARETEQ: op = OP_BXOR; break;
            case T_LSHIFTEQ: op = OP_SHL; break;
            case T_RSHIFTEQ: op = OP_SHR; break;
            default: op = OP_POW; break;
        }
        if (aug - start == 1 && tok(start)->type == T_NAME) {
            Token* n = tok(start);
            emitLoadName(n->start, n->length);
            P.pos = aug + 1;
            exprList();
            emitByte(op);
            emitStoreName(n->start, n->length);
            return;
        }
        int d = 0, last = -1;
        for (int i = start; i < aug; i++) {
            TokenType t = tok(i)->type;
            if (d == 0 && (t == T_DOT || t == T_LBRACKET) && i > start) last = i;
            if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) d++;
            else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) d--;
        }
        if (last < 0) errorAt(tok(start), "invalid augmented assignment target");
        TokenType saved = tok(last)->type;
        tok(last)->type = T_EOF;
        P.pos = start;
        parsePrecedence(PREC_CALL);
        tok(last)->type = saved;
        if (P.pos != last) errorAt(tok(start), "invalid augmented assignment target");
        if (saved == T_DOT) {
            uint16_t nc = tokenConstant(tok(last + 1));
            emitByte(OP_DUP);
            emitByte(OP_GET_ATTR);
            emitShort(nc);
            P.pos = aug + 1;
            exprList();
            emitByte(op);
            emitByte(OP_SET_ATTR);
            emitShort(nc);
        } else {
            P.pos = last + 1;
            indexExpr();
            consume(T_RBRACKET, "expected ']'");
            emitByte(OP_DUP2);
            emitByte(OP_GET_INDEX);
            P.pos = aug + 1;
            exprList();
            emitByte(op);
            emitByte(OP_SET_INDEX);
        }
        P.pos = end;
        return;
    }

    if (ne > 0) {
        P.pos = eqs[ne - 1] + 1;
        if (P.pos >= end) errorAt(tok(eqs[ne - 1]), "expected a value after '='");
        exprList();
        if (P.pos != end) errorAtCurrent("unexpected token after assignment value");
        int targetStart = start;
        for (int i = 0; i < ne; i++) {
            if (i < ne - 1) emitByte(OP_DUP);
            compileStoreTarget(targetStart, eqs[i]);
            targetStart = eqs[i] + 1;
        }
        P.pos = end;
        return;
    }

    exprList();
    if (P.repl && current->type == TYPE_SCRIPT) emitByte(OP_PRINT_EXPR);
    else emitByte(OP_POP);
}

static void emitPopTemps(int n) {
    for (int i = 0; i < n; i++) emitByte(OP_POP);
}

/* runs the clean-ups from the innermost one up to (not including) stop, closing the try handlers
   they leave; current->tryDepth ends at the depth outside the last one */
static void emitUnwind(Unwind* stop) {
    for (Unwind* u = current->unwind; u != stop; u = u->enclosing) {
        for (int i = u->tryDepth; i < current->tryDepth; i++) emitByte(OP_END_TRY);
        current->tryDepth = u->tryDepth;
        if (u->isWith) {
            emitBytes(OP_GET_LOCAL, (uint8_t)u->slot);
            emitByte(OP_NIL);
            emitByte(OP_NIL);
            emitByte(OP_NIL);
            emitBytes(OP_CALL, 3);
            emitByte(OP_POP);
        } else {
            /* the finally block again, here; a return or break in it leaves only outer constructs */
            Unwind* saved = current->unwind;
            int savedPos = P.pos;
            current->unwind = u->enclosing;
            P.pos = u->bodyPos;
            block();
            P.pos = savedPos;
            current->unwind = saved;
        }
    }
}

static void breakStatement(void) {
    Loop* loop = current->loop;
    if (loop == NULL) error("'break' outside loop");
    int savedDepth = current->tryDepth;
    emitUnwind(loop->unwind);
    for (int i = loop->tryDepth; i < current->tryDepth; i++) emitByte(OP_END_TRY);
    current->tryDepth = savedDepth;
    emitPopTemps(current->temps - loop->tempsAtBreak);
    jumpAdd(&current->breaks, emitJump(OP_JUMP));
}

static void continueStatement(void) {
    Loop* loop = current->loop;
    if (loop == NULL) error("'continue' outside loop");
    int savedDepth = current->tryDepth;
    emitUnwind(loop->unwind);
    for (int i = loop->tryDepth; i < current->tryDepth; i++) emitByte(OP_END_TRY);
    current->tryDepth = savedDepth;
    emitPopTemps(current->temps - loop->tempsAtContinue);
    emitLoop(loop->start);
}

static void returnStatement(void) {
    if (current->type == TYPE_SCRIPT) error("'return' outside function");
    if (atStmtEnd()) {
        if (current->type == TYPE_INIT) emitBytes(OP_GET_LOCAL, 0);
        else emitByte(OP_NIL);
    } else {
        if (current->type == TYPE_INIT) error("cannot return a value from __init__");
        exprList();
    }
    if (current->unwind != NULL) {
        /* finally blocks and __exit__ calls run with the return value kept on the stack */
        int savedDepth = current->tryDepth;
        current->temps++;
        emitUnwind(NULL);
        current->temps--;
        current->tryDepth = savedDepth;
    }
    emitByte(OP_RETURN);
}

static void recordImport(Token* first, int pos) {
    /* rebuild dotted name from tokens starting at pos */
    char buf[512];
    int n = 0;
    (void)first;
    int i = pos;
    for (;;) {
        Token* t = tok(i);
        if (t->type != T_NAME) break;
        if (n + t->length + 1 >= (int)sizeof(buf)) break;
        memcpy(buf + n, t->start, t->length);
        n += t->length;
        if (tok(i + 1)->type != T_DOT) break;
        buf[n++] = '.';
        i += 2;
    }
    buf[n] = '\0';
    for (int k = 0; k < importCount; k++)
        if (strcmp(importNames[k], buf) == 0) return;
    if (importCount + 1 > importCap) {
        importCap = importCap < 8 ? 8 : importCap * 2;
        importNames = (char**)realloc(importNames, sizeof(char*) * importCap);
    }
    importNames[importCount] = (char*)malloc(n + 1);
    memcpy(importNames[importCount], buf, n + 1);
    importCount++;
}

static uint16_t dottedName(Token** lastPart) {
    int start = P.pos;
    consume(T_NAME, "expected module name");
    const char* s = PREV->start;
    *lastPart = PREV;
    while (match(T_DOT)) {
        consume(T_NAME, "expected name after '.'");
        *lastPart = PREV;
    }
    recordImport(tok(start), start);
    int len = (int)((*lastPart)->start + (*lastPart)->length - s);
    /* normalise: strip whitespace between parts */
    char buf[512];
    int n = 0;
    for (int i = 0; i < len && n < 511; i++)
        if (s[i] != ' ' && s[i] != '\t') buf[n++] = s[i];
    return nameConstant(buf, n);
}

static void importStatement(void) {
    do {   /* import a, b.c as d */
        Token* last;
        uint16_t mod = dottedName(&last);
        emitByte(OP_IMPORT);
        emitShort(mod);
        if (match(T_AS)) {
            consume(T_NAME, "expected name after 'as'");
            last = PREV;
        }
        emitStoreName(last->start, last->length);
    } while (match(T_COMMA));
}

static void fromImportStatement(void) {
    Token* last;
    uint16_t mod = dottedName(&last);
    consume(T_IMPORT, "expected 'import'");
    emitByte(OP_IMPORT);
    emitShort(mod);
    if (match(T_STAR)) {
        if (current->type != TYPE_SCRIPT) error("'from ... import *' only allowed at module level");
        emitByte(OP_IMPORT_STAR);
        return;
    }
    bool paren = match(T_LPAREN);
    do {
        if (paren && check(T_RPAREN)) break;
        consume(T_NAME, "expected name to import");
        Token* name = PREV;
        emitByte(OP_IMPORT_FROM);
        emitShort(tokenConstant(name));
        if (match(T_AS)) {
            consume(T_NAME, "expected name after 'as'");
            name = PREV;
        }
        emitStoreName(name->start, name->length);
    } while (match(T_COMMA));
    if (paren) consume(T_RPAREN, "expected ')'");
    emitByte(OP_POP);
}

static void raiseStatement(void) {
    if (atStmtEnd()) {
        emitByte(OP_NIL);   /* re-raise current exception */
    } else {
        expression();
        if (match(T_FROM)) {   /* raise X from cause: the cause is evaluated but not kept */
            expression();
            emitByte(OP_POP);
        }
    }
    emitByte(OP_RAISE);
}

static void assertStatement(void) {
    expression();
    int ok = emitJump(OP_JUMP_IF_TRUE);
    emitByte(OP_POP);
    emitByte(OP_GET_GLOBAL);
    emitShort(nameConstant("AssertionError", 14));
    if (match(T_COMMA)) {
        expression();
        emitBytes(OP_CALL, 1);
    } else {
        emitBytes(OP_CALL, 0);
    }
    emitByte(OP_RAISE);
    patchJump(ok);
    emitByte(OP_POP);
}

static void delStatement(void) {
    do {
        int start = P.pos;
        int end = start;
        int depth = 0;
        for (;;) {
            TokenType t = tok(end)->type;
            if (t == T_EOF) break;
            if (depth == 0 && (t == T_COMMA || t == T_NEWLINE || t == T_SEMICOLON)) break;
            if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
            if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
            end++;
        }
        if (end - start == 1 && tok(start)->type == T_NAME) {
            emitByte(OP_NIL);
            emitStoreName(tok(start)->start, tok(start)->length);
            P.pos = end;
        } else if (tok(end - 1)->type == T_RBRACKET) {
            int open = -1, d = 0;
            for (int i = end - 1; i >= start; i--) {
                TokenType t = tok(i)->type;
                if (t == T_RBRACKET || t == T_RPAREN || t == T_RBRACE) d++;
                if (t == T_LBRACKET || t == T_LPAREN || t == T_LBRACE) {
                    d--;
                    if (d == 0) { open = i; break; }
                }
            }
            if (open <= start) errorAt(tok(start), "invalid 'del' target");
            TokenType saved = tok(open)->type;
            tok(open)->type = T_EOF;
            P.pos = start;
            parsePrecedence(PREC_CALL);
            tok(open)->type = saved;
            P.pos = open + 1;
            emitByte(indexOrSlice() ? OP_DEL_SLICE : OP_DEL_INDEX);
        } else {
            errorAt(tok(start), "can only delete names and items");
        }
    } while (match(T_COMMA));
}

static void simpleStatement(void) {
    if (match(T_PASS)) return;
    if (match(T_BREAK)) { breakStatement(); return; }
    if (match(T_CONTINUE)) { continueStatement(); return; }
    if (match(T_RETURN)) { returnStatement(); return; }
    if (match(T_RAISE)) { raiseStatement(); return; }
    if (match(T_IMPORT)) { importStatement(); return; }
    if (match(T_FROM)) { fromImportStatement(); return; }
    if (match(T_ASSERT)) { assertStatement(); return; }
    if (match(T_DEL)) { delStatement(); return; }
    if (match(T_GLOBAL) || match(T_NONLOCAL)) {
        /* handled by the function pre-scan */
        do { consume(T_NAME, "expected name"); } while (match(T_COMMA));
        return;
    }
    expressionOrAssignment();
}

static void simpleStatements(void) {
    simpleStatement();
    while (match(T_SEMICOLON)) {
        if (check(T_NEWLINE) || check(T_EOF)) break;
        simpleStatement();
    }
    if (!match(T_NEWLINE) && !check(T_EOF) && !check(T_DEDENT)) errorAtCurrent("expected end of statement");
}

static void block(void) {
    consume(T_COLON, "expected ':'");
    if (match(T_NEWLINE)) {
        if (!match(T_INDENT)) errorAtCurrent("expected an indented block");
        while (!check(T_DEDENT) && !check(T_EOF)) {
            if (match(T_NEWLINE)) continue;
            statement();
        }
        match(T_DEDENT);
        return;
    }
    simpleStatements();
}

static void ifStatement(void) {
    expression();
    int thenJump = emitJump(OP_POP_JUMP_IF_FALSE);
    block();
    int endBase = current->ends.count;
    while (check(T_ELIF) || check(T_ELSE)) {
        jumpAdd(&current->ends, emitJump(OP_JUMP));
        patchJump(thenJump);
        thenJump = -1;
        if (match(T_ELIF)) {
            expression();
            thenJump = emitJump(OP_POP_JUMP_IF_FALSE);
            block();
        } else {
            advance();
            block();
            break;
        }
    }
    if (thenJump >= 0) patchJump(thenJump);
    jumpsPatchFrom(&current->ends, endBase);
}

static void beginLoop(Loop* loop, int start) {
    loop->enclosing = current->loop;
    loop->start = start;
    loop->breakBase = current->breaks.count;
    loop->tryDepth = current->tryDepth;
    loop->unwind = current->unwind;
    current->loop = loop;
}


static void whileStatement(void) {
    int loopStart = chunk()->count;
    expression();
    int exitJump = emitJump(OP_POP_JUMP_IF_FALSE);
    Loop loop;
    beginLoop(&loop, loopStart);
    loop.tempsAtBreak = current->temps;
    loop.tempsAtContinue = current->temps;
    block();
    emitLoop(loopStart);
    patchJump(exitJump);
    current->loop = loop.enclosing;
    if (match(T_ELSE)) block();
    jumpsPatchFrom(&current->breaks, loop.breakBase);
}

static void forStatement(void) {
    int targetStart = P.pos;
    int depth = 0;
    while (!(depth == 0 && check(T_IN))) {
        if (check(T_EOF) || check(T_NEWLINE)) errorAtCurrent("expected 'in' in for loop");
        TokenType t = CUR->type;
        if (t == T_LPAREN || t == T_LBRACKET) depth++;
        if (t == T_RPAREN || t == T_RBRACKET) depth--;
        advance();
    }
    int targetEnd = P.pos;
    advance();
    exprList();
    emitByte(OP_GET_ITER);
    int tempsBefore = current->temps;
    current->temps++;
    int loopStart = chunk()->count;
    int exitJump = emitJump(OP_FOR_ITER);
    int after = P.pos;
    compileStoreTarget(targetStart, targetEnd);
    P.pos = after;

    Loop loop;
    beginLoop(&loop, loopStart);
    loop.tempsAtBreak = tempsBefore;
    loop.tempsAtContinue = current->temps;
    block();
    emitLoop(loopStart);
    patchJump(exitJump);
    current->temps--;
    current->loop = loop.enclosing;
    if (match(T_ELSE)) block();
    jumpsPatchFrom(&current->breaks, loop.breakBase);
}

static void tryStatement(void) {
    /* find out whether there is a finally clause at this level */
    bool hasFinally = false;
    int finallyAt = -1;
    {
        int i = P.pos;
        int end = bodyEnd(i + 1);
        i = end;
        for (;;) {
            TokenType t = tok(i)->type;
            if (t == T_EXCEPT || t == T_ELSE) {
                int j = i;
                int d = 0;
                while (!(d == 0 && tok(j)->type == T_COLON)) {
                    TokenType tt = tok(j)->type;
                    if (tt == T_EOF) break;
                    if (tt == T_LPAREN || tt == T_LBRACKET) d++;
                    if (tt == T_RPAREN || tt == T_RBRACKET) d--;
                    j++;
                }
                i = bodyEnd(j + 1);
                continue;
            }
            if (t == T_FINALLY) {
                hasFinally = true;
                finallyAt = i;
            }
            break;
        }
    }

    int finTry = -1;
    Unwind fin;
    if (hasFinally) {
        fin.enclosing = current->unwind;
        fin.isWith = false;
        fin.bodyPos = finallyAt + 1;
        fin.slot = 0;
        fin.tryDepth = current->tryDepth;
        current->unwind = &fin;
        finTry = emitJump(OP_TRY);
        current->tryDepth++;
    }
    int tryJump = emitJump(OP_TRY);
    current->tryDepth++;
    block();
    emitByte(OP_END_TRY);
    current->tryDepth--;

    int hasExcept = check(T_EXCEPT);
    int toElse = emitJump(OP_JUMP);
    patchJump(tryJump);

    int endBase = current->ends.count;
    bool catchAll = false;
    if (hasExcept) {
        while (match(T_EXCEPT)) {
            int next = -1;
            if (!check(T_COLON) && !check(T_AS)) {
                expression();
                emitByte(OP_EXC_MATCH);
                next = emitJump(OP_POP_JUMP_IF_FALSE);
            } else {
                catchAll = true;
            }
            if (match(T_AS)) {
                consume(T_NAME, "expected name after 'as'");
                Token* n = PREV;
                emitByte(OP_DUP);
                emitStoreName(n->start, n->length);
            }
            emitByte(OP_POP);
            block();
            jumpAdd(&current->ends, emitJump(OP_JUMP));
            if (next >= 0) patchJump(next);
        }
    }
    if (!catchAll) emitByte(OP_RAISE);   /* no handler matched: re-raise */
    patchJump(toElse);
    if (match(T_ELSE)) block();
    jumpsPatchFrom(&current->ends, endBase);

    if (hasFinally) {
        current->unwind = fin.enclosing;
        consume(T_FINALLY, "expected 'finally'");
        emitByte(OP_END_TRY);
        current->tryDepth--;
        int finStart = P.pos;
        block();
        int over = emitJump(OP_JUMP);
        patchJump(finTry);
        /* exceptional path: exception on stack, run finally then re-raise */
        int after = P.pos;
        P.pos = finStart;
        current->temps++;
        block();
        current->temps--;
        P.pos = after;
        emitByte(OP_RAISE);
        patchJump(over);
    } else if (!hasExcept) {
        errorAtCurrent("'try' needs 'except' or 'finally'");
    }
}

/* with a as x, b: body  ==  with a as x: with b: body. The bound __exit__ of each manager
   stays on the stack as a hidden value while its body runs. */
static void withItems(void) {
    expression();
    emitByte(OP_WITH_ENTER);   /* [exit value] */
    if (match(T_AS)) {
        int start = P.pos, end = start, depth = 0;
        for (;; end++) {
            TokenType t = tok(end)->type;
            if (t == T_EOF || t == T_NEWLINE) break;
            if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
            else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
            else if (depth == 0 && (t == T_COMMA || t == T_COLON)) break;
        }
        compileStoreTarget(start, end);
        P.pos = end;
    } else {
        emitByte(OP_POP);
    }
    current->temps++;
    int slot = current->localCount + current->temps - 1;
    if (slot > 255) error("too many nested blocks");
    Unwind u;
    u.enclosing = current->unwind;
    u.isWith = true;
    u.bodyPos = 0;
    u.slot = slot;
    u.tryDepth = current->tryDepth;
    int handler = emitJump(OP_TRY);
    current->tryDepth++;
    current->unwind = &u;
    if (match(T_COMMA)) withItems();
    else block();
    current->unwind = u.enclosing;
    emitByte(OP_END_TRY);
    current->tryDepth--;
    /* normal exit: exit(nil, nil, nil) */
    emitByte(OP_NIL);
    emitByte(OP_NIL);
    emitByte(OP_NIL);
    emitBytes(OP_CALL, 3);
    emitByte(OP_POP);
    int over = emitJump(OP_JUMP);
    patchJump(handler);
    emitByte(OP_WITH_EXIT_EXC);   /* [exit exc]: suppressed or raised again */
    patchJump(over);
    current->temps--;
}

/* CUR is the name `match`: is this the head of a match statement? */
static bool looksLikeMatch(void) {
    int depth = 0, i = P.pos + 1;
    TokenType first = tok(i)->type;
    if (first == T_EQ || first == T_DOT || first == T_NEWLINE || first == T_COLON || first == T_COMMA || isAugOp(first))
        return false;
    for (;; i++) {
        TokenType t = tok(i)->type;
        if (t == T_EOF) return false;
        if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
        else if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
        else if (depth == 0 && t == T_NEWLINE) break;
    }
    return tok(i - 1)->type == T_COLON && tok(i + 1)->type == T_INDENT && tok(i + 2)->type == T_NAME &&
           tokEq(tok(i + 2), "case");
}

static void matchStatement(void) {
    exprList();
    current->temps++;
    consume(T_COLON, "expected ':' after match subject");
    consume(T_NEWLINE, "expected newline after 'match ...:'");
    if (!match(T_INDENT)) errorAtCurrent("expected indented 'case' blocks");
    int endBase = current->ends.count;
    while (!check(T_DEDENT) && !check(T_EOF)) {
        if (match(T_NEWLINE)) continue;
        if (!(check(T_NAME) && tokEq(CUR, "case"))) errorAtCurrent("expected 'case'");
        advance();
        int nextCase = -1;
        if (check(T_NAME) && tokEq(CUR, "_") && (checkAt(1, T_COLON) || checkAt(1, T_IF))) {
            advance();
        } else {
            int okBase = current->ends.count;
            for (;;) {
                emitByte(OP_DUP);
                parsePrecedence(PREC_BOR + 1);
                emitByte(OP_EQ);
                if (match(T_COMMA) || match(T_PIPE)) {
                    jumpAdd(&current->ends, emitJump(OP_JUMP_IF_TRUE));
                    emitByte(OP_POP);
                    continue;
                }
                break;
            }
            jumpsPatchFrom(&current->ends, okBase);
            nextCase = emitJump(OP_POP_JUMP_IF_FALSE);
        }
        int guardJump = -1;
        if (match(T_IF)) {
            expression();
            guardJump = emitJump(OP_POP_JUMP_IF_FALSE);
        }
        block();
        jumpAdd(&current->ends, emitJump(OP_JUMP));
        if (nextCase >= 0) patchJump(nextCase);
        if (guardJump >= 0) patchJump(guardJump);
    }
    match(T_DEDENT);
    jumpsPatchFrom(&current->ends, endBase);
    emitByte(OP_POP);
    current->temps--;
}

static void function(FunctionType type, Token* name) {
    Compiler* c = newCompiler();
    initCompiler(c, type, name->start, name->length);
    vm_pushRoot(OBJ_VAL(c->function));
    ParamInfo info;
    consume(T_LPAREN, "expected '(' after function name");
    parameters(&info, T_RPAREN, type == TYPE_METHOD || type == TYPE_INIT);
    consume(T_RPAREN, "expected ')' after parameters");
    if (match(T_ARROW)) annotation(current->function, copyString("return", 6), false);
    if (!check(T_COLON)) errorAtCurrent("expected ':' after function signature");
    prescanBody(P.pos + 1);
    current->function->doc = docstring(P.pos + 1);
    block();
    ObjFunction* f = endCompiler();
    emitClosure(f, c, &info);
    freeCompiler(c);
    vm_popRoot();
}

static int decorators(void) {
    int n = 0;
    while (match(T_AT)) {
        expression();
        consume(T_NEWLINE, "expected newline after decorator");
        n++;
    }
    return n;
}

static void applyDecorators(int n) {
    for (int i = 0; i < n; i++) emitBytes(OP_CALL, 1);
}

static void defStatement(int decoCount) {
    consume(T_NAME, "expected function name");
    Token* name = PREV;
    function(TYPE_FUNCTION, name);
    applyDecorators(decoCount);
    emitStoreName(name->start, name->length);
}

static void classStatement(int decoCount) {
    consume(T_NAME, "expected class name");
    Token* name = PREV;
    emitByte(OP_CLASS);
    emitShort(tokenConstant(name));
    if (match(T_LPAREN)) {
        if (!check(T_RPAREN)) {
            expression();
            emitByte(OP_INHERIT);
        }
        consume(T_RPAREN, "expected ')' after base class");
    }
    consume(T_COLON, "expected ':' after class header");
    current->temps++;
    if (match(T_NEWLINE)) {
        if (!match(T_INDENT)) errorAtCurrent("expected an indented class body");
        Token* members[256];
        int memberCount = 0;
        Token* fields[256];   /* annotated attributes, in order: the class gets them as __fields__ */
        int fieldCount = 0;
        ClassCtx savedCtx = classCtx;
        int slot = current->localCount + current->temps - 1;
        classCtx.owner = slot < 256 ? current : NULL;
        classCtx.slot = slot;
        classCtx.members = members;
        classCtx.count = 0;
        while (!check(T_DEDENT) && !check(T_EOF)) {
            if (match(T_NEWLINE)) continue;
            classCtx.count = memberCount;
            /* @staticmethod: compiled as a plain function, without the self slot */
            bool isStatic = false;
            for (int i = P.pos; tok(i)->type == T_AT; ) {
                if (tok(i + 1)->type == T_NAME && tokEq(tok(i + 1), "staticmethod") && tok(i + 2)->type == T_NEWLINE)
                    isStatic = true;
                while (tok(i)->type != T_NEWLINE && tok(i)->type != T_EOF) i++;
                i++;
            }
            int deco = decorators();
            if (match(T_DEF)) {
                consume(T_NAME, "expected method name");
                Token* m = PREV;
                if (memberCount < 256) members[memberCount++] = m;
                bool isInit = tokEq(m, "__init__");
                function(isStatic ? TYPE_FUNCTION : isInit ? TYPE_INIT : TYPE_METHOD, m);
                applyDecorators(deco);
                emitByte(OP_METHOD);
                emitShort(tokenConstant(m));
            } else if (deco > 0) {
                errorAtCurrent("decorators in a class body must be followed by 'def'");
            } else if (match(T_PASS)) {
                consume(T_NEWLINE, "expected newline");
            } else if (check(T_STRING) && (checkAt(1, T_NEWLINE))) {
                advance(); advance(); /* docstring */
            } else if (check(T_NAME) && checkAt(1, T_COLON)) {
                /* annotated attribute: name: annotation [= value] */
                Token* attr = CUR;
                if (fieldCount < 256) fields[fieldCount++] = attr;
                advance();
                int depth = 0;
                while (!check(T_EOF) && !(depth == 0 && (check(T_EQ) || check(T_NEWLINE)))) {
                    TokenType t = CUR->type;
                    if (t == T_LPAREN || t == T_LBRACKET || t == T_LBRACE) depth++;
                    if (t == T_RPAREN || t == T_RBRACKET || t == T_RBRACE) depth--;
                    advance();
                }
                if (match(T_EQ)) {
                    if (memberCount < 256) members[memberCount++] = attr;
                    expression();
                    emitByte(OP_METHOD);
                    emitShort(tokenConstant(attr));
                }
                if (!match(T_NEWLINE) && !check(T_DEDENT)) errorAtCurrent("expected newline");
            } else if (check(T_NAME) && checkAt(1, T_EQ)) {
                Token* attr = CUR;
                if (memberCount < 256) members[memberCount++] = attr;
                advance(); advance();
                expression();
                emitByte(OP_METHOD);
                emitShort(tokenConstant(attr));
                if (!match(T_NEWLINE) && !check(T_DEDENT)) errorAtCurrent("expected newline");
            } else {
                errorAtCurrent("class body may only contain methods, attributes and 'pass'");
            }
        }
        if (fieldCount > 0) {
            for (int i = 0; i < fieldCount; i++) emitConstant(OBJ_VAL(copyString(fields[i]->start, fields[i]->length)));
            emitByte(OP_BUILD_TUPLE);
            emitShort((uint16_t)fieldCount);
            emitByte(OP_METHOD);
            emitShort(nameConstant("__fields__", 10));
        }
        classCtx = savedCtx;
        match(T_DEDENT);
    } else {
        consume(T_PASS, "expected class body");
        match(T_NEWLINE);
    }
    current->temps--;
    applyDecorators(decoCount);
    emitStoreName(name->start, name->length);
}

static void statement(void) {
    switch (CUR->type) {
        case T_IF: advance(); ifStatement(); return;
        case T_WHILE: advance(); whileStatement(); return;
        case T_FOR: advance(); forStatement(); return;
        case T_TRY: advance(); tryStatement(); return;
        case T_WITH: advance(); withItems(); return;
        case T_NAME:
            /* match and case are soft keywords: `match x:` starts a match statement only when an
               indented `case` follows; otherwise match is a plain name */
            if (tokEq(CUR, "match") && looksLikeMatch()) {
                advance();
                matchStatement();
                return;
            }
            simpleStatements();
            return;
        case T_DEF: advance(); defStatement(0); return;
        case T_CLASS: advance(); classStatement(0); return;
        case T_AT: {
            int n = decorators();
            if (match(T_DEF)) defStatement(n);
            else if (match(T_CLASS)) classStatement(n);
            else errorAtCurrent("expected 'def' or 'class' after decorator");
            return;
        }
        case T_INDENT: errorAtCurrent("unexpected indentation"); return;
        default: simpleStatements();
    }
}

/* ------------------------------------------------------------------ */
/* Entry                                                               */
/* ------------------------------------------------------------------ */

static void freeSubSources(void) {
    for (int i = 0; i < subCount; i++) {
        free(subSources[i].src);
        freeTokens(&subSources[i].toks);
    }
    free(subSources);
    subSources = NULL;
    subCount = subCap = 0;
}

ObjFunction* compile(const char* source, const char* path, ObjModule* module, bool repl) {
    if (!rulesReady) initRules();
    TokenList list;
    tokenize(source, &list, 1);

    for (int i = 0; i < importCount; i++) free(importNames[i]);
    importCount = 0;

    P.toks = list.tokens;
    P.count = list.count;
    P.pos = 0;
    P.path = path;
    P.repl = repl;
    compilingModule = module;

    Compiler* saved = current;
    current = NULL;
    Compiler* c = newCompiler();
    int savedRoots = vm.tempRootCount;
    ClassCtx savedClassCtx = classCtx;
    classCtx.owner = NULL;
    if (setjmp(P.onError) != 0) {
        classCtx = savedClassCtx;
        vm.tempRootCount = savedRoots;
        while (current != NULL) {   /* the compilers of the functions being compiled when it failed */
            Compiler* outer = current->enclosing;
            freeCompiler(current);
            current = outer;
        }
        current = saved;
        compilingModule = NULL;
        freeSubSources();
        freeTokens(&list);
        return NULL;
    }
    initCompiler(c, TYPE_SCRIPT, "<module>", 8);
    if (CUR->type == T_ERROR) errorAtCurrent("");
    while (!check(T_EOF)) {
        if (match(T_NEWLINE)) continue;
        statement();
    }
    ObjFunction* f = endCompiler();
    freeCompiler(c);
    current = saved;
    classCtx = savedClassCtx;
    compilingModule = NULL;
    freeSubSources();
    freeTokens(&list);
    return f;
}

void markCompilerRoots(void) {
    for (Compiler* c = current; c != NULL; c = c->enclosing) markObject((Obj*)c->function);
    markObject((Obj*)compilingModule);
}

int compilerImportCount(void) { return importCount; }
const char* compilerImportName(int i) { return importNames[i]; }
