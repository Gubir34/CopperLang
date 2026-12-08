#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler.h"
#include "memory.h"
#include "object.h"
#include "platform.h"
#include "util.h"
#include "vm.h"

VM vm;

/* ------------------------------------------------------------------ */
/* Stack                                                               */
/* ------------------------------------------------------------------ */

static void resetStack(void) {
    vm.stackTop = vm.stack;
    vm.frameCount = 0;
    vm.handlerCount = 0;
    vm.openUpvalues = NULL;
}

void vm_push(Value value) { *vm.stackTop++ = value; }
Value vm_pop(void) { return *--vm.stackTop; }
Value vm_peek(int distance) { return vm.stackTop[-1 - distance]; }

void vm_pushRoot(Value v) {
    if (vm.tempRootCount >= 256) {
        fprintf(stderr, "copper: internal error: temp root overflow\n");
        abort();
    }
    vm.tempRoots[vm.tempRootCount++] = v;
}
void vm_popRoot(void) {
    if (vm.tempRootCount > 0) vm.tempRootCount--;
}

#define push vm_push
#define pop vm_pop
#define peek vm_peek

/* ------------------------------------------------------------------ */
/* Exceptions                                                          */
/* ------------------------------------------------------------------ */

static ObjString* traceKey(void) {
    return copyString("__trace__", 9);
}

static void buildTraceback(StrBuf* sb) {
    int start = vm.frameCount > 40 ? vm.frameCount - 40 : 0;
    if (start > 0) sb_printf(sb, "  ... %d more frames ...\n", start);
    for (int i = start; i < vm.frameCount; i++) {
        CallFrame* f = &vm.frames[i];
        ObjFunction* fn = f->closure->function;
        size_t ins = f->ip - fn->chunk.code;
        if (ins > 0) ins--;
        int line = fn->chunk.count > 0 ? fn->chunk.lines[ins] : 0;
        const char* path = (fn->module && fn->module->path) ? fn->module->path->chars : "<input>";
        sb_printf(sb, "  File \"%s\", line %d, in %s\n", path, line, fn->name ? fn->name->chars : "?");
    }
}

bool vm_raiseValue(Value exc) {
    push(exc);
    if (IS_INSTANCE(exc)) {
        ObjInstance* in = AS_INSTANCE(exc);
        ObjString* key = traceKey();
        push(OBJ_VAL(key));
        Value t;
        if (!tableGetStr(&in->fields, key, &t)) {
            StrBuf sb;
            sb_init(&sb);
            buildTraceback(&sb);
            ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
            push(OBJ_VAL(s));
            tableSetStr(&in->fields, key, OBJ_VAL(s));
            pop();
            sb_free(&sb);
        }
        pop();
    }
    pop();
    vm.exception = exc;
    return false;
}

static ObjInstance* makeException(ObjClass* cls, const char* msg) {
    ObjInstance* in = newInstance(cls);
    push(OBJ_VAL(in));
    ObjString* m = cstr(msg);
    push(OBJ_VAL(m));
    tableSetStr(&in->fields, copyString("message", 7), OBJ_VAL(m));
    pop();
    pop();
    return in;
}

bool vm_raise(ObjClass* cls, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ObjInstance* in = makeException(cls, buf);
    return vm_raiseValue(OBJ_VAL(in));
}

void vm_printException(void) {
    Value exc = vm.exception;
    vm_pushRoot(exc);
    fflush(stdout);
    if (IS_INSTANCE(exc)) {
        ObjInstance* in = AS_INSTANCE(exc);
        Value t;
        fprintf(stderr, "Traceback (most recent call last):\n");
        if (tableGetStr(&in->fields, traceKey(), &t) && IS_STRING(t)) fprintf(stderr, "%s", AS_CSTRING(t));
        vm.exception = NIL_VAL;
        ObjString* s = vm_toString(exc);
        if (s == NULL) s = cstr("<error while printing exception>");
        if (s->length > 0) fprintf(stderr, "%s: %s\n", in->klass->name->chars, s->chars);
        else fprintf(stderr, "%s\n", in->klass->name->chars);
    } else {
        ObjString* s = vm_toString(exc);
        fprintf(stderr, "Error: %s\n", s ? s->chars : "?");
    }
    vm.exception = NIL_VAL;
    vm_popRoot();
}

/* ------------------------------------------------------------------ */
/* Upvalues                                                            */
/* ------------------------------------------------------------------ */

static ObjUpvalue* captureUpvalue(Value* local) {
    ObjUpvalue* prev = NULL;
    ObjUpvalue* u = vm.openUpvalues;
    while (u != NULL && u->location > local) {
        prev = u;
        u = u->next;
    }
    if (u != NULL && u->location == local) return u;
    ObjUpvalue* created = newUpvalue(local);
    created->next = u;
    if (prev == NULL) vm.openUpvalues = created;
    else prev->next = created;
    return created;
}

static void closeUpvalues(Value* last) {
    while (vm.openUpvalues != NULL && vm.openUpvalues->location >= last) {
        ObjUpvalue* u = vm.openUpvalues;
        u->closed = *u->location;
        u->location = &u->closed;
        vm.openUpvalues = u->next;
    }
}

/* ------------------------------------------------------------------ */
/* Calls                                                               */
/* ------------------------------------------------------------------ */

static bool callValue(Value callee, int argc, ObjList* kwnames);
static bool run(int baseFrame, bool step);

static const char* fnName(ObjFunction* f) { return f->name ? f->name->chars : "function"; }

/* defaults, keyword arguments, *rest: kept out of line, its frame is big */
static NOINLINE bool bindArgumentsSlow(ObjClosure* closure, int argc, ObjList* kwnames) {
    ObjFunction* f = closure->function;
    int nkw = kwnames ? kwnames->items.count : 0;
    int npos = argc - nkw;

    Value* args = vm.stackTop - argc;
    if (npos > f->arity && !f->hasRest) {
        return vm_raise(vm.typeError, "%s() takes %d argument%s but %d were given",
                        fnName(f), f->arity, f->arity == 1 ? "" : "s", npos);
    }
    ObjList* rest = NULL;
    if (f->hasRest) {
        rest = newList();
        vm_pushRoot(OBJ_VAL(rest));
        for (int i = f->arity; i < npos; i++) listAppend(rest, args[i]);
    }
    Value slots[MAX_ARGS + 1];
    bool filled[MAX_ARGS + 1];
    for (int i = 0; i < f->arity; i++) filled[i] = false;
    for (int i = 0; i < npos && i < f->arity; i++) {
        slots[i] = args[i];
        filled[i] = true;
    }
    for (int k = 0; k < nkw; k++) {
        ObjString* name = AS_STRING(kwnames->items.values[k]);
        int idx = -1;
        for (int i = 0; i < f->arity; i++) {
            if (f->paramNames[i] == name) { idx = i; break; }
        }
        if (idx < 0) {
            if (rest) vm_popRoot();
            return vm_raise(vm.typeError, "%s() got an unexpected keyword argument '%s'", fnName(f), name->chars);
        }
        if (filled[idx]) {
            if (rest) vm_popRoot();
            return vm_raise(vm.typeError, "%s() got multiple values for argument '%s'", fnName(f), name->chars);
        }
        slots[idx] = args[npos + k];
        filled[idx] = true;
    }
    int firstDefault = f->arity - closure->numDefaults;
    for (int i = 0; i < f->arity; i++) {
        if (filled[i]) continue;
        if (i >= firstDefault) {
            slots[i] = closure->defaults[i - firstDefault];
        } else {
            if (rest) vm_popRoot();
            return vm_raise(vm.typeError, "%s() missing required argument '%s'", fnName(f), f->paramNames[i]->chars);
        }
    }
    vm.stackTop = args;
    for (int i = 0; i < f->arity; i++) push(slots[i]);
    if (rest) {
        push(OBJ_VAL(rest));
        vm_popRoot();
    }
    return true;
}

static inline bool bindArguments(ObjClosure* closure, int argc, ObjList* kwnames) {
    ObjFunction* f = closure->function;
    if ((kwnames == NULL || kwnames->items.count == 0) && argc == f->arity && !f->hasRest) return true;
    return bindArgumentsSlow(closure, argc, kwnames);
}

/* natively compiled functions run on the C stack: it must not overflow before FRAMES_MAX */
static uintptr_t cStackBase;
static size_t cStackLimit;

static inline bool cStackExhausted(void) { return cStackBase - CURRENT_STACK_POS() > cStackLimit; }

static void initStackGuard(void) {
    cStackBase = CURRENT_STACK_POS();
    size_t avail = platform_stackAvailable();
    size_t margin = avail / 8 > ((size_t)256 << 10) ? avail / 8 : ((size_t)256 << 10);
    cStackLimit = avail > 2 * margin ? avail - margin : avail / 2;
}

/* slot (stackTop - argc - 1) already holds the receiver or the closure */
static bool callClosure(ObjClosure* closure, int argc, ObjList* kwnames) {
    if (!bindArguments(closure, argc, kwnames)) return false;
    ObjFunction* f = closure->function;
    int nparams = f->arity + (f->hasRest ? 1 : 0);
    if (vm.frameCount == FRAMES_MAX || vm.stackTop + 300 >= vm.stack + STACK_MAX ||
        (f->nativeCode && cStackExhausted())) {
        return vm_raise(vm.recursionError, "maximum recursion depth exceeded");
    }
    CallFrame* frame = &vm.frames[vm.frameCount++];
    frame->closure = closure;
    frame->ip = f->chunk.code;
    frame->slots = vm.stackTop - nparams - 1;
    if (f->nativeCode) {
        /* compiled function: runs to completion here (its RETURN pops the frame) */
        NativeCtx ctx = {frame, frame->slots, f->chunk.constants.values, f->chunk.code, &vm.stackTop, &frame->ip};
        return ((NativeCodeFn)f->nativeCode)(&ctx);
    }
    return true;
}

static bool callNative(ObjNative* native, Value* calleeSlot, Value* args, int argc, ObjList* kwnames) {
    ObjDict* kw = NULL;
    int nkw = kwnames ? kwnames->items.count : 0;
    if (nkw > 0) {
        kw = newDict();
        vm_pushRoot(OBJ_VAL(kw));
        Value* kv = vm.stackTop - nkw;
        for (int i = 0; i < nkw; i++) tableSet(&kw->table, kwnames->items.values[i], kv[i]);
        vm_popRoot();
        argc -= nkw;
    }
    if ((native->minArgs >= 0 && argc < native->minArgs) || (native->maxArgs >= 0 && argc > native->maxArgs)) {
        if (native->minArgs == native->maxArgs)
            return vm_raise(vm.typeError, "%s() takes %d argument%s (%d given)", native->name,
                            native->minArgs, native->minArgs == 1 ? "" : "s", argc);
        if (native->maxArgs < 0)
            return vm_raise(vm.typeError, "%s() takes at least %d arguments (%d given)", native->name, native->minArgs, argc);
        return vm_raise(vm.typeError, "%s() takes %d to %d arguments (%d given)", native->name,
                        native->minArgs, native->maxArgs, argc);
    }
    ObjDict* savedKw = vm.kwargs;
    vm.kwargs = kw;
    Value result = NIL_VAL;
    bool ok = native->function(argc, args, &result);
    vm.kwargs = savedKw;
    if (!ok) return false;
    vm.stackTop = calleeSlot;
    push(result);
    return true;
}

static bool callValue(Value callee, int argc, ObjList* kwnames) {
    Value* slot = vm.stackTop - argc - 1;
    if (IS_OBJ(callee)) {
        switch (OBJ_TYPE(callee)) {
            case OBJ_CLOSURE: {
                ObjClosure* c = AS_CLOSURE(callee);
                if (c->function->isMethod) {
                    /* unbound method call: Class.method(obj, ...) -> first arg becomes receiver */
                    int nkw = kwnames ? kwnames->items.count : 0;
                    if (argc - nkw < 1)
                        return vm_raise(vm.typeError, "%s() needs an instance as first argument", fnName(c->function));
                    memmove(slot, slot + 1, sizeof(Value) * argc);
                    vm.stackTop--;
                    argc--;
                }
                return callClosure(c, argc, kwnames);
            }
            case OBJ_NATIVE:
                return callNative(AS_NATIVE(callee), slot, slot + 1, argc, kwnames);
            case OBJ_BOUND_METHOD: {
                ObjBoundMethod* b = AS_BOUND_METHOD(callee);
                *slot = b->receiver;
                if (IS_CLOSURE(b->method)) return callClosure(AS_CLOSURE(b->method), argc, kwnames);
                return callNative(AS_NATIVE(b->method), slot, slot, argc + 1, kwnames);
            }
            case OBJ_CLASS: {
                ObjClass* k = AS_CLASS(callee);
                ObjInstance* in = newInstance(k);
                *slot = OBJ_VAL(in);
                bool found;
                Value init = classFindMethod(k, vm.initString, &found);
                if (found) {
                    if (IS_CLOSURE(init)) return callClosure(AS_CLOSURE(init), argc, kwnames);
                    if (IS_NATIVE(init)) {
                        if (!callNative(AS_NATIVE(init), slot, slot, argc + 1, kwnames)) return false;
                        vm.stackTop[-1] = OBJ_VAL(in);
                        return true;
                    }
                }
                if (argc != 0) return vm_raise(vm.typeError, "%s() takes no arguments", k->name->chars);
                return true;
            }
            case OBJ_INSTANCE: {
                ObjInstance* in = AS_INSTANCE(callee);
                bool found;
                Value m = classFindMethod(in->klass, copyString("__call__", 8), &found);
                if (found && IS_CLOSURE(m)) return callClosure(AS_CLOSURE(m), argc, kwnames);
                break;
            }
            default:
                break;
        }
    }
    return vm_raise(vm.typeError, "'%s' object is not callable", valueTypeName(callee));
}

bool vm_call(Value callee, int argc, Value* args, Value* result) {
    Value* savedTop = vm.stackTop;
    int baseFrame = vm.frameCount;
    int savedHandlers = vm.handlerCount;
    ObjDict* savedKw = vm.kwargs;
    if (vm.stackTop + argc + 300 >= vm.stack + STACK_MAX) return vm_raise(vm.recursionError, "stack overflow");
    if (cStackExhausted()) return vm_raise(vm.recursionError, "maximum recursion depth exceeded");
    push(callee);
    for (int i = 0; i < argc; i++) push(args[i]);
    bool ok = callValue(callee, argc, NULL);
    if (ok && vm.frameCount > baseFrame) ok = run(baseFrame, false);
    if (!ok) {
        closeUpvalues(savedTop);
        vm.frameCount = baseFrame;
        vm.stackTop = savedTop;
        vm.handlerCount = savedHandlers;
        vm.kwargs = savedKw;
        return false;
    }
    *result = pop();
    vm.stackTop = savedTop;
    vm.kwargs = savedKw;
    return true;
}

bool vm_callMethod(Value receiver, ObjString* name, int argc, Value* args, Value* result) {
    Value m;
    if (!vm_getAttr(receiver, name, &m)) return false;
    vm_pushRoot(m);
    bool ok = vm_call(m, argc, args, result);
    vm_popRoot();
    return ok;
}

static bool findDunder(Value v, const char* name, Value* method) {
    if (!IS_INSTANCE(v)) return false;
    bool found;
    Value m = classFindMethod(AS_INSTANCE(v)->klass, cstr(name), &found);
    if (!found) return false;
    *method = m;
    return true;
}

/* call instance dunder: method(receiver, args...) */
static bool callDunder(Value receiver, Value method, int argc, Value* args, Value* result) {
    ObjBoundMethod* b = newBoundMethod(receiver, method);
    vm_pushRoot(OBJ_VAL(b));
    bool ok = vm_call(OBJ_VAL(b), argc, args, result);
    vm_popRoot();
    return ok;
}

/* ------------------------------------------------------------------ */
/* Strings / formatting                                                */
/* ------------------------------------------------------------------ */

static void formatFloat(StrBuf* sb, double d) {
    if (isnan(d)) { sb_puts(sb, "nan"); return; }
    if (isinf(d)) { sb_puts(sb, d > 0 ? "inf" : "-inf"); return; }
    char buf[64];
    for (int prec = 15; prec <= 17; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, d);
        if (strtod(buf, NULL) == d) break;
    }
    sb_puts(sb, buf);
    if (strchr(buf, '.') == NULL && strchr(buf, 'e') == NULL && strchr(buf, 'n') == NULL) sb_puts(sb, ".0");
}

static void reprString(StrBuf* sb, ObjString* s) {
    char q = (memchr(s->chars, '\'', s->length) && !memchr(s->chars, '"', s->length)) ? '"' : '\'';
    sb_putc(sb, q);
    for (int i = 0; i < s->length; i++) {
        unsigned char c = (unsigned char)s->chars[i];
        switch (c) {
            case '\n': sb_puts(sb, "\\n"); break;
            case '\t': sb_puts(sb, "\\t"); break;
            case '\r': sb_puts(sb, "\\r"); break;
            case '\\': sb_puts(sb, "\\\\"); break;
            default:
                if (c == (unsigned char)q) { sb_putc(sb, '\\'); sb_putc(sb, q); }
                else if (c < 32 || c == 127) sb_printf(sb, "\\x%02x", c);
                else sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, q);
}

static bool stringify(StrBuf* sb, Value v, bool repr, int depth) {
    if (depth > 64) { sb_puts(sb, "..."); return true; }
    switch (v.type) {
        case VAL_NIL: sb_puts(sb, "nil"); return true;
        case VAL_BOOL: sb_puts(sb, AS_BOOL(v) ? "true" : "false"); return true;
        case VAL_INT: sb_printf(sb, "%lld", (long long)AS_INT(v)); return true;
        case VAL_FLOAT: formatFloat(sb, AS_FLOAT(v)); return true;
        case VAL_OBJ: break;
    }
    switch (OBJ_TYPE(v)) {
        case OBJ_STRING:
            if (repr) reprString(sb, AS_STRING(v));
            else sb_append(sb, AS_CSTRING(v), AS_STRING(v)->length);
            return true;
        case OBJ_LIST: {
            ObjList* l = AS_LIST(v);
            sb_putc(sb, '[');
            for (int i = 0; i < l->items.count; i++) {
                if (i) sb_puts(sb, ", ");
                if (IS_OBJ(l->items.values[i]) && AS_OBJ(l->items.values[i]) == (Obj*)l) sb_puts(sb, "[...]");
                else if (!stringify(sb, l->items.values[i], true, depth + 1)) return false;
            }
            sb_putc(sb, ']');
            return true;
        }
        case OBJ_DICT: {
            Table* t = &AS_DICT(v)->table;
            sb_putc(sb, '{');
            bool first = true;
            for (int i = 0; i < t->entryCount; i++) {
                Entry* e = &t->entries[i];
                if (!e->live) continue;
                if (!first) sb_puts(sb, ", ");
                first = false;
                if (!stringify(sb, e->key, true, depth + 1)) return false;
                sb_puts(sb, ": ");
                if (!stringify(sb, e->value, true, depth + 1)) return false;
            }
            sb_putc(sb, '}');
            return true;
        }
        case OBJ_FUNCTION: sb_printf(sb, "<function %s>", fnName(AS_FUNCTION(v))); return true;
        case OBJ_CLOSURE: sb_printf(sb, "<function %s>", fnName(AS_CLOSURE(v)->function)); return true;
        case OBJ_NATIVE: sb_printf(sb, "<builtin %s>", AS_NATIVE(v)->name); return true;
        case OBJ_BOUND_METHOD: {
            Value m = AS_BOUND_METHOD(v)->method;
            const char* n = IS_CLOSURE(m) ? fnName(AS_CLOSURE(m)->function) : AS_NATIVE(m)->name;
            sb_printf(sb, "<bound method %s>", n);
            return true;
        }
        case OBJ_CLASS: sb_printf(sb, "<class %s>", AS_CLASS(v)->name->chars); return true;
        case OBJ_MODULE: sb_printf(sb, "<module %s>", AS_MODULE(v)->name->chars); return true;
        case OBJ_RANGE: {
            ObjRange* r = AS_RANGE(v);
            if (r->step == 1) sb_printf(sb, "range(%lld, %lld)", (long long)r->start, (long long)r->stop);
            else sb_printf(sb, "range(%lld, %lld, %lld)", (long long)r->start, (long long)r->stop, (long long)r->step);
            return true;
        }
        case OBJ_ITERATOR: sb_puts(sb, "<iterator>"); return true;
        case OBJ_UPVALUE: sb_puts(sb, "<upvalue>"); return true;
        case OBJ_INSTANCE: {
            Value m;
            /* str() prefers __str__, repr() prefers __repr__; each falls back to the other */
            if ((repr && findDunder(v, "__repr__", &m)) || findDunder(v, "__str__", &m) ||
                (!repr && findDunder(v, "__repr__", &m))) {
                Value result;
                if (!callDunder(v, m, 0, NULL, &result)) return false;
                if (!IS_STRING(result)) {
                    vm_raise(vm.typeError, "__str__ must return a string");
                    return false;
                }
                sb_append(sb, AS_CSTRING(result), AS_STRING(result)->length);
                return true;
            }
            sb_printf(sb, "<%s object>", AS_INSTANCE(v)->klass->name->chars);
            return true;
        }
    }
    return true;
}

ObjString* vm_toString(Value v) {
    if (IS_STRING(v)) return AS_STRING(v);
    StrBuf sb;
    sb_init(&sb);
    if (!stringify(&sb, v, false, 0)) {
        sb_free(&sb);
        return NULL;
    }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    return s;
}

ObjString* vm_repr(Value v) {
    StrBuf sb;
    sb_init(&sb);
    if (!stringify(&sb, v, true, 0)) {
        sb_free(&sb);
        return NULL;
    }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    return s;
}

/* Python-style format spec: [[fill]align][sign][0][width][,][.precision][type] */
static ObjString* formatSpec(Value v, ObjString* specStr) {
    const char* s = specStr->chars;
    char fill = ' ', align = 0, sign = '-', type = 0;
    int width = -1, precision = -1;
    bool comma = false;
    int i = 0, n = specStr->length;
    if (n >= 2 && (s[1] == '<' || s[1] == '>' || s[1] == '^')) { fill = s[0]; align = s[1]; i = 2; }
    else if (n >= 1 && (s[0] == '<' || s[0] == '>' || s[0] == '^')) { align = s[0]; i = 1; }
    if (i < n && (s[i] == '+' || s[i] == '-' || s[i] == ' ')) sign = s[i++];
    if (i < n && s[i] == '0') { if (!align) { fill = '0'; align = '='; } i++; }
    if (i < n && s[i] >= '0' && s[i] <= '9') {
        width = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') width = width * 10 + (s[i++] - '0');
    }
    if (i < n && s[i] == ',') { comma = true; i++; }
    if (i < n && s[i] == '.') {
        i++;
        precision = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') precision = precision * 10 + (s[i++] - '0');
    }
    if (i < n) type = s[i++];
    if (i != n) {
        vm_raise(vm.valueError, "invalid format spec '%s'", s);
        return NULL;
    }

    StrBuf body;
    sb_init(&body);
    bool numeric = IS_NUMBER(v) && !IS_BOOL(v);
    if (type == 0 && !numeric) {
        ObjString* str = vm_toString(v);
        if (!str) { sb_free(&body); return NULL; }
        int len = str->length;
        if (precision >= 0 && precision < str->cpLength) len = utf8Offset(str, precision);
        sb_append(&body, str->chars, len);
    } else if (type == 's') {
        ObjString* str = vm_toString(v);
        if (!str) { sb_free(&body); return NULL; }
        sb_append(&body, str->chars, str->length);
    } else {
        if (!numeric) {
            sb_free(&body);
            vm_raise(vm.valueError, "format code '%c' requires a number, got %s", type, valueTypeName(v));
            return NULL;
        }
        char buf[512];
        double d = AS_NUMBER(v);
        bool neg = d < 0 || (IS_FLOAT(v) && signbit(d));
        switch (type) {
            case 'd':
                if (!IS_INT(v)) { d = trunc(d); }
                snprintf(buf, sizeof buf, "%lld", (long long)llabs(IS_INT(v) ? AS_INT(v) : (long long)d));
                break;
            case 'x': case 'X': case 'o': case 'b': {
                long long x = IS_INT(v) ? AS_INT(v) : (long long)d;
                unsigned long long ux = (unsigned long long)llabs(x);
                if (type == 'b') {
                    char tmp[80]; int k = 0;
                    do { tmp[k++] = (char)('0' + (ux & 1)); ux >>= 1; } while (ux);
                    for (int j = 0; j < k; j++) buf[j] = tmp[k - 1 - j];
                    buf[k] = '\0';
                } else {
                    snprintf(buf, sizeof buf, type == 'x' ? "%llx" : type == 'X' ? "%llX" : "%llo", ux);
                }
                break;
            }
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case '%': {
                double a = fabs(d);
                if (type == '%') a *= 100;
                char fmt[16];
                char t = type == '%' ? 'f' : type;
                snprintf(fmt, sizeof fmt, "%%.%d%c", precision < 0 ? 6 : precision, t);
                snprintf(buf, sizeof buf, fmt, a);
                if (type == '%') strncat(buf, "%", sizeof buf - strlen(buf) - 1);
                break;
            }
            case 0: {
                StrBuf tmp;
                sb_init(&tmp);
                if (IS_INT(v)) sb_printf(&tmp, "%lld", (long long)llabs(AS_INT(v)));
                else if (precision >= 0) sb_printf(&tmp, "%.*g", precision, fabs(d));
                else formatFloat(&tmp, fabs(d));
                snprintf(buf, sizeof buf, "%s", tmp.data ? tmp.data : "");
                sb_free(&tmp);
                break;
            }
            default:
                sb_free(&body);
                vm_raise(vm.valueError, "unknown format code '%c'", type);
                return NULL;
        }
        if (comma) {
            char out[700];
            char* dot = strchr(buf, '.');
            int intLen = dot ? (int)(dot - buf) : (int)strlen(buf);
            int o = 0;
            for (int k = 0; k < intLen; k++) {
                if (k > 0 && (intLen - k) % 3 == 0) out[o++] = ',';
                out[o++] = buf[k];
            }
            out[o] = '\0';
            if (dot) strncat(out, dot, sizeof out - strlen(out) - 1);
            size_t n = strlen(out);
            if (n >= sizeof buf) n = sizeof buf - 1;
            memcpy(buf, out, n);
            buf[n] = '\0';
        }
        if (neg && !(d == 0 && !IS_FLOAT(v))) sb_putc(&body, '-');
        else if (sign == '+') sb_putc(&body, '+');
        else if (sign == ' ') sb_putc(&body, ' ');
        sb_puts(&body, buf);
        if (!align) align = '>';
    }
    if (!align) align = '<';

    int cps = utf8Count(body.data ? body.data : "", body.length);
    StrBuf out;
    sb_init(&out);
    if (width > cps) {
        int pad = width - cps;
        if (align == '<') {
            sb_append(&out, body.data, body.length);
            for (int k = 0; k < pad; k++) sb_putc(&out, fill);
        } else if (align == '>') {
            for (int k = 0; k < pad; k++) sb_putc(&out, fill);
            sb_append(&out, body.data, body.length);
        } else if (align == '^') {
            int left = pad / 2;
            for (int k = 0; k < left; k++) sb_putc(&out, fill);
            sb_append(&out, body.data, body.length);
            for (int k = 0; k < pad - left; k++) sb_putc(&out, fill);
        } else { /* '=' : pad after sign */
            int signLen = (body.length > 0 && (body.data[0] == '-' || body.data[0] == '+' || body.data[0] == ' ')) ? 1 : 0;
            sb_append(&out, body.data, signLen);
            for (int k = 0; k < pad; k++) sb_putc(&out, fill);
            sb_append(&out, body.data + signLen, body.length - signLen);
        }
    } else {
        sb_append(&out, body.data ? body.data : "", body.length);
    }
    ObjString* result = copyString(out.data ? out.data : "", out.length);
    sb_free(&body);
    sb_free(&out);
    return result;
}

/* ------------------------------------------------------------------ */
/* Attributes                                                          */
/* ------------------------------------------------------------------ */

static Value bindIfMethod(Value receiver, Value v) {
    if (IS_CLOSURE(v) || IS_NATIVE(v)) return OBJ_VAL(newBoundMethod(receiver, v));
    return v;
}

bool vm_getAttr(Value obj, ObjString* name, Value* out) {
    if (IS_OBJ(obj)) {
        switch (OBJ_TYPE(obj)) {
            case OBJ_INSTANCE: {
                ObjInstance* in = AS_INSTANCE(obj);
                if (tableGetStr(&in->fields, name, out)) return true;
                bool found;
                Value m = classFindMethod(in->klass, name, &found);
                if (found) {
                    if (vm_isProperty(m)) {
                        Value getter = NIL_VAL;
                        tableGetStr(&AS_INSTANCE(m)->fields, vm.fgetString, &getter);
                        if (IS_NIL(getter)) return vm_raise(vm.attrError, "property '%s' has no getter", name->chars);
                        return vm_call(getter, 1, &obj, out);
                    }
                    *out = bindIfMethod(obj, m);
                    return true;
                }
                if (name->length == 9 && memcmp(name->chars, "__class__", 9) == 0) {
                    *out = OBJ_VAL(in->klass);
                    return true;
                }
                return vm_raise(vm.attrError, "'%s' object has no attribute '%s'", in->klass->name->chars, name->chars);
            }
            case OBJ_CLASS: {
                ObjClass* k = AS_CLASS(obj);
                bool found;
                Value m = classFindMethod(k, name, &found);
                if (found) { *out = m; return true; }
                if (strcmp(name->chars, "__name__") == 0) { *out = OBJ_VAL(k->name); return true; }
                if (strcmp(name->chars, "__base__") == 0) {
                    *out = k->superclass ? OBJ_VAL(k->superclass) : NIL_VAL;
                    return true;
                }
                return vm_raise(vm.attrError, "class '%s' has no attribute '%s'", k->name->chars, name->chars);
            }
            case OBJ_MODULE: {
                ObjModule* m = AS_MODULE(obj);
                if (tableGetStr(&m->globals, name, out)) return true;
                if (strcmp(name->chars, "__name__") == 0) { *out = OBJ_VAL(m->name); return true; }
                return vm_raise(vm.attrError, "module '%s' has no attribute '%s'", m->name->chars, name->chars);
            }
            case OBJ_STRING:
                if (tableGetStr(&vm.stringMethods, name, out)) { *out = bindIfMethod(obj, *out); return true; }
                break;
            case OBJ_LIST:
                if (tableGetStr(&vm.listMethods, name, out)) { *out = bindIfMethod(obj, *out); return true; }
                break;
            case OBJ_DICT:
                if (tableGetStr(&vm.dictMethods, name, out)) { *out = bindIfMethod(obj, *out); return true; }
                break;
            case OBJ_RANGE: {
                ObjRange* r = AS_RANGE(obj);
                if (strcmp(name->chars, "start") == 0) { *out = INT_VAL(r->start); return true; }
                if (strcmp(name->chars, "stop") == 0) { *out = INT_VAL(r->stop); return true; }
                if (strcmp(name->chars, "step") == 0) { *out = INT_VAL(r->step); return true; }
                break;
            }
            case OBJ_CLOSURE:
                if (strcmp(name->chars, "__name__") == 0) { *out = OBJ_VAL(AS_CLOSURE(obj)->function->name); return true; }
                break;
            default:
                break;
        }
    }
    return vm_raise(vm.attrError, "'%s' object has no attribute '%s'", valueTypeName(obj), name->chars);
}

bool vm_isProperty(Value v) {
    return IS_INSTANCE(v) && vm.propertyClass != NULL && AS_INSTANCE(v)->klass == vm.propertyClass;
}

void vm_classSetMember(ObjClass* k, ObjString* name, Value value) {
    if (vm_isProperty(value)) k->hasProperties = true;
    tableSetStr(&k->methods, name, value);
}

static bool setAttr(Value obj, ObjString* name, Value value) {
    if (IS_INSTANCE(obj)) {
        ObjInstance* in = AS_INSTANCE(obj);
        if (in->klass->hasProperties) {
            bool found;
            Value m = classFindMethod(in->klass, name, &found);
            if (found && vm_isProperty(m)) {
                Value setter = NIL_VAL;
                tableGetStr(&AS_INSTANCE(m)->fields, vm.fsetString, &setter);
                if (IS_NIL(setter)) return vm_raise(vm.attrError, "property '%s' is read-only", name->chars);
                Value args[2] = {obj, value};
                Value ignored;
                return vm_call(setter, 2, args, &ignored);
            }
        }
        tableSetStr(&in->fields, name, value);
        return true;
    }
    if (IS_CLASS(obj)) {
        vm_classSetMember(AS_CLASS(obj), name, value);
        return true;
    }
    if (IS_MODULE(obj)) {
        tableSetStr(&AS_MODULE(obj)->globals, name, value);
        return true;
    }
    return vm_raise(vm.attrError, "cannot set attribute '%s' on '%s' object", name->chars, valueTypeName(obj));
}

/* ------------------------------------------------------------------ */
/* Arithmetic / comparison                                             */
/* ------------------------------------------------------------------ */

static bool addOverflow(int64_t a, int64_t b, int64_t* r) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return true;
    *r = a + b;
    return false;
}

static bool subOverflow(int64_t a, int64_t b, int64_t* r) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return true;
    *r = a - b;
    return false;
}

static bool mulOverflow(int64_t a, int64_t b, int64_t* r) {
    if (a == 0 || b == 0) { *r = 0; return false; }
    if (a == -1 && b == INT64_MIN) return true;
    if (b == -1 && a == INT64_MIN) return true;
    int64_t x = a * (uint64_t)b;
    if (x / b != a) return true;
    *r = x;
    return false;
}

static const char* opSymbol(uint8_t op) {
    switch (op) {
        case OP_ADD: return "+";
        case OP_SUB: return "-";
        case OP_MUL: return "*";
        case OP_DIV: return "/";
        case OP_FLOORDIV: return "//";
        case OP_MOD: return "%";
        case OP_POW: return "**";
        case OP_BAND: return "&";
        case OP_BOR: return "|";
        case OP_BXOR: return "^";
        case OP_LT: return "<";
        case OP_LE: return "<=";
        case OP_GT: return ">";
        case OP_GE: return ">=";
        default: return "?";
    }
}

static const char* dunderFor(uint8_t op) {
    switch (op) {
        case OP_ADD: return "__add__";
        case OP_SUB: return "__sub__";
        case OP_MUL: return "__mul__";
        case OP_DIV: return "__div__";
        case OP_FLOORDIV: return "__floordiv__";
        case OP_MOD: return "__mod__";
        case OP_POW: return "__pow__";
        case OP_BAND: return "__and__";
        case OP_BOR: return "__or__";
        case OP_BXOR: return "__xor__";
        case OP_LT: return "__lt__";
        case OP_LE: return "__le__";
        case OP_GT: return "__gt__";
        case OP_GE: return "__ge__";
        default: return NULL;
    }
}

static ObjList* repeatList(ObjList* l, int64_t n) {
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int64_t k = 0; k < n; k++)
        for (int i = 0; i < l->items.count; i++) listAppend(r, l->items.values[i]);
    vm_popRoot();
    return r;
}

static ObjString* repeatString(ObjString* s, int64_t n) {
    if (n <= 0 || s->length == 0) return copyString("", 0);
    size_t total = (size_t)s->length * (size_t)n;
    if (total > 0x7fffffff) return NULL;
    char* buf = (char*)malloc(total + 1);
    for (int64_t k = 0; k < n; k++) memcpy(buf + k * s->length, s->chars, s->length);
    buf[total] = '\0';
    return takeString(buf, (int)total);
}

static double floorMod(double a, double b) {
    double m = fmod(a, b);
    if (m != 0 && ((m < 0) != (b < 0))) m += b;
    return m;
}

static bool intPow(int64_t base, int64_t exp, Value* out) {
    int64_t result = 1;
    int64_t b = base;
    int64_t e = exp;
    while (e > 0) {
        if (e & 1) {
            if (mulOverflow(result, b, &result)) { *out = FLOAT_VAL(pow((double)base, (double)exp)); return true; }
        }
        e >>= 1;
        if (e > 0 && mulOverflow(b, b, &b)) { *out = FLOAT_VAL(pow((double)base, (double)exp)); return true; }
    }
    *out = INT_VAL(result);
    return true;
}

static bool binaryOp(uint8_t op, Value a, Value b, Value* out) {
    if (IS_INT(a) && IS_INT(b)) {
        int64_t x = AS_INT(a), y = AS_INT(b), r;
        switch (op) {
            case OP_ADD: if (addOverflow(x, y, &r)) *out = FLOAT_VAL((double)x + (double)y); else *out = INT_VAL(r); return true;
            case OP_SUB: if (subOverflow(x, y, &r)) *out = FLOAT_VAL((double)x - (double)y); else *out = INT_VAL(r); return true;
            case OP_MUL: if (mulOverflow(x, y, &r)) *out = FLOAT_VAL((double)x * (double)y); else *out = INT_VAL(r); return true;
            case OP_DIV:
                if (y == 0) return vm_raise(vm.zeroDivError, "division by zero");
                *out = FLOAT_VAL((double)x / (double)y);
                return true;
            case OP_FLOORDIV: {
                if (y == 0) return vm_raise(vm.zeroDivError, "integer division by zero");
                if (x == INT64_MIN && y == -1) { *out = FLOAT_VAL(-(double)x); return true; }
                int64_t q = x / y;
                if ((x % y != 0) && ((x < 0) != (y < 0))) q--;
                *out = INT_VAL(q);
                return true;
            }
            case OP_MOD: {
                if (y == 0) return vm_raise(vm.zeroDivError, "integer modulo by zero");
                if (y == -1) { *out = INT_VAL(0); return true; }
                int64_t m = x % y;
                if (m != 0 && ((m < 0) != (y < 0))) m += y;
                *out = INT_VAL(m);
                return true;
            }
            case OP_POW:
                if (y < 0) { *out = FLOAT_VAL(pow((double)x, (double)y)); return true; }
                return intPow(x, y, out);
            case OP_BAND: *out = INT_VAL(x & y); return true;
            case OP_BOR: *out = INT_VAL(x | y); return true;
            case OP_BXOR: *out = INT_VAL(x ^ y); return true;
        }
    }
    if (IS_NUMBER(a) && IS_NUMBER(b)) {
        double x = AS_NUMBER(a), y = AS_NUMBER(b);
        switch (op) {
            case OP_ADD: *out = FLOAT_VAL(x + y); return true;
            case OP_SUB: *out = FLOAT_VAL(x - y); return true;
            case OP_MUL: *out = FLOAT_VAL(x * y); return true;
            case OP_DIV:
                if (y == 0) return vm_raise(vm.zeroDivError, "float division by zero");
                *out = FLOAT_VAL(x / y);
                return true;
            case OP_FLOORDIV:
                if (y == 0) return vm_raise(vm.zeroDivError, "float floor division by zero");
                *out = FLOAT_VAL(floor(x / y));
                return true;
            case OP_MOD:
                if (y == 0) return vm_raise(vm.zeroDivError, "float modulo by zero");
                *out = FLOAT_VAL(floorMod(x, y));
                return true;
            case OP_POW: *out = FLOAT_VAL(pow(x, y)); return true;
            default: break;
        }
    }
    if (op == OP_ADD) {
        if (IS_STRING(a) && IS_STRING(b)) {
            ObjString* x = AS_STRING(a);
            ObjString* y = AS_STRING(b);
            int len = x->length + y->length;
            char* buf = (char*)malloc(len + 1);
            memcpy(buf, x->chars, x->length);
            memcpy(buf + x->length, y->chars, y->length);
            buf[len] = '\0';
            *out = OBJ_VAL(takeString(buf, len));
            return true;
        }
        if (IS_LIST(a) && IS_LIST(b)) {
            ObjList* r = newList();
            vm_pushRoot(OBJ_VAL(r));
            for (int i = 0; i < AS_LIST(a)->items.count; i++) listAppend(r, AS_LIST(a)->items.values[i]);
            for (int i = 0; i < AS_LIST(b)->items.count; i++) listAppend(r, AS_LIST(b)->items.values[i]);
            vm_popRoot();
            *out = OBJ_VAL(r);
            return true;
        }
    }
    if (op == OP_MUL) {
        Value seq = a, cnt = b;
        if (IS_INT(a)) { seq = b; cnt = a; }
        if (IS_INT(cnt) && IS_STRING(seq)) {
            ObjString* s = repeatString(AS_STRING(seq), AS_INT(cnt));
            if (!s) return vm_raise(vm.valueError, "repeated string is too large");
            *out = OBJ_VAL(s);
            return true;
        }
        if (IS_INT(cnt) && IS_LIST(seq)) {
            *out = OBJ_VAL(repeatList(AS_LIST(seq), AS_INT(cnt)));
            return true;
        }
    }
    if (op == OP_BOR && IS_DICT(a) && IS_DICT(b)) {
        ObjDict* d = newDict();
        vm_pushRoot(OBJ_VAL(d));
        tableAddAll(&AS_DICT(a)->table, &d->table);
        tableAddAll(&AS_DICT(b)->table, &d->table);
        vm_popRoot();
        *out = OBJ_VAL(d);
        return true;
    }
    Value m;
    const char* dn = dunderFor(op);
    if (dn && findDunder(a, dn, &m)) return callDunder(a, m, 1, &b, out);
    if (dn && op == OP_ADD && findDunder(b, "__radd__", &m)) return callDunder(b, m, 1, &a, out);
    if (dn && op == OP_MUL && findDunder(b, "__rmul__", &m)) return callDunder(b, m, 1, &a, out);
    return vm_raise(vm.typeError, "unsupported operand types for %s: '%s' and '%s'", opSymbol(op),
                    valueTypeName(a), valueTypeName(b));
}

bool vm_compare(Value a, Value b, int* out) {
    if (IS_NUMBER(a) && IS_NUMBER(b)) {
        if (IS_INT(a) && IS_INT(b)) *out = AS_INT(a) < AS_INT(b) ? -1 : AS_INT(a) > AS_INT(b) ? 1 : 0;
        else {
            double x = AS_NUMBER(a), y = AS_NUMBER(b);
            *out = x < y ? -1 : x > y ? 1 : 0;
        }
        return true;
    }
    if (IS_BOOL(a) && IS_BOOL(b)) { *out = (int)AS_BOOL(a) - (int)AS_BOOL(b); return true; }
    if (IS_STRING(a) && IS_STRING(b)) {
        ObjString* x = AS_STRING(a);
        ObjString* y = AS_STRING(b);
        int n = x->length < y->length ? x->length : y->length;
        int c = memcmp(x->chars, y->chars, n);
        if (c == 0) c = x->length - y->length;
        *out = c < 0 ? -1 : c > 0 ? 1 : 0;
        return true;
    }
    if (IS_LIST(a) && IS_LIST(b)) {
        ObjList* x = AS_LIST(a);
        ObjList* y = AS_LIST(b);
        int n = x->items.count < y->items.count ? x->items.count : y->items.count;
        for (int i = 0; i < n; i++) {
            bool eq;
            if (!vm_equals(x->items.values[i], y->items.values[i], &eq)) return false;
            if (!eq) return vm_compare(x->items.values[i], y->items.values[i], out);
        }
        *out = x->items.count < y->items.count ? -1 : x->items.count > y->items.count ? 1 : 0;
        return true;
    }
    Value m;
    if (findDunder(a, "__lt__", &m)) {
        Value r;
        if (!callDunder(a, m, 1, &b, &r)) return false;
        if (!isFalsey(r)) { *out = -1; return true; }
        if (!callDunder(b, m, 1, &a, &r)) return false;
        *out = isFalsey(r) ? 0 : 1;
        return true;
    }
    return vm_raise(vm.typeError, "cannot compare '%s' and '%s'", valueTypeName(a), valueTypeName(b));
}

bool vm_equals(Value a, Value b, bool* out) {
    Value m;
    if (IS_INSTANCE(a) && findDunder(a, "__eq__", &m)) {
        Value r;
        if (!callDunder(a, m, 1, &b, &r)) return false;
        *out = !isFalsey(r);
        return true;
    }
    if (IS_LIST(a) && IS_LIST(b)) {
        ObjList* x = AS_LIST(a);
        ObjList* y = AS_LIST(b);
        if (x->items.count != y->items.count) { *out = false; return true; }
        for (int i = 0; i < x->items.count; i++) {
            bool eq;
            if (!vm_equals(x->items.values[i], y->items.values[i], &eq)) return false;
            if (!eq) { *out = false; return true; }
        }
        *out = true;
        return true;
    }
    *out = valuesEqual(a, b);
    return true;
}

static bool compareOp(uint8_t op, Value a, Value b, Value* out) {
    Value m;
    const char* dn = dunderFor(op);
    if (IS_INSTANCE(a) && findDunder(a, dn, &m)) {
        Value r;
        if (!callDunder(a, m, 1, &b, &r)) return false;
        *out = BOOL_VAL(!isFalsey(r));
        return true;
    }
    int c;
    if (!vm_compare(a, b, &c)) {
        /* nicer error message */
        if (IS_INSTANCE(vm.exception) && AS_INSTANCE(vm.exception)->klass == vm.typeError && !IS_INSTANCE(a)) {
            return vm_raise(vm.typeError, "'%s' not supported between '%s' and '%s'", opSymbol(op),
                            valueTypeName(a), valueTypeName(b));
        }
        return false;
    }
    if ((IS_FLOAT(a) && isnan(AS_FLOAT(a))) || (IS_FLOAT(b) && isnan(AS_FLOAT(b)))) {
        *out = BOOL_VAL(false);
        return true;
    }
    switch (op) {
        case OP_LT: *out = BOOL_VAL(c < 0); break;
        case OP_LE: *out = BOOL_VAL(c <= 0); break;
        case OP_GT: *out = BOOL_VAL(c > 0); break;
        default: *out = BOOL_VAL(c >= 0); break;
    }
    return true;
}

static bool containsOp(Value item, Value container, bool* out) {
    if (IS_OBJ(container)) {
        switch (OBJ_TYPE(container)) {
            case OBJ_LIST: {
                ObjList* l = AS_LIST(container);
                for (int i = 0; i < l->items.count; i++) {
                    bool eq;
                    if (!vm_equals(l->items.values[i], item, &eq)) return false;
                    if (eq) { *out = true; return true; }
                }
                *out = false;
                return true;
            }
            case OBJ_STRING: {
                if (!IS_STRING(item))
                    return vm_raise(vm.typeError, "'in <string>' requires string as left operand, not %s", valueTypeName(item));
                ObjString* h = AS_STRING(container);
                ObjString* n = AS_STRING(item);
                if (n->length == 0) { *out = true; return true; }
                *out = false;
                for (int i = 0; i + n->length <= h->length; i++) {
                    if (memcmp(h->chars + i, n->chars, n->length) == 0) { *out = true; break; }
                }
                return true;
            }
            case OBJ_DICT: {
                if (!isHashable(item)) { *out = false; return true; }
                Value dummy;
                *out = tableGet(&AS_DICT(container)->table, item, &dummy);
                return true;
            }
            case OBJ_RANGE: {
                ObjRange* r = AS_RANGE(container);
                if (!IS_INT(item)) { *out = false; return true; }
                int64_t v = AS_INT(item);
                if (r->step > 0) *out = v >= r->start && v < r->stop && (v - r->start) % r->step == 0;
                else *out = v <= r->start && v > r->stop && (r->start - v) % (-r->step) == 0;
                return true;
            }
            case OBJ_INSTANCE: {
                Value m;
                if (findDunder(container, "__contains__", &m)) {
                    Value r;
                    if (!callDunder(container, m, 1, &item, &r)) return false;
                    *out = !isFalsey(r);
                    return true;
                }
                break;
            }
            default: break;
        }
    }
    return vm_raise(vm.typeError, "argument of type '%s' is not iterable", valueTypeName(container));
}

/* ------------------------------------------------------------------ */
/* Indexing                                                            */
/* ------------------------------------------------------------------ */

static bool normIndex(Value idx, int64_t len, int64_t* out, const char* what) {
    if (!IS_INT(idx)) {
        if (IS_BOOL(idx)) { *out = AS_BOOL(idx); return true; }
        return vm_raise(vm.typeError, "%s indices must be integers, not %s", what, valueTypeName(idx));
    }
    int64_t i = AS_INT(idx);
    if (i < 0) i += len;
    if (i < 0 || i >= len) return vm_raise(vm.indexError, "%s index out of range", what);
    *out = i;
    return true;
}

static ObjString* charAt(ObjString* s, int64_t cp) {
    int off = utf8Offset(s, cp);
    int c;
    int n = utf8Decode(s->chars + off, s->length - off, &c);
    return copyString(s->chars + off, n);
}

static bool getIndex(Value obj, Value idx, Value* out) {
    if (IS_OBJ(obj)) {
        switch (OBJ_TYPE(obj)) {
            case OBJ_LIST: {
                int64_t i;
                ObjList* l = AS_LIST(obj);
                if (!normIndex(idx, l->items.count, &i, "list")) return false;
                *out = l->items.values[i];
                return true;
            }
            case OBJ_STRING: {
                int64_t i;
                ObjString* s = AS_STRING(obj);
                if (!normIndex(idx, s->cpLength, &i, "string")) return false;
                *out = OBJ_VAL(charAt(s, i));
                return true;
            }
            case OBJ_DICT: {
                if (!isHashable(idx)) return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(idx));
                if (tableGet(&AS_DICT(obj)->table, idx, out)) return true;
                ObjString* r = vm_repr(idx);
                return vm_raise(vm.keyError, "%s", r ? r->chars : "?");
            }
            case OBJ_RANGE: {
                ObjRange* r = AS_RANGE(obj);
                int64_t i;
                if (!normIndex(idx, rangeLength(r), &i, "range")) return false;
                *out = INT_VAL(r->start + i * r->step);
                return true;
            }
            case OBJ_INSTANCE: {
                Value m;
                if (findDunder(obj, "__getitem__", &m)) return callDunder(obj, m, 1, &idx, out);
                break;
            }
            default: break;
        }
    }
    return vm_raise(vm.typeError, "'%s' object is not subscriptable", valueTypeName(obj));
}

static bool setIndex(Value obj, Value idx, Value value) {
    if (IS_LIST(obj)) {
        int64_t i;
        ObjList* l = AS_LIST(obj);
        if (!normIndex(idx, l->items.count, &i, "list")) return false;
        l->items.values[i] = value;
        return true;
    }
    if (IS_DICT(obj)) {
        if (!isHashable(idx)) return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(idx));
        tableSet(&AS_DICT(obj)->table, idx, value);
        return true;
    }
    if (IS_INSTANCE(obj)) {
        Value m;
        if (findDunder(obj, "__setitem__", &m)) {
            Value args[2] = {idx, value};
            Value r;
            return callDunder(obj, m, 2, args, &r);
        }
    }
    return vm_raise(vm.typeError, "'%s' object does not support item assignment", valueTypeName(obj));
}

static bool delIndex(Value obj, Value idx) {
    if (IS_LIST(obj)) {
        int64_t i;
        ObjList* l = AS_LIST(obj);
        if (!normIndex(idx, l->items.count, &i, "list")) return false;
        memmove(&l->items.values[i], &l->items.values[i + 1], sizeof(Value) * (l->items.count - i - 1));
        l->items.count--;
        return true;
    }
    if (IS_DICT(obj)) {
        if (!isHashable(idx) || !tableDelete(&AS_DICT(obj)->table, idx)) {
            ObjString* r = vm_repr(idx);
            return vm_raise(vm.keyError, "%s", r ? r->chars : "?");
        }
        return true;
    }
    return vm_raise(vm.typeError, "'%s' object does not support item deletion", valueTypeName(obj));
}

static bool sliceIndices(Value vstart, Value vstop, Value vstep, int64_t len,
                         int64_t* start, int64_t* stop, int64_t* step) {
    *step = 1;
    if (!IS_NIL(vstep)) {
        if (!IS_INT(vstep)) return vm_raise(vm.typeError, "slice step must be an integer");
        *step = AS_INT(vstep);
        if (*step == 0) return vm_raise(vm.valueError, "slice step cannot be zero");
    }
    int64_t defStart = *step > 0 ? 0 : len - 1;
    int64_t defStop = *step > 0 ? len : -1;
    if (IS_NIL(vstart)) *start = defStart;
    else if (!IS_INT(vstart)) return vm_raise(vm.typeError, "slice indices must be integers");
    else {
        *start = AS_INT(vstart);
        if (*start < 0) *start += len;
        if (*step > 0) { if (*start < 0) *start = 0; if (*start > len) *start = len; }
        else { if (*start < -1) *start = -1; if (*start >= len) *start = len - 1; }
    }
    if (IS_NIL(vstop)) *stop = defStop;
    else if (!IS_INT(vstop)) return vm_raise(vm.typeError, "slice indices must be integers");
    else {
        *stop = AS_INT(vstop);
        if (*stop < 0) *stop += len;
        if (*step > 0) { if (*stop < 0) *stop = 0; if (*stop > len) *stop = len; }
        else { if (*stop < -1) *stop = -1; if (*stop >= len) *stop = len - 1; }
    }
    return true;
}

static bool sliceOp(Value obj, Value a, Value b, Value c, Value* out) {
    int64_t start, stop, step;
    if (IS_LIST(obj)) {
        ObjList* l = AS_LIST(obj);
        if (!sliceIndices(a, b, c, l->items.count, &start, &stop, &step)) return false;
        ObjList* r = newList();
        vm_pushRoot(OBJ_VAL(r));
        for (int64_t i = start; step > 0 ? i < stop : i > stop; i += step) listAppend(r, l->items.values[i]);
        vm_popRoot();
        *out = OBJ_VAL(r);
        return true;
    }
    if (IS_STRING(obj)) {
        ObjString* s = AS_STRING(obj);
        if (!sliceIndices(a, b, c, s->cpLength, &start, &stop, &step)) return false;
        if (step == 1) {
            if (stop <= start) { *out = OBJ_VAL(copyString("", 0)); return true; }
            int o1 = utf8Offset(s, start), o2 = utf8Offset(s, stop);
            *out = OBJ_VAL(copyString(s->chars + o1, o2 - o1));
            return true;
        }
        StrBuf sb;
        sb_init(&sb);
        for (int64_t i = start; step > 0 ? i < stop : i > stop; i += step) {
            int off = utf8Offset(s, i);
            int cp;
            int n = utf8Decode(s->chars + off, s->length - off, &cp);
            sb_append(&sb, s->chars + off, n);
        }
        *out = OBJ_VAL(copyString(sb.data ? sb.data : "", sb.length));
        sb_free(&sb);
        return true;
    }
    if (IS_RANGE(obj)) {
        ObjRange* r = AS_RANGE(obj);
        if (!sliceIndices(a, b, c, rangeLength(r), &start, &stop, &step)) return false;
        *out = OBJ_VAL(newRange(r->start + start * r->step, r->start + stop * r->step, r->step * step));
        return true;
    }
    return vm_raise(vm.typeError, "'%s' object cannot be sliced", valueTypeName(obj));
}

/* ------------------------------------------------------------------ */
/* Iteration                                                           */
/* ------------------------------------------------------------------ */

static bool getIterator(Value v, Value* out) {
    if (IS_OBJ(v)) {
        switch (OBJ_TYPE(v)) {
            case OBJ_LIST:
            case OBJ_STRING:
            case OBJ_DICT:
            case OBJ_RANGE:
                *out = OBJ_VAL(newIterator(v));
                return true;
            case OBJ_ITERATOR:
                *out = v;
                return true;
            case OBJ_INSTANCE: {
                Value m;
                if (findDunder(v, "__iter__", &m)) {
                    Value r;
                    if (!callDunder(v, m, 0, NULL, &r)) return false;
                    if (IS_INSTANCE(r)) {
                        Value n;
                        if (!findDunder(r, "__next__", &n))
                            return vm_raise(vm.typeError, "__iter__ returned an object without __next__");
                        *out = OBJ_VAL(newIterator(r));
                        return true;
                    }
                    return getIterator(r, out);
                }
                if (findDunder(v, "__next__", &m)) {
                    *out = OBJ_VAL(newIterator(v));
                    return true;
                }
                break;
            }
            default: break;
        }
    }
    return vm_raise(vm.typeError, "'%s' object is not iterable", valueTypeName(v));
}

/* returns 1 = value produced, 0 = exhausted, -1 = error */
static int iterNext(ObjIterator* it, Value* out) {
    Value src = it->source;
    switch (OBJ_TYPE(src)) {
        case OBJ_LIST: {
            ObjList* l = AS_LIST(src);
            if (it->index >= l->items.count) return 0;
            *out = l->items.values[it->index++];
            return 1;
        }
        case OBJ_STRING: {
            ObjString* s = AS_STRING(src);
            if (it->index >= s->length) return 0;
            int cp;
            int n = utf8Decode(s->chars + it->index, s->length - (int)it->index, &cp);
            *out = OBJ_VAL(copyString(s->chars + it->index, n));
            it->index += n;
            return 1;
        }
        case OBJ_DICT: {
            Table* t = &AS_DICT(src)->table;
            while (it->index < t->entryCount && !t->entries[it->index].live) it->index++;
            if (it->index >= t->entryCount) return 0;
            *out = t->entries[it->index++].key;
            return 1;
        }
        case OBJ_RANGE: {
            ObjRange* r = AS_RANGE(src);
            if (it->index >= r->length) return 0;
            *out = INT_VAL((int64_t)((uint64_t)r->start + (uint64_t)it->index * (uint64_t)r->step));
            it->index++;
            return 1;
        }
        case OBJ_INSTANCE: {
            Value m;
            if (!findDunder(src, "__next__", &m)) return 0;
            if (!callDunder(src, m, 0, NULL, out)) {
                if (IS_INSTANCE(vm.exception) && classIsSubclass(AS_INSTANCE(vm.exception)->klass, vm.stopIteration)) {
                    vm.exception = NIL_VAL;
                    return 0;
                }
                return -1;
            }
            return 1;
        }
        default:
            return 0;
    }
}

bool vm_iterToList(Value iterable, ObjList** out) {
    if (IS_LIST(iterable)) {
        *out = AS_LIST(iterable);
        return true;
    }
    Value itv;
    if (!getIterator(iterable, &itv)) return false;
    vm_pushRoot(itv);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (;;) {
        Value v;
        int r = iterNext(AS_ITERATOR(itv), &v);
        if (r < 0) { vm_popRoot(); vm_popRoot(); return false; }
        if (r == 0) break;
        listAppend(l, v);
    }
    vm_popRoot();
    vm_popRoot();
    *out = l;
    return true;
}

/* ------------------------------------------------------------------ */
/* Modules                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char* name;
    NativeModuleInit init;
} NativeModuleEntry;

static NativeModuleEntry nativeModules[64];
static int nativeModuleCount = 0;

void registerNativeModule(const char* name, NativeModuleInit init) {
    if (nativeModuleCount < 64) {
        nativeModules[nativeModuleCount].name = name;
        nativeModules[nativeModuleCount].init = init;
        nativeModuleCount++;
    }
}

static void bindModule(ObjFunction* fn, ObjModule* module) {
    fn->module = module;
    for (int i = 0; i < fn->chunk.constants.count; i++) {
        Value v = fn->chunk.constants.values[i];
        if (IS_FUNCTION(v)) bindModule(AS_FUNCTION(v), module);
    }
}

static bool runModuleFunction(ObjFunction* fn, ObjModule* module) {
    bindModule(fn, module);
    push(OBJ_VAL(fn));
    ObjClosure* c = newClosure(fn);
    pop();
    Value result;
    vm_pushRoot(OBJ_VAL(c));
    bool ok = vm_call(OBJ_VAL(c), 0, NULL, &result);
    vm_popRoot();
    return ok;
}

bool vm_runSourceInModule(const char* source, const char* path, ObjModule* module) {
    vm_pushRoot(OBJ_VAL(module));
    ObjFunction* fn = compile(source, path, module, false);
    if (fn == NULL) {
        vm_popRoot();
        return vm_raise(vm.importError, "internal module '%s' failed to compile", path);
    }
    bool ok = runModuleFunction(fn, module);
    vm_popRoot();
    return ok;
}

ObjModule* vm_import(ObjString* name) {
    Value cached;
    if (tableGetStr(&vm.modules, name, &cached)) return AS_MODULE(cached);

    for (int i = 0; i < nativeModuleCount; i++) {
        if (strcmp(nativeModules[i].name, name->chars) == 0) {
            ObjModule* m = nativeModules[i].init();
            if (m == NULL) return NULL;
            push(OBJ_VAL(m));
            tableSetStr(&vm.modules, name, OBJ_VAL(m));
            pop();
            return m;
        }
    }

    Value bundled;
    if (tableGetStr(&vm.bundled, name, &bundled)) {
        ObjModule* m = newModule(name, name);
        push(OBJ_VAL(m));
        tableSetStr(&vm.modules, name, OBJ_VAL(m));
        tableSetStr(&m->globals, copyString("__name__", 8), OBJ_VAL(name));
        bool ok = runModuleFunction(AS_FUNCTION(bundled), m);
        pop();
        if (!ok) {
            tableDelete(&vm.modules, OBJ_VAL(name));
            return NULL;
        }
        return m;
    }

    /* file module: a.b -> a/b.cppr */
    char rel[1024];
    int n = 0;
    for (int i = 0; i < name->length && n < 1000; i++) rel[n++] = name->chars[i] == '.' ? PATH_SEP : name->chars[i];
    rel[n] = '\0';
    strcat(rel, COPPER_EXT);

    const char* dirs[4];
    int nd = 0;
    if (vm.mainDir) dirs[nd++] = vm.mainDir;
    dirs[nd++] = ".";
    const char* envPath = getenv("COPPER_PATH");
    if (envPath) dirs[nd++] = envPath;

    for (int d = 0; d < nd; d++) {
        char full[2048];
        snprintf(full, sizeof full, "%s%c%s", dirs[d], PATH_SEP, rel);
        char* source = platform_readFile(full, NULL);
        if (!source) continue;
        ObjModule* m = newModule(name, cstr(full));
        push(OBJ_VAL(m));
        tableSetStr(&vm.modules, name, OBJ_VAL(m));
        tableSetStr(&m->globals, copyString("__name__", 8), OBJ_VAL(name));
        ObjFunction* fn = compile(source, m->path->chars, m, false);
        free(source);
        if (fn == NULL) {
            pop();
            tableDelete(&vm.modules, OBJ_VAL(name));
            vm_raise(vm.importError, "syntax error in module '%s'", name->chars);
            return NULL;
        }
        bool ok = runModuleFunction(fn, m);
        pop();
        if (!ok) {
            tableDelete(&vm.modules, OBJ_VAL(name));
            return NULL;
        }
        return m;
    }
    vm_raise(vm.importError, "no module named '%s'", name->chars);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Interpreter loop                                                    */
/* ------------------------------------------------------------------ */

static void popHandlersOfFrame(int frameCount) {
    while (vm.handlerCount > 0 && vm.handlers[vm.handlerCount - 1].frameCount >= frameCount) vm.handlerCount--;
}

static ObjClass* findOwnerClass(void) {
    for (int i = vm.frameCount - 1; i >= 0; i--) {
        ObjClass* k = vm.frames[i].closure->function->ownerClass;
        if (k) return k;
    }
    return NULL;
}

/* receiver.name(args...): [receiver args] -> [result] (or a new frame for a closure) */
static bool invokeOp(ObjString* name, int argc) {
    Value receiver = peek(argc);
    Value* slot = vm.stackTop - argc - 1;
    if (IS_INSTANCE(receiver)) {
        ObjInstance* in = AS_INSTANCE(receiver);
        Value v;
        if (tableGetStr(&in->fields, name, &v)) {
            *slot = v;
            return callValue(v, argc, NULL);
        }
        bool found;
        Value m = classFindMethod(in->klass, name, &found);
        if (!found)
            return vm_raise(vm.attrError, "'%s' object has no attribute '%s'", in->klass->name->chars, name->chars);
        if (IS_CLOSURE(m)) return callClosure(AS_CLOSURE(m), argc, NULL);
        if (IS_NATIVE(m)) return callNative(AS_NATIVE(m), slot, slot, argc + 1, NULL);
        *slot = m;
        return callValue(m, argc, NULL);
    }
    Table* methods = NULL;
    if (IS_STRING(receiver)) methods = &vm.stringMethods;
    else if (IS_LIST(receiver)) methods = &vm.listMethods;
    else if (IS_DICT(receiver)) methods = &vm.dictMethods;
    Value m;
    if (methods && tableGetStr(methods, name, &m)) return callNative(AS_NATIVE(m), slot, slot, argc + 1, NULL);
    Value v;
    if (!vm_getAttr(receiver, name, &v)) return false;
    *slot = v;
    return callValue(v, argc, NULL);
}

/* step: execute the single instruction at frame->ip and return (used by native code);
   exceptions are then left to the caller instead of searching for handlers */
static bool run(int baseFrame, bool step) {
    CallFrame* frame = &vm.frames[vm.frameCount - 1];

#define READ_BYTE() (*frame->ip++)
#define READ_SHORT() (frame->ip += 2, (uint16_t)((frame->ip[-2] << 8) | frame->ip[-1]))
#define READ_CONSTANT() (frame->closure->function->chunk.constants.values[READ_SHORT()])
#define READ_STRING() AS_STRING(READ_CONSTANT())
#define THROW() goto exception

    for (;;) {
        uint8_t instruction = READ_BYTE();
        switch (instruction) {
            case OP_CONSTANT: push(READ_CONSTANT()); break;
            case OP_NIL: push(NIL_VAL); break;
            case OP_TRUE: push(BOOL_VAL(true)); break;
            case OP_FALSE: push(BOOL_VAL(false)); break;
            case OP_POP: pop(); break;
            case OP_DUP: push(peek(0)); break;
            case OP_DUP2: { Value a = peek(1), b = peek(0); push(a); push(b); break; }
            case OP_SWAP: { Value a = vm.stackTop[-1]; vm.stackTop[-1] = vm.stackTop[-2]; vm.stackTop[-2] = a; break; }
            case OP_ROT3: {
                Value a = vm.stackTop[-3];
                vm.stackTop[-3] = vm.stackTop[-2];
                vm.stackTop[-2] = vm.stackTop[-1];
                vm.stackTop[-1] = a;
                break;
            }
            case OP_GET_LOCAL: push(frame->slots[READ_BYTE()]); break;
            case OP_SET_LOCAL: frame->slots[READ_BYTE()] = pop(); break;
            case OP_GET_GLOBAL: {
                ObjString* name = READ_STRING();
                Value v;
                if (tableGetStr(&frame->closure->function->module->globals, name, &v) ||
                    tableGetStr(&vm.builtins, name, &v)) {
                    push(v);
                    break;
                }
                vm_raise(vm.nameError, "name '%s' is not defined", name->chars);
                THROW();
            }
            case OP_SET_GLOBAL: {
                ObjString* name = READ_STRING();
                tableSetStr(&frame->closure->function->module->globals, name, peek(0));
                pop();
                break;
            }
            case OP_GET_UPVALUE: push(*frame->closure->upvalues[READ_BYTE()]->location); break;
            case OP_SET_UPVALUE: *frame->closure->upvalues[READ_BYTE()]->location = pop(); break;

            case OP_GET_ATTR: {
                ObjString* name = READ_STRING();
                Value v;
                if (!vm_getAttr(peek(0), name, &v)) THROW();
                vm.stackTop[-1] = v;
                break;
            }
            case OP_SET_ATTR: {
                ObjString* name = READ_STRING();
                if (!setAttr(peek(1), name, peek(0))) THROW();
                vm.stackTop -= 2;
                break;
            }
            case OP_GET_INDEX: {
                Value v;
                if (!getIndex(peek(1), peek(0), &v)) THROW();
                vm.stackTop -= 2;
                push(v);
                break;
            }
            case OP_SET_INDEX: {
                if (!setIndex(peek(2), peek(1), peek(0))) THROW();
                vm.stackTop -= 3;
                break;
            }
            case OP_DEL_INDEX: {
                if (!delIndex(peek(1), peek(0))) THROW();
                vm.stackTop -= 2;
                break;
            }
            case OP_SLICE: {
                Value v;
                if (!sliceOp(peek(3), peek(2), peek(1), peek(0), &v)) THROW();
                vm.stackTop -= 4;
                push(v);
                break;
            }
            case OP_GET_SUPER: {
                ObjString* name = READ_STRING();
                ObjClass* owner = findOwnerClass();
                if (owner == NULL || owner->superclass == NULL) {
                    vm_raise(vm.typeError, "super(): no parent class");
                    THROW();
                }
                bool found;
                Value m = classFindMethod(owner->superclass, name, &found);
                if (!found) {
                    vm_raise(vm.attrError, "'super' object has no attribute '%s'", name->chars);
                    THROW();
                }
                Value bound = bindIfMethod(peek(0), m);
                vm.stackTop[-1] = bound;
                break;
            }

            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_FLOORDIV:
            case OP_MOD: case OP_POW: case OP_BAND: case OP_BOR: case OP_BXOR: {
                Value b = peek(0), a = peek(1);
                if (IS_INT(a) && IS_INT(b)) {
                    int64_t r;
                    if (instruction == OP_ADD && !addOverflow(AS_INT(a), AS_INT(b), &r)) {
                        vm.stackTop--;
                        vm.stackTop[-1] = INT_VAL(r);
                        break;
                    }
                    if (instruction == OP_SUB && !subOverflow(AS_INT(a), AS_INT(b), &r)) {
                        vm.stackTop--;
                        vm.stackTop[-1] = INT_VAL(r);
                        break;
                    }
                }
                Value out;
                if (!binaryOp(instruction, a, b, &out)) THROW();
                vm.stackTop -= 2;
                push(out);
                break;
            }
            case OP_NEG: {
                Value a = peek(0);
                if (IS_INT(a)) {
                    if (AS_INT(a) == INT64_MIN) vm.stackTop[-1] = FLOAT_VAL(-(double)AS_INT(a));
                    else vm.stackTop[-1] = INT_VAL(-AS_INT(a));
                } else if (IS_FLOAT(a)) {
                    vm.stackTop[-1] = FLOAT_VAL(-AS_FLOAT(a));
                } else {
                    Value m, r;
                    if (findDunder(a, "__neg__", &m)) {
                        if (!callDunder(a, m, 0, NULL, &r)) THROW();
                        vm.stackTop[-1] = r;
                        break;
                    }
                    vm_raise(vm.typeError, "bad operand type for unary -: '%s'", valueTypeName(a));
                    THROW();
                }
                break;
            }
            case OP_BNOT: {
                Value a = peek(0);
                if (!IS_INT(a)) {
                    vm_raise(vm.typeError, "bad operand type for unary ~: '%s'", valueTypeName(a));
                    THROW();
                }
                vm.stackTop[-1] = INT_VAL(~AS_INT(a));
                break;
            }
            case OP_NOT: vm.stackTop[-1] = BOOL_VAL(isFalsey(peek(0))); break;
            case OP_EQ: case OP_NE: {
                Value b = peek(0), a = peek(1);
                bool eq;
                if (!IS_OBJ(a) && !IS_OBJ(b)) eq = valuesEqual(a, b);
                else if (!vm_equals(a, b, &eq)) THROW();
                vm.stackTop -= 2;
                push(BOOL_VAL(instruction == OP_EQ ? eq : !eq));
                break;
            }
            case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                Value b = peek(0), a = peek(1);
                Value out;
                if (IS_INT(a) && IS_INT(b)) {
                    int64_t x = AS_INT(a), y = AS_INT(b);
                    bool r = instruction == OP_LT ? x < y : instruction == OP_LE ? x <= y : instruction == OP_GT ? x > y : x >= y;
                    out = BOOL_VAL(r);
                } else if (!compareOp(instruction, a, b, &out)) {
                    THROW();
                }
                vm.stackTop -= 2;
                push(out);
                break;
            }
            case OP_IN: {
                bool r;
                if (!containsOp(peek(1), peek(0), &r)) THROW();
                vm.stackTop -= 2;
                push(BOOL_VAL(r));
                break;
            }
            case OP_IS: {
                Value b = pop(), a = pop();
                push(BOOL_VAL(valuesIdentical(a, b)));
                break;
            }

            case OP_JUMP: { uint16_t off = READ_SHORT(); frame->ip += off; break; }
            case OP_JUMP_IF_FALSE: { uint16_t off = READ_SHORT(); if (isFalsey(peek(0))) frame->ip += off; break; }
            case OP_JUMP_IF_TRUE: { uint16_t off = READ_SHORT(); if (!isFalsey(peek(0))) frame->ip += off; break; }
            case OP_POP_JUMP_IF_FALSE: { uint16_t off = READ_SHORT(); if (isFalsey(pop())) frame->ip += off; break; }
            case OP_LOOP: { uint16_t off = READ_SHORT(); frame->ip -= off; break; }

            case OP_CALL: {
                int argc = READ_BYTE();
                if (!callValue(peek(argc), argc, NULL)) THROW();
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }
            case OP_CALL_KW: {
                int argc = READ_BYTE();
                ObjList* kw = AS_LIST(READ_CONSTANT());
                if (!callValue(peek(argc), argc, kw)) THROW();
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }
            case OP_INVOKE: {
                ObjString* name = READ_STRING();
                int argc = READ_BYTE();
                if (!invokeOp(name, argc)) THROW();
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }
            case OP_CLOSURE: {
                ObjFunction* fn = AS_FUNCTION(READ_CONSTANT());
                int nd = READ_BYTE();
                ObjClosure* c = newClosure(fn);
                push(OBJ_VAL(c));
                if (nd > 0) {
                    c->defaults = ALLOCATE(Value, nd);
                    c->numDefaults = nd;
                    for (int i = 0; i < nd; i++) c->defaults[i] = vm.stackTop[-1 - nd + i];
                }
                for (int i = 0; i < c->upvalueCount; i++) {
                    uint8_t isLocal = READ_BYTE();
                    uint8_t index = READ_BYTE();
                    if (isLocal) c->upvalues[i] = captureUpvalue(frame->slots + index);
                    else c->upvalues[i] = frame->closure->upvalues[index];
                }
                vm.stackTop -= nd + 1;
                push(OBJ_VAL(c));
                break;
            }
            case OP_RETURN: {
                Value result = pop();
                closeUpvalues(frame->slots);
                popHandlersOfFrame(vm.frameCount);
                vm.frameCount--;
                vm.stackTop = frame->slots;
                push(result);
                if (vm.frameCount == baseFrame || step) return true;
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }

            case OP_CLASS: push(OBJ_VAL(newClass(READ_STRING()))); break;
            case OP_INHERIT: {
                Value super = peek(0);
                if (!IS_CLASS(super)) {
                    vm_raise(vm.typeError, "base class must be a class, not %s", valueTypeName(super));
                    THROW();
                }
                AS_CLASS(peek(1))->superclass = AS_CLASS(super);
                if (AS_CLASS(super)->hasProperties) AS_CLASS(peek(1))->hasProperties = true;
                pop();
                break;
            }
            case OP_METHOD: {
                ObjString* name = READ_STRING();
                Value v = peek(0);
                ObjClass* k = AS_CLASS(peek(1));
                if (IS_CLOSURE(v) && AS_CLOSURE(v)->function->ownerClass == NULL)
                    AS_CLOSURE(v)->function->ownerClass = k;
                if (vm_isProperty(v)) {
                    /* let property accessors use super() */
                    Table* pf = &AS_INSTANCE(v)->fields;
                    Value acc;
                    if (tableGetStr(pf, vm.fgetString, &acc) && IS_CLOSURE(acc) && AS_CLOSURE(acc)->function->ownerClass == NULL)
                        AS_CLOSURE(acc)->function->ownerClass = k;
                    if (tableGetStr(pf, vm.fsetString, &acc) && IS_CLOSURE(acc) && AS_CLOSURE(acc)->function->ownerClass == NULL)
                        AS_CLOSURE(acc)->function->ownerClass = k;
                }
                vm_classSetMember(k, name, v);
                pop();
                break;
            }

            case OP_BUILD_LIST: {
                int n = READ_SHORT();
                ObjList* l = newList();
                push(OBJ_VAL(l));
                for (int i = 0; i < n; i++) writeValueArray(&l->items, vm.stackTop[-1 - n + i]);
                vm.stackTop -= n + 1;
                push(OBJ_VAL(l));
                break;
            }
            case OP_BUILD_DICT: {
                int n = READ_SHORT();
                ObjDict* d = newDict();
                push(OBJ_VAL(d));
                for (int i = 0; i < n; i++) {
                    Value k = vm.stackTop[-1 - 2 * n + 2 * i];
                    Value v = vm.stackTop[-1 - 2 * n + 2 * i + 1];
                    if (!isHashable(k)) {
                        vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(k));
                        THROW();
                    }
                    tableSet(&d->table, k, v);
                }
                vm.stackTop -= 2 * n + 1;
                push(OBJ_VAL(d));
                break;
            }
            case OP_LIST_EXTEND: {
                ObjList* items;
                if (!vm_iterToList(peek(0), &items)) THROW();
                vm_pushRoot(OBJ_VAL(items));
                ObjList* l = AS_LIST(peek(1));
                for (int i = 0; i < items->items.count; i++) writeValueArray(&l->items, items->items.values[i]);
                vm_popRoot();
                pop();
                break;
            }
            case OP_CALL_SPREAD: {
                ObjList* argList = AS_LIST(peek(0));
                int argc = argList->items.count;
                if (argc > MAX_ARGS) {
                    vm_raise(vm.typeError, "too many arguments (%d)", argc);
                    THROW();
                }
                if (vm.stackTop + argc + 300 >= vm.stack + STACK_MAX) {
                    vm_raise(vm.recursionError, "stack overflow");
                    THROW();
                }
                pop();   /* the list stays reachable until its items are on the stack: no allocation below */
                for (int i = 0; i < argc; i++) push(argList->items.values[i]);
                if (!callValue(peek(argc), argc, NULL)) THROW();
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }
            case OP_LIST_APPEND: {
                int depth = READ_BYTE();
                Value v = peek(0);
                ObjList* l = AS_LIST(peek(depth + 1));
                writeValueArray(&l->items, v);
                pop();
                break;
            }
            case OP_DICT_SET: {
                int depth = READ_BYTE();
                Value v = peek(0), k = peek(1);
                if (!isHashable(k)) {
                    vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(k));
                    THROW();
                }
                tableSet(&AS_DICT(peek(depth + 2))->table, k, v);
                vm.stackTop -= 2;
                break;
            }
            case OP_GET_ITER: {
                Value it;
                if (!getIterator(peek(0), &it)) THROW();
                vm.stackTop[-1] = it;
                break;
            }
            case OP_FOR_ITER: {
                uint16_t off = READ_SHORT();
                Value v;
                int r = iterNext(AS_ITERATOR(peek(0)), &v);
                if (r < 0) THROW();
                if (r == 0) {
                    pop();
                    frame->ip += off;
                } else {
                    push(v);
                }
                break;
            }
            case OP_UNPACK: {
                int n = READ_BYTE();
                Value v = peek(0);
                ObjList* l;
                if (!vm_iterToList(v, &l)) THROW();
                if (l->items.count != n) {
                    if (l->items.count > n) vm_raise(vm.valueError, "too many values to unpack (expected %d)", n);
                    else vm_raise(vm.valueError, "not enough values to unpack (expected %d, got %d)", n, l->items.count);
                    THROW();
                }
                pop();   /* l stays reachable until its items are on the stack: no allocation below */
                for (int i = n - 1; i >= 0; i--) push(l->items.values[i]);
                break;
            }

            case OP_IMPORT: {
                ObjString* name = READ_STRING();
                ObjModule* m = vm_import(name);
                if (m == NULL) THROW();
                push(OBJ_VAL(m));
                frame = &vm.frames[vm.frameCount - 1];
                break;
            }
            case OP_IMPORT_FROM: {
                ObjString* name = READ_STRING();
                ObjModule* m = AS_MODULE(peek(0));
                Value v;
                if (!tableGetStr(&m->globals, name, &v)) {
                    vm_raise(vm.importError, "cannot import name '%s' from '%s'", name->chars, m->name->chars);
                    THROW();
                }
                push(v);
                break;
            }
            case OP_IMPORT_STAR: {
                ObjModule* m = AS_MODULE(peek(0));
                Table* dst = &frame->closure->function->module->globals;
                for (int i = 0; i < m->globals.entryCount; i++) {
                    Entry* e = &m->globals.entries[i];
                    if (!e->live) continue;
                    if (IS_STRING(e->key) && AS_STRING(e->key)->chars[0] == '_') continue;
                    tableSet(dst, e->key, e->value);
                }
                pop();
                break;
            }

            case OP_TRY: {
                uint16_t off = READ_SHORT();
                if (vm.handlerCount == HANDLERS_MAX) {
                    vm_raise(vm.recursionError, "too many nested try blocks");
                    THROW();
                }
                Handler* h = &vm.handlers[vm.handlerCount++];
                h->frameCount = vm.frameCount;
                h->ip = frame->ip + off;
                h->stackTop = vm.stackTop;
                break;
            }
            case OP_END_TRY:
                if (vm.handlerCount > 0) vm.handlerCount--;
                break;
            case OP_RAISE: {
                Value v = pop();
                if (IS_NIL(v)) {
                    if (IS_NIL(vm.exception)) {
                        vm_raise(vm.errorClass, "no active exception to re-raise");
                        THROW();
                    }
                    THROW();
                }
                if (IS_CLASS(v)) {
                    Value inst;
                    if (!vm_call(v, 0, NULL, &inst)) THROW();
                    v = inst;
                }
                if (IS_STRING(v)) {
                    vm_raise(vm.errorClass, "%s", AS_CSTRING(v));
                    THROW();
                }
                if (!IS_INSTANCE(v) || !classIsSubclass(AS_INSTANCE(v)->klass, vm.errorClass)) {
                    vm_raise(vm.typeError, "exceptions must derive from Error (got %s)", valueTypeName(v));
                    THROW();
                }
                vm_raiseValue(v);
                THROW();
            }
            case OP_EXC_MATCH: {
                Value type = pop();
                Value exc = peek(0);
                bool m = false;
                if (IS_INSTANCE(exc)) {
                    if (IS_CLASS(type)) {
                        m = classIsSubclass(AS_INSTANCE(exc)->klass, AS_CLASS(type));
                    } else if (IS_LIST(type)) {
                        ObjList* l = AS_LIST(type);
                        for (int i = 0; i < l->items.count; i++)
                            if (IS_CLASS(l->items.values[i]) && classIsSubclass(AS_INSTANCE(exc)->klass, AS_CLASS(l->items.values[i]))) m = true;
                    } else {
                        vm_raise(vm.typeError, "except clause needs a class, not %s", valueTypeName(type));
                        THROW();
                    }
                }
                push(BOOL_VAL(m));
                break;
            }

            case OP_FORMAT: {
                uint16_t idx = READ_SHORT();
                Value v = peek(0);
                ObjString* s;
                if (idx == 0xFFFF) {
                    s = vm_toString(v);
                } else {
                    ObjString* spec = AS_STRING(frame->closure->function->chunk.constants.values[idx]);
                    if (spec->length == 2 && spec->chars[0] == '!' && spec->chars[1] == 'r') s = vm_repr(v);
                    else s = formatSpec(v, spec);
                }
                if (s == NULL) THROW();
                vm.stackTop[-1] = OBJ_VAL(s);
                break;
            }
            case OP_BUILD_STRING: {
                int n = READ_SHORT();
                StrBuf sb;
                sb_init(&sb);
                for (int i = 0; i < n; i++) {
                    Value v = vm.stackTop[-n + i];
                    if (IS_STRING(v)) sb_append(&sb, AS_CSTRING(v), AS_STRING(v)->length);
                }
                ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
                sb_free(&sb);
                vm.stackTop -= n;
                push(OBJ_VAL(s));
                break;
            }
            case OP_PRINT_EXPR: {
                Value v = peek(0);
                if (!IS_NIL(v)) {
                    ObjString* s = vm_repr(v);
                    if (s == NULL) THROW();
                    printf("%s\n", s->chars);
                }
                pop();
                break;
            }
            default:
                vm_raise(vm.errorClass, "internal error: bad opcode %d", instruction);
                THROW();
        }
        if (step) return true;
        continue;

    exception:
        if (step) return false;
        if (vm.handlerCount > 0 && vm.handlers[vm.handlerCount - 1].frameCount > baseFrame) {
            Handler h = vm.handlers[--vm.handlerCount];
            closeUpvalues(h.stackTop);
            vm.frameCount = h.frameCount;
            vm.stackTop = h.stackTop;
            frame = &vm.frames[vm.frameCount - 1];
            frame->ip = h.ip;
            push(vm.exception);
            continue;
        }
        return false;
    }

#undef READ_BYTE
#undef READ_SHORT
#undef READ_CONSTANT
#undef READ_STRING
#undef THROW
}

/* ------------------------------------------------------------------ */
/* Runtime interface for natively compiled code (copper build --native) */
/* ------------------------------------------------------------------ */

/* after a call pushed interpreted frames: runs them to completion */
static bool finishCall(int base, int savedHandlers) {
    bool ok = run(base, false);
    if (!ok) {
        if (vm.frameCount > base) vm.frameCount = base;
        if (vm.handlerCount > savedHandlers) vm.handlerCount = savedHandlers;
    }
    return ok;
}

/* executes the instruction at ip in the native function's frame (and whatever it calls) */
static bool nativeExec(void* framep, uint8_t* ip) {
    CallFrame* frame = (CallFrame*)framep;
    frame->ip = ip;
    int base = vm.frameCount;
    int savedHandlers = vm.handlerCount;
    if (!run(base, true)) {
        if (vm.frameCount > base) vm.frameCount = base;
        if (vm.handlerCount > savedHandlers) vm.handlerCount = savedHandlers;
        return false;
    }
    return vm.frameCount > base ? finishCall(base, savedHandlers) : true;
}

/* after an exception: if this frame has a handler, unwinds to it and returns the bytecode
   offset to continue at; -1 when the exception leaves the function */
static int nativeHandle(void* framep) {
    CallFrame* frame = (CallFrame*)framep;
    int myCount = (int)(frame - vm.frames) + 1;
    if (vm.frameCount > myCount) vm.frameCount = myCount;
    while (vm.handlerCount > 0 && vm.handlers[vm.handlerCount - 1].frameCount > myCount) vm.handlerCount--;
    if (vm.handlerCount > 0 && vm.handlers[vm.handlerCount - 1].frameCount == myCount) {
        Handler h = vm.handlers[--vm.handlerCount];
        closeUpvalues(h.stackTop);
        vm.stackTop = h.stackTop;
        push(vm.exception);
        return (int)(h.ip - frame->closure->function->chunk.code);
    }
    return -1;
}

static bool nativeFalsey(Value v) { return isFalsey(v); }

static int nativeIterNext(Value iter, Value* out) { return iterNext(AS_ITERATOR(iter), out); }

/* direct versions of frequent instructions: they skip the interpreter loop. The generated code
   keeps vm.stackTop and frame->ip current before calling them. */
static NOINLINE bool nativeCallSlow(int argc) {
    int base = vm.frameCount;
    int savedHandlers = vm.handlerCount;
    if (!callValue(peek(argc), argc, NULL)) return false;
    return vm.frameCount > base ? finishCall(base, savedHandlers) : true;
}

static bool nativeCall(void* framep, int argc) {
    (void)framep;
    Value callee = vm.stackTop[-1 - argc];
    if (IS_CLOSURE(callee)) {
        /* compiled function called with exactly its parameters: straight in */
        ObjClosure* cl = AS_CLOSURE(callee);
        ObjFunction* f = cl->function;
        if (f->nativeCode && argc == f->arity && !f->hasRest && !f->isMethod && vm.frameCount < FRAMES_MAX &&
            vm.stackTop + 300 < vm.stack + STACK_MAX && !cStackExhausted()) {
            CallFrame* frame = &vm.frames[vm.frameCount++];
            frame->closure = cl;
            frame->ip = f->chunk.code;
            frame->slots = vm.stackTop - argc - 1;
            NativeCtx ctx = {frame, frame->slots, f->chunk.constants.values, f->chunk.code, &vm.stackTop, &frame->ip};
            return ((NativeCodeFn)f->nativeCode)(&ctx);
        }
    }
    return nativeCallSlow(argc);
}

static bool nativeInvoke(void* framep, void* name, int argc) {
    (void)framep;
    int base = vm.frameCount;
    int savedHandlers = vm.handlerCount;
    if (!invokeOp((ObjString*)name, argc)) return false;
    return vm.frameCount > base ? finishCall(base, savedHandlers) : true;
}

static bool nativeReturn(void* framep) {
    CallFrame* frame = (CallFrame*)framep;
    Value result = pop();
    closeUpvalues(frame->slots);
    popHandlersOfFrame(vm.frameCount);
    vm.frameCount--;
    vm.stackTop = frame->slots;
    push(result);
    return true;
}

static NOINLINE bool nativeGetGlobalSlow(Table* globals, ObjString* name, GlobalCache* cache) {
    int i = tableFindStr(globals, name);
    if (i >= 0) {
        cache->table = globals;
        cache->index = i;
        push(globals->entries[i].value);
        return true;
    }
    i = tableFindStr(&vm.builtins, name);
    if (i >= 0) {
        cache->table = &vm.builtins;
        cache->globals = globals;
        cache->version = globals->version;
        cache->index = i;
        push(vm.builtins.entries[i].value);
        return true;
    }
    return vm_raise(vm.nameError, "name '%s' is not defined", name->chars);
}

/* a cached entry is used only if it is still the live entry of this very name, and a builtin
   only while the module has not gained or lost a global since */
static bool nativeGetGlobal(void* framep, void* namep, GlobalCache* cache) {
    Table* globals = &((CallFrame*)framep)->closure->function->module->globals;
    Table* t = (Table*)cache->table;
    if (t == globals || (t == &vm.builtins && cache->globals == globals && cache->version == globals->version)) {
        int32_t i = cache->index;
        if (i < t->entryCount) {
            Entry* e = &t->entries[i];
            if (e->live && IS_OBJ(e->key) && AS_OBJ(e->key) == (Obj*)namep) {
                push(e->value);
                return true;
            }
        }
    }
    return nativeGetGlobalSlow(globals, (ObjString*)namep, cache);
}

static bool nativeSetGlobal(void* framep, void* name) {
    CallFrame* frame = (CallFrame*)framep;
    tableSetStr(&frame->closure->function->module->globals, (ObjString*)name, peek(0));
    pop();
    return true;
}

static bool nativeGetAttr(void* name) {
    Value v;
    if (!vm_getAttr(peek(0), (ObjString*)name, &v)) return false;
    vm.stackTop[-1] = v;
    return true;
}

static bool nativeSetAttr(void* name) {
    if (!setAttr(peek(1), (ObjString*)name, peek(0))) return false;
    vm.stackTop -= 2;
    return true;
}

static bool nativeGetIndex(void) {
    Value v;
    if (!getIndex(peek(1), peek(0), &v)) return false;
    vm.stackTop -= 2;
    push(v);
    return true;
}

static bool nativeSetIndex(void) {
    if (!setIndex(peek(2), peek(1), peek(0))) return false;
    vm.stackTop -= 3;
    return true;
}

static Value nativeGetUpvalue(void* framep, int i) {
    return *((CallFrame*)framep)->closure->upvalues[i]->location;
}

static void nativeSetUpvalue(void* framep, int i, Value v) {
    *((CallFrame*)framep)->closure->upvalues[i]->location = v;
}

static const NativeAPI nativeApi = {
    COPPER_NATIVE_ABI, (int)sizeof(Value), nativeExec, nativeHandle, nativeFalsey, nativeIterNext,
    nativeCall, nativeInvoke, nativeReturn, nativeGetGlobal, nativeSetGlobal, nativeGetAttr, nativeSetAttr,
    nativeGetIndex, nativeSetIndex, nativeGetUpvalue, nativeSetUpvalue, &vm.frameCount,
};

const NativeAPI* vm_nativeApi(void) { return &nativeApi; }

/* ------------------------------------------------------------------ */
/* Setup                                                               */
/* ------------------------------------------------------------------ */

void defineNative(Table* table, const char* name, NativeFn fn, int minArgs, int maxArgs) {
    ObjString* n = cstr(name);
    push(OBJ_VAL(n));
    push(OBJ_VAL(newNative(fn, name, minArgs, maxArgs)));
    tableSetStr(table, n, peek(0));
    pop();
    pop();
}

void defineProperty(ObjClass* k, const char* name, NativeFn getter, NativeFn setter) {
    ObjInstance* p = newInstance(vm.propertyClass);
    push(OBJ_VAL(p));
    if (getter) {
        push(OBJ_VAL(newNative(getter, name, 1, 1)));
        tableSetStr(&p->fields, vm.fgetString, peek(0));
        pop();
    }
    if (setter) {
        push(OBJ_VAL(newNative(setter, name, 2, 2)));
        tableSetStr(&p->fields, vm.fsetString, peek(0));
        pop();
    }
    ObjString* n = cstr(name);
    push(OBJ_VAL(n));
    vm_classSetMember(k, n, OBJ_VAL(p));
    pop();
    pop();
}

void defineValue(Table* table, const char* name, Value value) {
    push(value);
    ObjString* n = cstr(name);
    push(OBJ_VAL(n));
    tableSetStr(table, n, value);
    pop();
    pop();
}

ObjClass* defineNativeClass(Table* table, const char* name, ObjClass* super) {
    ObjString* n = cstr(name);
    push(OBJ_VAL(n));
    ObjClass* k = newClass(n);
    k->superclass = super;
    if (super && super->hasProperties) k->hasProperties = true;
    push(OBJ_VAL(k));
    if (table) tableSetStr(table, n, OBJ_VAL(k));
    pop();
    pop();
    return k;
}

void initVM(int argc, char** argv) {
    initStackGuard();
    vm.stack = (Value*)malloc(sizeof(Value) * STACK_MAX);
    resetStack();
    vm.objects = NULL;
    vm.bytesAllocated = 0;
    vm.nextGC = 1024 * 1024;
    vm.grayCount = 0;
    vm.grayCapacity = 0;
    vm.grayStack = NULL;
    vm.tempRootCount = 0;
    vm.exception = NIL_VAL;
    vm.traceback = NULL;
    vm.kwargs = NULL;
    vm.argv = NULL;
    vm.mainDir = NULL;
    vm.replMode = false;
    vm.initString = NULL;
    vm.mainString = NULL;
    vm.fgetString = vm.fsetString = NULL;
    vm.propertyClass = NULL;
    vm.errorClass = vm.typeError = vm.valueError = vm.indexError = vm.keyError = NULL;
    vm.zeroDivError = vm.nameError = vm.attrError = vm.ioError = vm.importError = NULL;
    vm.assertError = vm.recursionError = vm.stopIteration = NULL;

    initTable(&vm.strings);
    initTable(&vm.builtins);
    initTable(&vm.modules);
    initTable(&vm.bundled);
    initTable(&vm.stringMethods);
    initTable(&vm.listMethods);
    initTable(&vm.dictMethods);

    vm.initString = cstr("__init__");
    vm.mainString = cstr("__main__");
    vm.fgetString = cstr("fget");
    vm.fsetString = cstr("fset");

    vm.argv = newList();
    for (int i = 0; i < argc; i++) listAppend(vm.argv, OBJ_VAL(cstr(argv[i])));

    initBuiltins();
}

void freeVM(void) {
    freeTable(&vm.strings);
    freeTable(&vm.builtins);
    freeTable(&vm.modules);
    freeTable(&vm.bundled);
    freeTable(&vm.stringMethods);
    freeTable(&vm.listMethods);
    freeTable(&vm.dictMethods);
    vm.initString = NULL;
    vm.mainString = NULL;
    vm.fgetString = vm.fsetString = NULL;
    vm.propertyClass = NULL;
    freeObjects();
    free(vm.stack);
    free(vm.mainDir);
}

ObjModule* newMainModule(const char* path) {
    Value existing;
    if (tableGetStr(&vm.modules, vm.mainString, &existing)) return AS_MODULE(existing);
    ObjModule* m = newModule(vm.mainString, cstr(path));
    push(OBJ_VAL(m));
    tableSetStr(&vm.modules, vm.mainString, OBJ_VAL(m));
    tableSetStr(&m->globals, copyString("__name__", 8), OBJ_VAL(vm.mainString));
    pop();
    return m;
}

InterpretResult runMainFunction(ObjFunction* function) {
    push(OBJ_VAL(function));
    ObjClosure* closure = newClosure(function);
    pop();
    Value result;
    vm_pushRoot(OBJ_VAL(closure));
    bool ok = vm_call(OBJ_VAL(closure), 0, NULL, &result);
    vm_popRoot();
    if (!ok) {
        vm_printException();
        return INTERPRET_RUNTIME_ERROR;
    }
    return INTERPRET_OK;
}

InterpretResult interpret(const char* source, const char* path) {
    ObjModule* module = newMainModule(path);
    ObjFunction* function = compile(source, path, module, vm.replMode);
    if (function == NULL) return INTERPRET_COMPILE_ERROR;
    return runMainFunction(function);
}
