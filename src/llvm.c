/* copper build --llvm: the translation of --native (native.c), into LLVM IR instead of C.

   The IR is compiled by clang into the same kind of shared library, with the same entry point
   and calling contract, so the loader cannot tell the two apart. It follows the C generator
   instruction for instruction: values made by inline instructions live in allocas t<i> (which
   LLVM turns into registers), constants are folded in, and everything else runs the
   interpreter's implementation of the instruction. Every call into the runtime passes scalars
   and pointers only, never a Value by value: struct passing differs between platforms and IR
   would have to spell each one out. Needs LLVM 15 or newer (opaque pointers). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chunk.h"
#include "native.h"
#include "vm.h"

/* NativeAPI fields (see vm.h): their index in %API */
enum {
    F_EXEC = 2, F_HANDLE, F_FALSEY, F_ITERNEXT, F_CALL, F_INVOKE, F_RET, F_GETGLOBAL, F_SETGLOBAL,
    F_GETATTR, F_SETATTR, F_GETINDEX, F_SETINDEX, F_GETUPVALUE, F_SETUPVALUE, F_FRAMECOUNT,
    F_FALSEYP, F_ITERNEXTP, F_GETUPVALUEP, F_SETUPVALUEP, F_COUNT_
};

#define VMAX 16

typedef struct {
    bool isConst;   /* the constant K[k], not loaded */
    int k;
} VEntry;

typedef struct {
    StrBuf* o;          /* the function's blocks */
    StrBuf* globals;    /* module-level definitions (global lookup caches) */
    ObjFunction* f;
    int fn;             /* function number */
    int ids;            /* next %v<id> */
    int blocks;         /* next b<id> */
    bool open;          /* the current block has no terminator yet */
    VEntry e[VMAX];     /* the virtual operand stack, see native.c */
    int n;
    int temps;
} Gen;

/* an IR operand: "%v3", "true", "42", "0x3FF0000000000000" ... */
typedef struct {
    char s[48];
} Op;

static void ins(Gen* g, const char* fmt, ...) {
    if (!g->open) {   /* code after a terminator: give it a (dead) block */
        sb_printf(g->o, "b%d:\n", g->blocks++);
        g->open = true;
    }
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sb_printf(g->o, "  %s\n", buf);
}

static int id(Gen* g) { return g->ids++; }
static int newBlock(Gen* g) { return g->blocks++; }

static void startBlock(Gen* g, const char* name) {
    if (g->open) sb_printf(g->o, "  br label %%%s\n", name);
    sb_printf(g->o, "%s:\n", name);
    g->open = true;
}

static void startB(Gen* g, int b) {
    char name[24];
    snprintf(name, sizeof name, "b%d", b);
    startBlock(g, name);
}

static void jumpTo(Gen* g, const char* name) {
    if (!g->open) return;
    sb_printf(g->o, "  br label %%%s\n", name);
    g->open = false;
}

static void jumpB(Gen* g, int b) {
    char name[24];
    snprintf(name, sizeof name, "b%d", b);
    jumpTo(g, name);
}

static void condBr(Gen* g, const char* cond, const char* t, const char* f) {
    ins(g, "br i1 %s, label %%%s, label %%%s", cond, t, f);
    g->open = false;
}

static void condBrB(Gen* g, const char* cond, int t, int f) {
    char tn[24], fn[24];
    snprintf(tn, sizeof tn, "b%d", t);
    snprintf(fn, sizeof fn, "b%d", f);
    condBr(g, cond, tn, fn);
}

static void opId(Op* o, int v) { snprintf(o->s, sizeof o->s, "%%v%d", v); }

static void floatLiteral(double d, Op* o) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    snprintf(o->s, sizeof o->s, "0x%016llX", (unsigned long long)bits);
}

static Value constOf(Gen* g, int pos) { return g->f->chunk.constants.values[g->e[pos].k]; }

/* loads a function pointer from the API table */
static int apiFn(Gen* g, int field) {
    int p = id(g), f = id(g);
    ins(g, "%%v%d = getelementptr inbounds %%API, ptr %%A, i32 0, i32 %d", p, field);
    ins(g, "%%v%d = load ptr, ptr %%v%d", f, p);
    return f;
}

/* ---- reading entries ---- */

/* pointer to the Value of entry pos: its alloca, or its slot in the constants */
static void entryPtr(Gen* g, int pos, Op* o) {
    if (!g->e[pos].isConst) {
        snprintf(o->s, sizeof o->s, "%%t%d", pos);
        return;
    }
    int v = id(g);
    ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%K, i64 %d", v, g->e[pos].k);
    opId(o, v);
}

static void payloadPtr(Gen* g, const char* ptr, Op* o) {
    int v = id(g);
    ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %s, i32 0, i32 1", v, ptr);
    opId(o, v);
}

static int loadType(Gen* g, const char* ptr) {
    int v = id(g);
    ins(g, "%%v%d = load i32, ptr %s", v, ptr);
    return v;
}

/* i1: entry pos has type t */
static void isType(Gen* g, int pos, ValueType t, Op* o) {
    if (g->e[pos].isConst) {
        strcpy(o->s, constOf(g, pos).type == t ? "true" : "false");
        return;
    }
    char p[24];
    snprintf(p, sizeof p, "%%t%d", pos);
    int ty = loadType(g, p), v = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", v, ty, (int)t);
    opId(o, v);
}

/* i1: int or float */
static void isNumeric(Gen* g, int pos, Op* o) {
    if (g->e[pos].isConst) {
        Value c = constOf(g, pos);
        strcpy(o->s, IS_INT(c) || IS_FLOAT(c) ? "true" : "false");
        return;
    }
    char p[24];
    snprintf(p, sizeof p, "%%t%d", pos);
    int ty = loadType(g, p), a = id(g), b = id(g), v = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", a, ty, VAL_INT);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", b, ty, VAL_FLOAT);
    ins(g, "%%v%d = or i1 %%v%d, %%v%d", v, a, b);
    opId(o, v);
}

/* i64 payload (meaningful for ints) */
static void intPayload(Gen* g, int pos, Op* o) {
    if (g->e[pos].isConst) {
        Value c = constOf(g, pos);
        snprintf(o->s, sizeof o->s, "%lld", IS_INT(c) ? (long long)AS_INT(c) : 0LL);
        return;
    }
    char p[24];
    snprintf(p, sizeof p, "%%t%d", pos);
    Op pp;
    payloadPtr(g, p, &pp);
    int v = id(g);
    ins(g, "%%v%d = load i64, ptr %s", v, pp.s);
    opId(o, v);
}

/* double payload (meaningful for floats) */
static void floatPayload(Gen* g, int pos, Op* o) {
    if (g->e[pos].isConst) {
        Value c = constOf(g, pos);
        floatLiteral(IS_FLOAT(c) ? AS_FLOAT(c) : 0.0, o);
        return;
    }
    char p[24];
    snprintf(p, sizeof p, "%%t%d", pos);
    Op pp;
    payloadPtr(g, p, &pp);
    int v = id(g);
    ins(g, "%%v%d = load double, ptr %s", v, pp.s);
    opId(o, v);
}

/* double: an int converted, or the float */
static void numPayload(Gen* g, int pos, Op* o) {
    if (g->e[pos].isConst) {
        Value c = constOf(g, pos);
        floatLiteral(IS_INT(c) ? (double)AS_INT(c) : IS_FLOAT(c) ? AS_FLOAT(c) : 0.0, o);
        return;
    }
    Op isInt, i, f;
    isType(g, pos, VAL_INT, &isInt);
    intPayload(g, pos, &i);
    floatPayload(g, pos, &f);
    int c = id(g), v = id(g);
    ins(g, "%%v%d = sitofp i64 %s to double", c, i.s);
    ins(g, "%%v%d = select i1 %s, double %%v%d, double %s", v, isInt.s, c, f.s);
    opId(o, v);
}

/* i8 payload of a bool */
static void boolPayload(Gen* g, const char* ptr, Op* o) {
    Op pp;
    payloadPtr(g, ptr, &pp);
    int v = id(g);
    ins(g, "%%v%d = load i8, ptr %s", v, pp.s);
    opId(o, v);
}

static void copyValue(Gen* g, const char* from, const char* to) {
    int v = id(g);
    ins(g, "%%v%d = load %%Value, ptr %s", v, from);
    ins(g, "store %%Value %%v%d, ptr %s", v, to);
}

/* ---- writing temps ---- */

static void setTemp(Gen* g, int pos, ValueType type, const char* payloadType, const char* payload) {
    char p[24];
    snprintf(p, sizeof p, "%%t%d", pos);
    ins(g, "store i32 %d, ptr %s", (int)type, p);
    Op pp;
    payloadPtr(g, p, &pp);
    ins(g, "store %s %s, ptr %s", payloadType, payload, pp.s);
}

static void setBool(Gen* g, int pos, const char* i1) {
    int v = id(g);
    ins(g, "%%v%d = zext i1 %s to i64", v, i1);
    char s[24];
    snprintf(s, sizeof s, "%%v%d", v);
    setTemp(g, pos, VAL_BOOL, "i64", s);
}

/* ---- the VM stack pointer, kept in %spv ---- */

static int loadSp(Gen* g) {
    int v = id(g);
    ins(g, "%%v%d = load ptr, ptr %%spv", v);
    return v;
}

static int spSlot(Gen* g, int sp, int i) {
    int v = id(g);
    ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%v%d, i64 %d", v, sp, i);
    return v;
}

static void moveSp(Gen* g, int sp, int by) {
    int v = spSlot(g, sp, by);
    ins(g, "store ptr %%v%d, ptr %%spv", v);
}

/* *spp = sp: the runtime takes the stack from there */
static void publishSp(Gen* g) {
    int sp = loadSp(g);
    ins(g, "store ptr %%v%d, ptr %%spp", sp);
}

/* sp = *spp after the runtime ran */
static void refreshSp(Gen* g) {
    int v = id(g);
    ins(g, "%%v%d = load ptr, ptr %%spp", v);
    ins(g, "store ptr %%v%d, ptr %%spv", v);
}

/* continues when the i8 result r is true, else goes to exc */
static void checkOk(Gen* g, int r) {
    int ok = id(g), cont = newBlock(g);
    ins(g, "%%v%d = icmp ne i8 %%v%d, 0", ok, r);
    char cond[24], cn[24];
    snprintf(cond, sizeof cond, "%%v%d", ok);
    snprintf(cn, sizeof cn, "b%d", cont);
    condBr(g, cond, cn, "exc");
    startB(g, cont);
}

/* EXEC(off): the interpreter runs the instruction at off */
static void emitExec(Gen* g, int off) {
    publishSp(g);
    int ip = id(g);
    ins(g, "%%v%d = getelementptr inbounds i8, ptr %%code, i64 %d", ip, off);
    int f = apiFn(g, F_EXEC), r = id(g);
    ins(g, "%%v%d = call i8 %%v%d(ptr %%frame, ptr %%v%d)", r, f, ip);
    checkOk(g, r);
    refreshSp(g);
}

/* RT(next, call): a direct runtime entry; the ip is set for tracebacks. args: the rest of the
   argument list after the function, with a leading comma when not empty */
static void emitRuntime(Gen* g, int next, int field, const char* args) {
    publishSp(g);
    int ip = id(g);
    ins(g, "%%v%d = getelementptr inbounds i8, ptr %%code, i64 %d", ip, next);
    ins(g, "store ptr %%v%d, ptr %%ipp", ip);
    int f = apiFn(g, field), r = id(g);
    ins(g, "%%v%d = call i8 %%v%d(%s)", r, f, args);
    checkOk(g, r);
    refreshSp(g);
}

/* ptr operand to the string constant K[k] (a name) */
static int nameConst(Gen* g, int k) {
    int p = id(g), v = id(g);
    ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%K, i64 %d, i32 1", p, k);
    ins(g, "%%v%d = load ptr, ptr %%v%d", v, p);
    return v;
}

/* ---- virtual stack (as in native.c) ---- */

static void vTrack(Gen* g) {
    if (g->n > g->temps) g->temps = g->n;
}

/* writes the bottom m entries to the VM stack */
static void vStore(Gen* g, int m) {
    if (m <= 0) return;
    int sp = loadSp(g);
    for (int i = 0; i < m; i++) {
        Op from;
        entryPtr(g, i, &from);
        int to = spSlot(g, sp, i);
        char t[24];
        snprintf(t, sizeof t, "%%v%d", to);
        copyValue(g, from.s, t);
    }
    moveSp(g, sp, m);
}

static void vFlush(Gen* g) {
    vStore(g, g->n);
    g->n = 0;
}

static void copyTemp(Gen* g, int from, int to) {
    char f[24], t[24];
    snprintf(f, sizeof f, "%%t%d", from);
    snprintf(t, sizeof t, "%%t%d", to);
    copyValue(g, f, t);
}

/* flushes all but the top `keep` entries */
static void vFlushBelow(Gen* g, int keep) {
    int m = g->n - keep;
    if (m <= 0) return;
    vStore(g, m);
    for (int j = 0; j < keep; j++) {
        g->e[j] = g->e[j + m];
        if (!g->e[j].isConst) copyTemp(g, j + m, j);
    }
    g->n = keep;
}

/* makes the top k values entries, taking them from the VM stack when needed */
static void vNeed(Gen* g, int k) {
    int m = k - g->n;
    if (m <= 0) return;
    for (int j = g->n - 1; j >= 0; j--) {
        g->e[j + m] = g->e[j];
        if (!g->e[j].isConst) copyTemp(g, j, j + m);
    }
    g->n = k;
    vTrack(g);
    int sp = loadSp(g);
    for (int j = 0; j < m; j++) {
        g->e[j].isConst = false;
        int from = spSlot(g, sp, j - m);
        char f[24], t[24];
        snprintf(f, sizeof f, "%%v%d", from);
        snprintf(t, sizeof t, "%%t%d", j);
        copyValue(g, f, t);
    }
    moveSp(g, sp, -m);
}

static int vPush(Gen* g) {
    if (g->n == VMAX) vFlush(g);
    g->e[g->n].isConst = false;
    g->n++;
    vTrack(g);
    return g->n - 1;
}

static void vMaterialize(Gen* g, int i) {
    if (!g->e[i].isConst) return;
    Op from;
    entryPtr(g, i, &from);
    char t[24];
    snprintf(t, sizeof t, "%%t%d", i);
    copyValue(g, from.s, t);
    g->e[i].isConst = false;
}

/* slow path: the `pops` entries go to the VM stack, the interpreter runs the instruction and its
   result comes back into t0 */
static void vSlow(Gen* g, int off, int pops) {
    vStore(g, pops);
    emitExec(g, off);
    int sp = loadSp(g);
    int top = spSlot(g, sp, -1);
    ins(g, "store ptr %%v%d, ptr %%spv", top);
    char f[24];
    snprintf(f, sizeof f, "%%v%d", top);
    copyValue(g, f, "%t0");
}

/* i1 falsiness of the Value at ptr: bool, nil and int inline, others through the runtime */
static void emitFalsey(Gen* g, const char* ptr, Op* out) {
    int ty = loadType(g, ptr);
    int bBool = newBlock(g), bNot = newBlock(g), bNil = newBlock(g), bNot2 = newBlock(g), bInt = newBlock(g),
        bApi = newBlock(g), bEnd = newBlock(g);
    int c1 = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", c1, ty, VAL_BOOL);
    char c[24];
    snprintf(c, sizeof c, "%%v%d", c1);
    condBrB(g, c, bBool, bNot);
    startB(g, bBool);
    Op b;
    boolPayload(g, ptr, &b);
    int r1 = id(g);
    ins(g, "%%v%d = icmp eq i8 %s, 0", r1, b.s);
    ins(g, "store i1 %%v%d, ptr %%fb", r1);
    jumpB(g, bEnd);
    startB(g, bNot);
    int c2 = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", c2, ty, VAL_NIL);
    snprintf(c, sizeof c, "%%v%d", c2);
    condBrB(g, c, bNil, bNot2);
    startB(g, bNil);
    ins(g, "store i1 true, ptr %%fb");
    jumpB(g, bEnd);
    startB(g, bNot2);
    int c3 = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", c3, ty, VAL_INT);
    snprintf(c, sizeof c, "%%v%d", c3);
    condBrB(g, c, bInt, bApi);
    startB(g, bInt);
    Op pp;
    payloadPtr(g, ptr, &pp);
    int iv = id(g), r2 = id(g);
    ins(g, "%%v%d = load i64, ptr %s", iv, pp.s);
    ins(g, "%%v%d = icmp eq i64 %%v%d, 0", r2, iv);
    ins(g, "store i1 %%v%d, ptr %%fb", r2);
    jumpB(g, bEnd);
    startB(g, bApi);
    copyValue(g, ptr, "%scratch");   /* a temp whose address escaped could not live in registers */
    int f = apiFn(g, F_FALSEYP), r8 = id(g), r3 = id(g);
    ins(g, "%%v%d = call i8 %%v%d(ptr %%scratch)", r8, f);
    ins(g, "%%v%d = icmp ne i8 %%v%d, 0", r3, r8);
    ins(g, "store i1 %%v%d, ptr %%fb", r3);
    jumpB(g, bEnd);
    startB(g, bEnd);
    int v = id(g);
    ins(g, "%%v%d = load i1, ptr %%fb", v);
    opId(out, v);
}

static void resultIsT0(Gen* g) {
    g->n = 1;
    g->e[0].isConst = false;
}

/* +, -, *: int path (an overflow goes to the float path, as in the VM), float path, VM */
static void emitArith(Gen* g, int off, int kind) {
    static const char* const ovf[] = {"sadd", "ssub", "smul"};
    static const char* const fop[] = {"fadd", "fsub", "fmul"};
    vNeed(g, 2);
    vFlushBelow(g, 2);
    Op ai, bi;
    isType(g, 0, VAL_INT, &ai);
    isType(g, 1, VAL_INT, &bi);
    int both = id(g);
    ins(g, "%%v%d = and i1 %s, %s", both, ai.s, bi.s);
    int bInt = newBlock(g), bIntOk = newBlock(g), bNotInt = newBlock(g), bFlt = newBlock(g), bSlow = newBlock(g),
        bDone = newBlock(g);
    char c[24];
    snprintf(c, sizeof c, "%%v%d", both);
    condBrB(g, c, bInt, bNotInt);
    startB(g, bInt);
    Op x, y;
    intPayload(g, 0, &x);
    intPayload(g, 1, &y);
    int r = id(g), rv = id(g), ov = id(g);
    ins(g, "%%v%d = call { i64, i1 } @llvm.%s.with.overflow.i64(i64 %s, i64 %s)", r, ovf[kind], x.s, y.s);
    ins(g, "%%v%d = extractvalue { i64, i1 } %%v%d, 0", rv, r);
    ins(g, "%%v%d = extractvalue { i64, i1 } %%v%d, 1", ov, r);
    snprintf(c, sizeof c, "%%v%d", ov);
    condBrB(g, c, bNotInt, bIntOk);
    startB(g, bIntOk);
    snprintf(c, sizeof c, "%%v%d", rv);
    setTemp(g, 0, VAL_INT, "i64", c);
    jumpB(g, bDone);
    startB(g, bNotInt);
    Op an, bn;
    isNumeric(g, 0, &an);
    isNumeric(g, 1, &bn);
    int nn = id(g);
    ins(g, "%%v%d = and i1 %s, %s", nn, an.s, bn.s);
    snprintf(c, sizeof c, "%%v%d", nn);
    condBrB(g, c, bFlt, bSlow);
    startB(g, bFlt);
    Op xa, xb;
    numPayload(g, 0, &xa);
    numPayload(g, 1, &xb);
    int fr = id(g);
    ins(g, "%%v%d = %s double %s, %s", fr, fop[kind], xa.s, xb.s);
    snprintf(c, sizeof c, "%%v%d", fr);
    setTemp(g, 0, VAL_FLOAT, "double", c);
    jumpB(g, bDone);
    startB(g, bSlow);
    vSlow(g, off, 2);
    jumpB(g, bDone);
    startB(g, bDone);
    resultIsT0(g);
}

static bool vConst(Gen* g, int pos, Value* c) {
    if (!g->e[pos].isConst) return false;
    *c = constOf(g, pos);
    return true;
}

/* an operation whose inline path can never run is the VM call alone */
static void emitSlowOnly(Gen* g, int off, int pops) {
    vSlow(g, off, pops);
    resultIsT0(g);
}

static void emitDiv(Gen* g, int off) {
    vNeed(g, 2);
    vFlushBelow(g, 2);
    Value c;
    if ((vConst(g, 0, &c) && !IS_INT(c) && !IS_FLOAT(c)) ||
        (vConst(g, 1, &c) && (IS_INT(c) ? AS_INT(c) == 0 : !IS_FLOAT(c) || AS_FLOAT(c) == 0.0))) {
        emitSlowOnly(g, off, 2);
        return;
    }
    Op an, bn;
    isNumeric(g, 0, &an);
    isNumeric(g, 1, &bn);
    int both = id(g);
    ins(g, "%%v%d = and i1 %s, %s", both, an.s, bn.s);
    int bNum = newBlock(g), bDiv = newBlock(g), bSlow = newBlock(g), bDone = newBlock(g);
    char cs[24];
    snprintf(cs, sizeof cs, "%%v%d", both);
    condBrB(g, cs, bNum, bSlow);
    startB(g, bNum);
    Op xa, xb;
    numPayload(g, 0, &xa);
    numPayload(g, 1, &xb);
    int nz = id(g);
    ins(g, "%%v%d = fcmp une double %s, 0x0000000000000000", nz, xb.s);
    snprintf(cs, sizeof cs, "%%v%d", nz);
    condBrB(g, cs, bDiv, bSlow);
    startB(g, bDiv);
    int q = id(g);
    ins(g, "%%v%d = fdiv double %s, %s", q, xa.s, xb.s);
    snprintf(cs, sizeof cs, "%%v%d", q);
    setTemp(g, 0, VAL_FLOAT, "double", cs);
    jumpB(g, bDone);
    startB(g, bSlow);
    vSlow(g, off, 2);
    jumpB(g, bDone);
    startB(g, bDone);
    resultIsT0(g);
}

/* // and %: ints with floor semantics; zero, -1 and floats go to the VM */
static void emitFloorOp(Gen* g, int off, bool mod) {
    vNeed(g, 2);
    vFlushBelow(g, 2);
    Value c;
    if ((vConst(g, 0, &c) && !IS_INT(c)) ||
        (vConst(g, 1, &c) && (!IS_INT(c) || AS_INT(c) == 0 || AS_INT(c) == -1))) {
        emitSlowOnly(g, off, 2);
        return;
    }
    Op ai, bi;
    isType(g, 0, VAL_INT, &ai);
    isType(g, 1, VAL_INT, &bi);
    Op x, y;
    int both = id(g);
    ins(g, "%%v%d = and i1 %s, %s", both, ai.s, bi.s);
    int bInts = newBlock(g), bCalc = newBlock(g), bSlow = newBlock(g), bDone = newBlock(g);
    char cs[24];
    snprintf(cs, sizeof cs, "%%v%d", both);
    condBrB(g, cs, bInts, bSlow);
    startB(g, bInts);
    intPayload(g, 0, &x);
    intPayload(g, 1, &y);
    int z = id(g), m1 = id(g), bad = id(g);
    ins(g, "%%v%d = icmp eq i64 %s, 0", z, y.s);
    ins(g, "%%v%d = icmp eq i64 %s, -1", m1, y.s);
    ins(g, "%%v%d = or i1 %%v%d, %%v%d", bad, z, m1);
    snprintf(cs, sizeof cs, "%%v%d", bad);
    condBrB(g, cs, bSlow, bCalc);
    startB(g, bCalc);
    /* q = x / y, m = x % y; if (m != 0 && (m < 0) != (y < 0)) { q--; m += y; } */
    int q = id(g), m = id(g), mnz = id(g), mneg = id(g), yneg = id(g), diff = id(g), adj = id(g);
    ins(g, "%%v%d = sdiv i64 %s, %s", q, x.s, y.s);
    ins(g, "%%v%d = srem i64 %s, %s", m, x.s, y.s);
    ins(g, "%%v%d = icmp ne i64 %%v%d, 0", mnz, m);
    ins(g, "%%v%d = icmp slt i64 %%v%d, 0", mneg, m);
    ins(g, "%%v%d = icmp slt i64 %s, 0", yneg, y.s);
    ins(g, "%%v%d = xor i1 %%v%d, %%v%d", diff, mneg, yneg);
    ins(g, "%%v%d = and i1 %%v%d, %%v%d", adj, mnz, diff);
    int res = id(g);
    if (mod) {
        int madj = id(g);
        ins(g, "%%v%d = add i64 %%v%d, %s", madj, m, y.s);
        ins(g, "%%v%d = select i1 %%v%d, i64 %%v%d, i64 %%v%d", res, adj, madj, m);
    } else {
        int qadj = id(g);
        ins(g, "%%v%d = sub i64 %%v%d, 1", qadj, q);
        ins(g, "%%v%d = select i1 %%v%d, i64 %%v%d, i64 %%v%d", res, adj, qadj, q);
    }
    snprintf(cs, sizeof cs, "%%v%d", res);
    setTemp(g, 0, VAL_INT, "i64", cs);
    jumpB(g, bDone);
    startB(g, bSlow);
    vSlow(g, off, 2);
    jumpB(g, bDone);
    startB(g, bDone);
    resultIsT0(g);
}

static void emitNeg(Gen* g, int off) {
    vNeed(g, 1);
    vFlushBelow(g, 1);
    Value c;
    if (vConst(g, 0, &c) && !IS_FLOAT(c) && (!IS_INT(c) || AS_INT(c) == INT64_MIN)) {
        emitSlowOnly(g, off, 1);
        return;
    }
    Op isInt, isFlt, i, f;
    isType(g, 0, VAL_INT, &isInt);
    int bInt = newBlock(g), bIntOk = newBlock(g), bNotInt = newBlock(g), bFlt = newBlock(g), bSlow = newBlock(g),
        bDone = newBlock(g);
    condBrB(g, isInt.s, bInt, bNotInt);
    startB(g, bInt);
    intPayload(g, 0, &i);
    int mn = id(g);
    ins(g, "%%v%d = icmp eq i64 %s, -9223372036854775808", mn, i.s);
    char cs[24];
    snprintf(cs, sizeof cs, "%%v%d", mn);
    condBrB(g, cs, bSlow, bIntOk);
    startB(g, bIntOk);
    int ng = id(g);
    ins(g, "%%v%d = sub i64 0, %s", ng, i.s);
    snprintf(cs, sizeof cs, "%%v%d", ng);
    setTemp(g, 0, VAL_INT, "i64", cs);
    jumpB(g, bDone);
    startB(g, bNotInt);
    isType(g, 0, VAL_FLOAT, &isFlt);
    condBrB(g, isFlt.s, bFlt, bSlow);
    startB(g, bFlt);
    floatPayload(g, 0, &f);
    int fn = id(g);
    ins(g, "%%v%d = fneg double %s", fn, f.s);
    snprintf(cs, sizeof cs, "%%v%d", fn);
    setTemp(g, 0, VAL_FLOAT, "double", cs);
    jumpB(g, bDone);
    startB(g, bSlow);
    vSlow(g, off, 1);
    jumpB(g, bDone);
    startB(g, bDone);
    resultIsT0(g);
}

/* comparison; with jumpTo >= 0 it is fused with the POP_JUMP_IF_FALSE that follows it */
static void emitCompare(Gen* g, int off, OpCode op, int jumpTo) {
    const char* icmp = op == OP_LT ? "slt" : op == OP_LE ? "sle" : op == OP_GT ? "sgt" : op == OP_GE ? "sge"
                     : op == OP_EQ ? "eq" : "ne";
    const char* fcmp = op == OP_LT ? "olt" : op == OP_LE ? "ole" : op == OP_GT ? "ogt" : op == OP_GE ? "oge"
                     : op == OP_EQ ? "oeq" : "une";
    bool eq = op == OP_EQ || op == OP_NE;
    vNeed(g, 2);
    vFlushBelow(g, 2);
    int bJoin = newBlock(g), bSlow = newBlock(g), bDone = newBlock(g);
    char cs[24];
    Op ai, bi;
    isType(g, 0, VAL_INT, &ai);
    isType(g, 1, VAL_INT, &bi);
    int both = id(g), bInts = newBlock(g), bNext = newBlock(g);
    ins(g, "%%v%d = and i1 %s, %s", both, ai.s, bi.s);
    snprintf(cs, sizeof cs, "%%v%d", both);
    condBrB(g, cs, bInts, bNext);
    startB(g, bInts);
    Op x, y;
    intPayload(g, 0, &x);
    intPayload(g, 1, &y);
    int r = id(g);
    ins(g, "%%v%d = icmp %s i64 %s, %s", r, icmp, x.s, y.s);
    ins(g, "store i1 %%v%d, ptr %%rb", r);
    jumpB(g, bJoin);
    startB(g, bNext);
    if (eq) {
        Op an, bn;
        isNumeric(g, 0, &an);
        isNumeric(g, 1, &bn);
        int nn = id(g), bNum = newBlock(g), bNot = newBlock(g);
        ins(g, "%%v%d = and i1 %s, %s", nn, an.s, bn.s);
        snprintf(cs, sizeof cs, "%%v%d", nn);
        condBrB(g, cs, bNum, bNot);
        startB(g, bNum);
        Op xa, xb;
        numPayload(g, 0, &xa);
        numPayload(g, 1, &xb);
        int fr = id(g);
        ins(g, "%%v%d = fcmp %s double %s, %s", fr, fcmp, xa.s, xb.s);
        ins(g, "store i1 %%v%d, ptr %%rb", fr);
        jumpB(g, bJoin);
        startB(g, bNot);
        Op ab, bb;
        isType(g, 0, VAL_BOOL, &ab);
        isType(g, 1, VAL_BOOL, &bb);
        int bothB = id(g), bBools = newBlock(g), bNot2 = newBlock(g);
        ins(g, "%%v%d = and i1 %s, %s", bothB, ab.s, bb.s);
        snprintf(cs, sizeof cs, "%%v%d", bothB);
        condBrB(g, cs, bBools, bNot2);
        startB(g, bBools);
        Op pa, pb, va, vb;
        entryPtr(g, 0, &pa);
        entryPtr(g, 1, &pb);
        boolPayload(g, pa.s, &va);
        boolPayload(g, pb.s, &vb);
        int na = id(g), nb = id(g), br = id(g);
        ins(g, "%%v%d = icmp ne i8 %s, 0", na, va.s);
        ins(g, "%%v%d = icmp ne i8 %s, 0", nb, vb.s);
        ins(g, "%%v%d = icmp %s i1 %%v%d, %%v%d", br, op == OP_EQ ? "eq" : "ne", na, nb);
        ins(g, "store i1 %%v%d, ptr %%rb", br);
        jumpB(g, bJoin);
        startB(g, bNot2);
        Op an2, bn2;
        isType(g, 0, VAL_NIL, &an2);
        isType(g, 1, VAL_NIL, &bn2);
        int bothN = id(g), bNils = newBlock(g);
        ins(g, "%%v%d = and i1 %s, %s", bothN, an2.s, bn2.s);
        snprintf(cs, sizeof cs, "%%v%d", bothN);
        condBrB(g, cs, bNils, bSlow);
        startB(g, bNils);
        ins(g, "store i1 %s, ptr %%rb", op == OP_EQ ? "true" : "false");
        jumpB(g, bJoin);
    } else {
        Op af, bf;
        isType(g, 0, VAL_FLOAT, &af);
        isType(g, 1, VAL_FLOAT, &bf);
        int bothF = id(g), bFlts = newBlock(g);
        ins(g, "%%v%d = and i1 %s, %s", bothF, af.s, bf.s);
        snprintf(cs, sizeof cs, "%%v%d", bothF);
        condBrB(g, cs, bFlts, bSlow);
        startB(g, bFlts);
        Op xa, xb;
        floatPayload(g, 0, &xa);
        floatPayload(g, 1, &xb);
        int fr = id(g);
        ins(g, "%%v%d = fcmp %s double %s, %s", fr, fcmp, xa.s, xb.s);
        ins(g, "store i1 %%v%d, ptr %%rb", fr);
        jumpB(g, bJoin);
    }
    startB(g, bSlow);
    if (jumpTo >= 0) {
        /* the interpreter compares, the truth of its result decides */
        vStore(g, 2);
        emitExec(g, off);
        int sp = loadSp(g), top = spSlot(g, sp, -1);
        ins(g, "store ptr %%v%d, ptr %%spv", top);
        char tp[24];
        snprintf(tp, sizeof tp, "%%v%d", top);
        Op fz;
        emitFalsey(g, tp, &fz);
        int t = id(g);
        ins(g, "%%v%d = xor i1 %s, true", t, fz.s);
        ins(g, "store i1 %%v%d, ptr %%rb", t);
        jumpB(g, bJoin);
        startB(g, bJoin);
        int rv = id(g), cont = newBlock(g);
        ins(g, "%%v%d = load i1, ptr %%rb", rv);
        char cn[24], target[24];
        snprintf(cs, sizeof cs, "%%v%d", rv);
        snprintf(cn, sizeof cn, "b%d", cont);
        snprintf(target, sizeof target, "L%d", jumpTo);
        condBr(g, cs, cn, target);
        startB(g, cont);
        jumpB(g, bDone);
        startB(g, bDone);
        g->n = 0;
    } else {
        vSlow(g, off, 2);
        jumpB(g, bDone);
        startB(g, bJoin);
        int rv = id(g);
        ins(g, "%%v%d = load i1, ptr %%rb", rv);
        snprintf(cs, sizeof cs, "%%v%d", rv);
        setBool(g, 0, cs);
        jumpB(g, bDone);
        startB(g, bDone);
        resultIsT0(g);
    }
}

/* `is` never calls user code: always inline */
static void emitIs(Gen* g, int jumpTo) {
    vNeed(g, 2);
    if (jumpTo >= 0) vFlushBelow(g, 2);
    int pa = g->n - 2;
    Op a, b;
    entryPtr(g, pa, &a);
    entryPtr(g, pa + 1, &b);
    int ta = loadType(g, a.s), tb = loadType(g, b.s);
    Op pa8, pb8;
    payloadPtr(g, a.s, &pa8);
    payloadPtr(g, b.s, &pb8);
    int ia = id(g), ib = id(g), fa = id(g), fb = id(g);
    ins(g, "%%v%d = load i64, ptr %s", ia, pa8.s);
    ins(g, "%%v%d = load i64, ptr %s", ib, pb8.s);
    ins(g, "%%v%d = load double, ptr %s", fa, pa8.s);
    ins(g, "%%v%d = load double, ptr %s", fb, pb8.s);
    int sameT = id(g), isF = id(g), pi = id(g), pf = id(g), pe = id(g), r = id(g);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %%v%d", sameT, ta, tb);
    ins(g, "%%v%d = icmp eq i32 %%v%d, %d", isF, ta, VAL_FLOAT);
    ins(g, "%%v%d = icmp eq i64 %%v%d, %%v%d", pi, ia, ib);
    ins(g, "%%v%d = fcmp oeq double %%v%d, %%v%d", pf, fa, fb);
    ins(g, "%%v%d = select i1 %%v%d, i1 %%v%d, i1 %%v%d", pe, isF, pf, pi);
    ins(g, "%%v%d = and i1 %%v%d, %%v%d", r, sameT, pe);
    char cs[24];
    snprintf(cs, sizeof cs, "%%v%d", r);
    if (jumpTo >= 0) {
        int cont = newBlock(g);
        char cn[24], target[24];
        snprintf(cn, sizeof cn, "b%d", cont);
        snprintf(target, sizeof target, "L%d", jumpTo);
        condBr(g, cs, cn, target);
        startB(g, cont);
        g->n = 0;
    } else {
        setBool(g, pa, cs);
        g->n = pa + 1;
        g->e[pa].isConst = false;
    }
}

static void vDupEntry(Gen* g, int from) {
    VEntry e = g->e[from];
    int to = vPush(g);
    g->e[to] = e;
    if (!e.isConst) copyTemp(g, from, to);
}

static void intAdd(int** items, int* count, int v) {
    for (int i = 0; i < *count; i++)
        if ((*items)[i] == v) return;
    *items = (int*)realloc(*items, sizeof(int) * (size_t)(*count + 1));
    (*items)[(*count)++] = v;
}

static void emitFunction(StrBuf* out, StrBuf* globals, ObjFunction* f, int index, const uint8_t* target,
                         const int* depth) {
    const uint8_t* code = f->chunk.code;
    int n = f->chunk.count;
    int* handlers = NULL;
    int handlerCount = 0;
    StrBuf body;
    sb_init(&body);
    Gen gen;
    memset(&gen, 0, sizeof gen);
    gen.o = &body;
    gen.globals = globals;
    gen.f = f;
    gen.fn = index;
    gen.open = true;
    Gen* g = &gen;

    bool simpleReturn = true;
    for (int off = 0; off < n; off += native_instrLength(f, off)) {
        if (code[off] == OP_TRY) simpleReturn = false;
        if (code[off] == OP_CLOSURE) {
            int k = (code[off + 1] << 8) | code[off + 2];
            int count = AS_FUNCTION(f->chunk.constants.values[k])->upvalueCount;
            for (int i = 0; i < count; i++)
                if (code[off + 4 + 2 * i]) simpleReturn = false;
        }
    }

    sb_puts(g->o, "start:\n");
    for (int off = 0; off < n;) {
        OpCode op = (OpCode)code[off];
        int next = off + native_instrLength(f, off);
        if (depth && depth[off] < 0) {
            off = next;
            continue;
        }
        if (target[off]) {
            vFlush(g);
            char name[24];
            snprintf(name, sizeof name, "L%d", off);
            startBlock(g, name);
        }
        if ((op == OP_GET_LOCAL || op == OP_SET_LOCAL) && depth && code[off + 1] >= depth[off] - g->n) vFlush(g);
        ins(g, "; %d: %s, line %d", off, native_opName(op), f->chunk.lines[off]);
        char args[160];
        switch (op) {
            case OP_CONSTANT: {
                VEntry e = {true, (code[off + 1] << 8) | code[off + 2]};
                if (g->n == VMAX) vFlush(g);
                g->e[g->n++] = e;
                vTrack(g);
                break;
            }
            case OP_NIL: setTemp(g, vPush(g), VAL_NIL, "i64", "0"); break;
            case OP_TRUE: setTemp(g, vPush(g), VAL_BOOL, "i64", "1"); break;
            case OP_FALSE: setTemp(g, vPush(g), VAL_BOOL, "i64", "0"); break;
            case OP_POP:
                if (g->n > 0) {
                    g->n--;
                } else {
                    int sp = loadSp(g);
                    moveSp(g, sp, -1);
                }
                break;
            case OP_DUP:
                if (g->n + 1 > VMAX) vFlush(g);
                vNeed(g, 1);
                vDupEntry(g, g->n - 1);
                break;
            case OP_DUP2:
                if (g->n + 2 > VMAX) vFlush(g);
                vNeed(g, 2);
                vDupEntry(g, g->n - 2);
                vDupEntry(g, g->n - 2);
                break;
            case OP_SWAP: {
                vNeed(g, 2);
                int a = g->n - 2;
                vMaterialize(g, a);
                vMaterialize(g, a + 1);
                int x = id(g), y = id(g);
                ins(g, "%%v%d = load %%Value, ptr %%t%d", x, a);
                ins(g, "%%v%d = load %%Value, ptr %%t%d", y, a + 1);
                ins(g, "store %%Value %%v%d, ptr %%t%d", y, a);
                ins(g, "store %%Value %%v%d, ptr %%t%d", x, a + 1);
                break;
            }
            case OP_ROT3: {   /* [a b c] -> [b c a] */
                vNeed(g, 3);
                int a = g->n - 3;
                for (int i = 0; i < 3; i++) vMaterialize(g, a + i);
                int x = id(g), y = id(g), z = id(g);
                ins(g, "%%v%d = load %%Value, ptr %%t%d", x, a);
                ins(g, "%%v%d = load %%Value, ptr %%t%d", y, a + 1);
                ins(g, "%%v%d = load %%Value, ptr %%t%d", z, a + 2);
                ins(g, "store %%Value %%v%d, ptr %%t%d", y, a);
                ins(g, "store %%Value %%v%d, ptr %%t%d", z, a + 1);
                ins(g, "store %%Value %%v%d, ptr %%t%d", x, a + 2);
                break;
            }
            case OP_GET_LOCAL: {
                int t = vPush(g), p = id(g);
                ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%slots, i64 %d", p, code[off + 1]);
                char from[24], to[24];
                snprintf(from, sizeof from, "%%v%d", p);
                snprintf(to, sizeof to, "%%t%d", t);
                copyValue(g, from, to);
                break;
            }
            case OP_SET_LOCAL: {
                vNeed(g, 1);
                Op from;
                entryPtr(g, g->n - 1, &from);
                int p = id(g);
                ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%slots, i64 %d", p, code[off + 1]);
                char to[24];
                snprintf(to, sizeof to, "%%v%d", p);
                copyValue(g, from.s, to);
                g->n--;
                break;
            }
            case OP_GET_UPVALUE: {
                int t = vPush(g), fp = apiFn(g, F_GETUPVALUEP);
                ins(g, "call void %%v%d(ptr %%frame, i32 %d, ptr %%scratch)", fp, code[off + 1]);
                char to[24];
                snprintf(to, sizeof to, "%%t%d", t);
                copyValue(g, "%scratch", to);
                break;
            }
            case OP_SET_UPVALUE: {
                vNeed(g, 1);
                Op from;
                entryPtr(g, g->n - 1, &from);
                copyValue(g, from.s, "%scratch");
                int fp = apiFn(g, F_SETUPVALUEP);
                ins(g, "call void %%v%d(ptr %%frame, i32 %d, ptr %%scratch)", fp, code[off + 1]);
                g->n--;
                break;
            }

            case OP_ADD: emitArith(g, off, 0); break;
            case OP_SUB: emitArith(g, off, 1); break;
            case OP_MUL: emitArith(g, off, 2); break;
            case OP_DIV: emitDiv(g, off); break;
            case OP_FLOORDIV: emitFloorOp(g, off, false); break;
            case OP_MOD: emitFloorOp(g, off, true); break;
            case OP_NEG: emitNeg(g, off); break;
            case OP_NOT: {
                vNeed(g, 1);
                int pos = g->n - 1;
                Op p, fz;
                entryPtr(g, pos, &p);
                emitFalsey(g, p.s, &fz);
                setBool(g, pos, fz.s);
                g->e[pos].isConst = false;
                break;
            }
            case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: case OP_IS: {
                int jt = -1;
                if (next < n && code[next] == OP_POP_JUMP_IF_FALSE && !target[next]) {
                    jt = native_jumpTarget(code, next);
                    next += 3;
                }
                if (op == OP_IS) emitIs(g, jt);
                else emitCompare(g, off, op, jt);
                break;
            }

            case OP_JUMP: case OP_LOOP: {
                vFlush(g);
                char name[24];
                snprintf(name, sizeof name, "L%d", native_jumpTarget(code, off));
                jumpTo(g, name);
                break;
            }
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: {
                /* `and` / `or`: the value stays on the stack when jumping */
                vNeed(g, 1);
                vFlushBelow(g, 1);
                Op p, fz;
                entryPtr(g, 0, &p);
                emitFalsey(g, p.s, &fz);
                int bJump = newBlock(g), bCont = newBlock(g);
                if (op == OP_JUMP_IF_FALSE) condBrB(g, fz.s, bJump, bCont);
                else condBrB(g, fz.s, bCont, bJump);
                startB(g, bJump);
                Op p2;
                entryPtr(g, 0, &p2);
                int sp = loadSp(g), slot = spSlot(g, sp, 0);
                char to[24];
                snprintf(to, sizeof to, "%%v%d", slot);
                copyValue(g, p2.s, to);
                moveSp(g, sp, 1);
                char name[24];
                snprintf(name, sizeof name, "L%d", native_jumpTarget(code, off));
                jumpTo(g, name);
                startB(g, bCont);
                break;
            }
            case OP_POP_JUMP_IF_FALSE: {
                vNeed(g, 1);
                vFlushBelow(g, 1);
                Op p, fz;
                entryPtr(g, 0, &p);
                emitFalsey(g, p.s, &fz);
                int bCont = newBlock(g);
                char cn[24], name[24];
                snprintf(cn, sizeof cn, "b%d", bCont);
                snprintf(name, sizeof name, "L%d", native_jumpTarget(code, off));
                condBr(g, fz.s, name, cn);
                startB(g, bCont);
                g->n = 0;
                break;
            }
            case OP_FOR_ITER: {
                vFlush(g);
                publishSp(g);
                int ip = id(g);
                ins(g, "%%v%d = getelementptr inbounds i8, ptr %%code, i64 %d", ip, next);
                ins(g, "store ptr %%v%d, ptr %%ipp", ip);
                int sp = loadSp(g), it = spSlot(g, sp, -1), fp = apiFn(g, F_ITERNEXTP), r = id(g);
                ins(g, "%%v%d = call i32 %%v%d(ptr %%v%d, ptr %%x)", r, fp, it);
                refreshSp(g);
                int neg = id(g), bNotErr = newBlock(g), bDone = newBlock(g), bItem = newBlock(g);
                ins(g, "%%v%d = icmp slt i32 %%v%d, 0", neg, r);
                char cs[24], nn[24];
                snprintf(cs, sizeof cs, "%%v%d", neg);
                snprintf(nn, sizeof nn, "b%d", bNotErr);
                condBr(g, cs, "exc", nn);
                startB(g, bNotErr);
                int zero = id(g);
                ins(g, "%%v%d = icmp eq i32 %%v%d, 0", zero, r);
                snprintf(cs, sizeof cs, "%%v%d", zero);
                condBrB(g, cs, bDone, bItem);
                startB(g, bDone);
                int sp2 = loadSp(g);
                moveSp(g, sp2, -1);
                char name[24];
                snprintf(name, sizeof name, "L%d", native_jumpTarget(code, off));
                jumpTo(g, name);
                startB(g, bItem);
                int t = vPush(g);
                char to[24];
                snprintf(to, sizeof to, "%%t%d", t);
                copyValue(g, "%x", to);
                break;
            }

            /* runtime calls: everything goes to the VM stack first */
            case OP_GET_GLOBAL: {
                vFlush(g);
                int k = (code[off + 1] << 8) | code[off + 2];
                sb_printf(globals, "@gc%d_%d = internal global %%GC { ptr null, ptr null, i32 0, i32 -1 }\n", index, off);
                int name = nameConst(g, k);
                snprintf(args, sizeof args, "ptr %%frame, ptr %%v%d, ptr @gc%d_%d", name, index, off);
                emitRuntime(g, next, F_GETGLOBAL, args);
                break;
            }
            case OP_SET_GLOBAL: {
                vFlush(g);
                int name = nameConst(g, (code[off + 1] << 8) | code[off + 2]);
                snprintf(args, sizeof args, "ptr %%frame, ptr %%v%d", name);
                emitRuntime(g, next, F_SETGLOBAL, args);
                break;
            }
            case OP_GET_ATTR: case OP_SET_ATTR: {
                vFlush(g);
                int name = nameConst(g, (code[off + 1] << 8) | code[off + 2]);
                snprintf(args, sizeof args, "ptr %%v%d", name);
                emitRuntime(g, next, op == OP_GET_ATTR ? F_GETATTR : F_SETATTR, args);
                break;
            }
            case OP_GET_INDEX: vFlush(g); emitRuntime(g, next, F_GETINDEX, ""); break;
            case OP_SET_INDEX: vFlush(g); emitRuntime(g, next, F_SETINDEX, ""); break;
            case OP_CALL:
                vFlush(g);
                snprintf(args, sizeof args, "ptr %%frame, i32 %d", code[off + 1]);
                emitRuntime(g, next, F_CALL, args);
                break;
            case OP_INVOKE: {
                vFlush(g);
                int name = nameConst(g, (code[off + 1] << 8) | code[off + 2]);
                snprintf(args, sizeof args, "ptr %%frame, ptr %%v%d, i32 %d", name, code[off + 3]);
                emitRuntime(g, next, F_INVOKE, args);
                break;
            }
            case OP_RETURN:
                if (simpleReturn) {
                    /* slots[0] = value; *spp = slots + 1; (*frameCount)--; return true */
                    vNeed(g, 1);
                    Op from;
                    entryPtr(g, g->n - 1, &from);
                    copyValue(g, from.s, "%slots");
                    int s1 = id(g);
                    ins(g, "%%v%d = getelementptr inbounds %%Value, ptr %%slots, i64 1", s1);
                    ins(g, "store ptr %%v%d, ptr %%spp", s1);
                    int fcp = id(g), fcpv = id(g), fc = id(g), fc1 = id(g);
                    ins(g, "%%v%d = getelementptr inbounds %%API, ptr %%A, i32 0, i32 %d", fcp, F_FRAMECOUNT);
                    ins(g, "%%v%d = load ptr, ptr %%v%d", fcpv, fcp);
                    ins(g, "%%v%d = load i32, ptr %%v%d", fc, fcpv);
                    ins(g, "%%v%d = sub i32 %%v%d, 1", fc1, fc);
                    ins(g, "store i32 %%v%d, ptr %%v%d", fc1, fcpv);
                    ins(g, "ret i8 1");
                    g->open = false;
                    g->n = 0;
                } else {
                    vFlush(g);
                    publishSp(g);
                    int fp = apiFn(g, F_RET), r = id(g);
                    ins(g, "%%v%d = call i8 %%v%d(ptr %%frame)", r, fp);
                    ins(g, "ret i8 %%v%d", r);
                    g->open = false;
                }
                break;
            case OP_TRY:
                vFlush(g);
                intAdd(&handlers, &handlerCount, native_jumpTarget(code, off));
                emitExec(g, off);
                break;
            default:
                vFlush(g);
                emitExec(g, off);
                break;
        }
        if (!depth) vFlush(g);
        off = next;
    }
    if (g->open) {   /* not reached: every function ends with RETURN */
        ins(g, "ret i8 0");
        g->open = false;
    }

    sb_printf(out, "; %s (line %d)\n", f->name ? f->name->chars : "<module>", n > 0 ? f->chunk.lines[0] : 0);
    sb_printf(out, "define internal i8 @f%d(ptr %%c) {\nentry:\n", index);
    sb_puts(out, "  %A = load ptr, ptr @api\n  %frame = load ptr, ptr %c\n");
    static const char* const fields[] = {"slots", "K", "code", "spp", "ipp"};
    for (int i = 0; i < 5; i++) {
        sb_printf(out, "  %%%s.p = getelementptr inbounds %%Ctx, ptr %%c, i32 0, i32 %d\n", fields[i], i + 1);
        sb_printf(out, "  %%%s = load ptr, ptr %%%s.p\n", fields[i], fields[i]);
    }
    sb_puts(out, "  %spv = alloca ptr\n  %sp0 = load ptr, ptr %spp\n  store ptr %sp0, ptr %spv\n");
    sb_puts(out, "  %rb = alloca i1\n  %fb = alloca i1\n  %x = alloca %Value\n  %scratch = alloca %Value\n");
    for (int i = 0; i < gen.temps; i++) sb_printf(out, "  %%t%d = alloca %%Value\n", i);
    sb_puts(out, "  br label %start\n");
    sb_append(out, body.data ? body.data : "", body.length);
    sb_free(&body);
    sb_puts(out, "exc:\n");
    sb_printf(out, "  %%h.f = getelementptr inbounds %%API, ptr %%A, i32 0, i32 %d\n", F_HANDLE);
    sb_puts(out, "  %h.fn = load ptr, ptr %h.f\n  %h = call i32 %h.fn(ptr %frame)\n");
    sb_puts(out, "  %h.sp = load ptr, ptr %spp\n  store ptr %h.sp, ptr %spv\n");
    sb_puts(out, "  switch i32 %h, label %unhandled [");
    for (int i = 0; i < handlerCount; i++) sb_printf(out, " i32 %d, label %%L%d", handlers[i], handlers[i]);
    sb_puts(out, " ]\nunhandled:\n  ret i8 0\n}\n\n");
    free(handlers);
}

bool llvm_generate(ObjFunction** fns, int count, StrBuf* out) {
    StrBuf funcs, globals;
    sb_init(&funcs);
    sb_init(&globals);
    for (int i = 0; i < count; i++) {
        ObjFunction* f = fns[i];
        if (f->isGenerator) continue;   /* a generator's frame is suspended mid-way: it stays bytecode */
        size_t n = (size_t)(f->chunk.count > 0 ? f->chunk.count : 1);
        uint8_t* start = (uint8_t*)calloc(n, 1);
        uint8_t* target = (uint8_t*)calloc(n, 1);
        int* depth = (int*)malloc(sizeof(int) * n);
        bool ok = native_analyze(f, start, target);
        if (ok) emitFunction(&funcs, &globals, f, i, target, native_analyzeDepth(f, depth) ? depth : NULL);
        free(start);
        free(target);
        free(depth);
        if (!ok) {
            sb_free(&funcs);
            sb_free(&globals);
            return false;
        }
    }
    sb_puts(out, "; generated by `copper build --llvm`; do not edit\n");
    sb_puts(out, "%Value = type { i32, i64 }\n");
    sb_puts(out, "%Ctx = type { ptr, ptr, ptr, ptr, ptr, ptr }\n");
    sb_puts(out, "%GC = type { ptr, ptr, i32, i32 }\n");
    sb_puts(out, "%API = type { i32, i32");
    for (int i = F_EXEC; i < F_COUNT_; i++) sb_puts(out, ", ptr");
    sb_puts(out, " }\n\n@api = internal global ptr null\n");
    sb_puts(out, "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n");
    sb_puts(out, "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n");
    sb_puts(out, "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n\n");
    sb_append(out, globals.data ? globals.data : "", globals.length);
    sb_puts(out, "\n");
    sb_append(out, funcs.data ? funcs.data : "", funcs.length);
    sb_free(&globals);
    sb_free(&funcs);
#ifdef _WIN32
    const char* exportAttr = "dllexport ";
#else
    const char* exportAttr = "";
#endif
    sb_printf(out, "define %si32 @copper_native_init(ptr %%rt, i32 %%count, i32 %%fp, ptr %%out) {\nentry:\n",
              exportAttr);
    sb_puts(out, "  %abi = load i32, ptr %rt\n");
    sb_puts(out, "  %vs.p = getelementptr inbounds %API, ptr %rt, i32 0, i32 1\n  %vs = load i32, ptr %vs.p\n");
    sb_printf(out, "  %%a1 = icmp ne i32 %%abi, %d\n  %%a2 = icmp ne i32 %%vs, %d\n", COPPER_NATIVE_ABI,
              (int)sizeof(Value));
    sb_puts(out, "  %abad = or i1 %a1, %a2\n  br i1 %abad, label %r1, label %c2\nr1:\n  ret i32 1\nc2:\n");
    sb_printf(out, "  %%b1 = icmp ne i32 %%count, %d\n  %%b2 = icmp ne i32 %%fp, %d\n", count,
              (int32_t)native_fingerprint(fns, count));
    sb_puts(out, "  %bbad = or i1 %b1, %b2\n  br i1 %bbad, label %r2, label %ok\nr2:\n  ret i32 2\nok:\n");
    sb_puts(out, "  store ptr %rt, ptr @api\n");
    for (int i = 0; i < count; i++) {
        sb_printf(out, "  %%o%d = getelementptr inbounds ptr, ptr %%out, i64 %d\n", i, i);
        if (fns[i]->isGenerator) sb_printf(out, "  store ptr null, ptr %%o%d\n", i);
        else sb_printf(out, "  store ptr @f%d, ptr %%o%d\n", i, i);
    }
    sb_puts(out, "  ret i32 0\n}\n");
    return true;
}

/* clang compiles the IR: requested, else $CC when it is a clang, else clang and its versioned names */
char* llvm_findCompiler(const char* requested) {
    const char* candidates[12];
    int n = 0;
    if (requested && *requested) {
        candidates[n++] = requested;
    } else {
        const char* env = getenv("CC");
        if (env && strstr(env, "clang") && !strstr(env, "clang-cl")) candidates[n++] = env;
        static const char* const names[] = {"clang", "clang-21", "clang-20", "clang-19", "clang-18",
                                            "clang-17", "clang-16", "clang-15"};
        for (int i = 0; i < 8; i++) candidates[n++] = names[i];
    }
    for (int i = 0; i < n; i++) {
        if (native_compilerWorks(candidates[i])) {
            char* r = (char*)malloc(strlen(candidates[i]) + 1);
            strcpy(r, candidates[i]);
            return r;
        }
    }
    return NULL;
}
