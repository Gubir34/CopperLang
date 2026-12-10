#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "builtins.h"
#include "compiler.h"
#include "memory.h"
#include "object.h"
#include "platform.h"
#include "util.h"
#include "vm.h"

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

bool getKwarg(const char* name, Value* out) {
    if (vm.kwargs == NULL) return false;
    return tableGet(&vm.kwargs->table, OBJ_VAL(cstr(name)), out);
}

bool checkNoKwargs(const char* fname) {
    if (vm.kwargs != NULL && vm.kwargs->table.count > 0)
        return vm_raise(vm.typeError, "%s() got unexpected keyword arguments", fname);
    return true;
}

bool argString(Value v, const char* fname, int idx, ObjString** out) {
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "%s() argument %d must be str, not %s", fname, idx, valueTypeName(v));
    *out = AS_STRING(v);
    return true;
}

bool argInt(Value v, const char* fname, int idx, int64_t* out) {
    if (IS_INT(v)) { *out = AS_INT(v); return true; }
    if (IS_BOOL(v)) { *out = AS_BOOL(v); return true; }
    if (IS_FLOAT(v) && AS_FLOAT(v) == floor(AS_FLOAT(v))) { *out = (int64_t)AS_FLOAT(v); return true; }
    return vm_raise(vm.typeError, "%s() argument %d must be int, not %s", fname, idx, valueTypeName(v));
}

bool argNumber(Value v, const char* fname, int idx, double* out) {
    if (IS_NUMBER(v)) { *out = AS_NUMBER(v); return true; }
    if (IS_BOOL(v)) { *out = AS_BOOL(v); return true; }
    return vm_raise(vm.typeError, "%s() argument %d must be a number, not %s", fname, idx, valueTypeName(v));
}


/* ------------------------------------------------------------------ */
/* core builtins                                                       */
/* ------------------------------------------------------------------ */

NATIVE(n_print) {
    Value sepV, endV;
    const char* sep = " ";
    const char* end = "\n";
    if (getKwarg("sep", &sepV) && IS_STRING(sepV)) sep = AS_CSTRING(sepV);
    if (getKwarg("end", &endV) && IS_STRING(endV)) end = AS_CSTRING(endV);
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < argc; i++) {
        if (i) sb_puts(&sb, sep);
        ObjString* s = vm_toString(args[i]);
        if (!s) { sb_free(&sb); return false; }
        sb_append(&sb, s->chars, s->length);
    }
    sb_puts(&sb, end);
    Value file;
    if (getKwarg("file", &file) && !IS_NIL(file)) {
        /* print(..., file=f): anything with a write() method */
        ObjString* text = copyString(sb.data, sb.length);
        sb_free(&sb);
        Value arg = OBJ_VAL(text), ignored;
        vm_pushRoot(arg);
        bool ok = vm_callMethod(file, cstr("write"), 1, &arg, &ignored);
        vm_popRoot();
        if (!ok) return false;
        RETURN(NIL_VAL);
    }
    fwrite(sb.data, 1, sb.length, stdout);
    Value flush;
    if (getKwarg("flush", &flush) && !isFalsey(flush)) fflush(stdout);
    sb_free(&sb);
    RETURN(NIL_VAL);
}

NATIVE(n_input) {
    if (vm.readLine != NULL) {   /* a port's own line editor (a board's serial console) */
        ObjString* p = argc > 0 ? vm_toString(args[0]) : NULL;
        if (argc > 0 && !p) return false;
        char* line = vm.readLine(p ? p->chars : "");
        if (!line) RETURN(NIL_VAL);
        ObjString* s = copyString(line, (int)strlen(line));
        free(line);
        RETURN(OBJ_VAL(s));
    }
    if (argc > 0) {
        ObjString* p = vm_toString(args[0]);
        if (!p) return false;
        fputs(p->chars, stdout);
    }
    fflush(stdout);
    StrBuf sb;
    sb_init(&sb);
    int c;
    bool any = false;
    while ((c = fgetc(stdin)) != EOF) {
        any = true;
        if (c == '\n') break;
        if (c != '\r') sb_putc(&sb, (char)c);
    }
    if (!any) {
        sb_free(&sb);
        RETURN(NIL_VAL);
    }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(s));
}

NATIVE(n_len) {
    UNUSED;
    Value v = args[0];
    if (IS_STRING(v)) RETURN(INT_VAL(AS_STRING(v)->cpLength));
    if (IS_SEQ(v)) RETURN(INT_VAL(AS_LIST(v)->items.count));
    if (IS_DICT(v)) RETURN(INT_VAL(AS_DICT(v)->table.count));
    if (IS_SET(v)) RETURN(INT_VAL(AS_SET(v)->table.count));
    if (IS_RANGE(v)) RETURN(INT_VAL(rangeLength(AS_RANGE(v))));
    if (IS_INSTANCE(v)) {
        Value r;
        if (!vm_callMethod(v, cstr("__len__"), 0, NULL, &r)) return false;
        RETURN(r);
    }
    return vm_raise(vm.typeError, "object of type '%s' has no len()", valueTypeName(v));
}

/* ---- text encodings --------------------------------------------------------------
 * CopperLang has no separate bytes type: byte data is a list (or tuple) of ints 0..255.
 * str.encode() produces one, str(data, encoding) decodes one. */
static ObjClass* unicodeEncodeError;
static ObjClass* syntaxError;
static ObjClass* unicodeDecodeError;

typedef enum { ENC_UTF8, ENC_ASCII, ENC_LATIN1 } TextEncoding;
typedef enum { ERRORS_STRICT, ERRORS_IGNORE, ERRORS_REPLACE } ErrorMode;

static const char* encodingName(TextEncoding e) {
    return e == ENC_UTF8 ? "utf-8" : e == ENC_ASCII ? "ascii" : "latin-1";
}

static bool parseEncoding(Value v, TextEncoding* out) {
    if (IS_NIL(v)) { *out = ENC_UTF8; return true; }
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "encoding must be str, not %s", valueTypeName(v));
    char norm[32];
    int n = 0;
    for (const char* c = AS_CSTRING(v); *c && n < 31; c++) {
        if (*c == '-' || *c == '_' || *c == ' ') continue;
        norm[n++] = (char)tolower((unsigned char)*c);
    }
    norm[n] = '\0';
    if (!strcmp(norm, "utf8") || !strcmp(norm, "u8")) *out = ENC_UTF8;
    else if (!strcmp(norm, "ascii") || !strcmp(norm, "usascii")) *out = ENC_ASCII;
    else if (!strcmp(norm, "latin1") || !strcmp(norm, "iso88591") || !strcmp(norm, "l1")) *out = ENC_LATIN1;
    else return vm_raise(vm.valueError, "unknown encoding: %s", AS_CSTRING(v));
    return true;
}

static bool parseErrors(Value v, ErrorMode* out) {
    if (IS_NIL(v)) { *out = ERRORS_STRICT; return true; }
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "errors must be str, not %s", valueTypeName(v));
    const char* e = AS_CSTRING(v);
    if (!strcmp(e, "strict")) *out = ERRORS_STRICT;
    else if (!strcmp(e, "ignore")) *out = ERRORS_IGNORE;
    else if (!strcmp(e, "replace")) *out = ERRORS_REPLACE;
    else return vm_raise(vm.valueError, "unknown error handler name '%s'", e);
    return true;
}

bool toByteBuffer(Value v, const char* what, unsigned char** out, int* outLen) {
    if (IS_STRING(v)) {
        ObjString* s = AS_STRING(v);
        *out = (unsigned char*)malloc((size_t)s->length + 1);
        memcpy(*out, s->chars, (size_t)s->length);
        *outLen = s->length;
        return true;
    }
    ValueArray* items;
    if (IS_LIST(v)) items = &AS_LIST(v)->items;
    else if (IS_TUPLE(v)) items = &AS_TUPLE(v)->items;
    else return vm_raise(vm.typeError, "%s needs a list of ints 0..255 (bytes), not %s", what, valueTypeName(v));
    unsigned char* buf = (unsigned char*)malloc((size_t)items->count + 1);
    for (int i = 0; i < items->count; i++) {
        Value b = items->values[i];
        if (!IS_INT(b) || AS_INT(b) < 0 || AS_INT(b) > 255) {
            free(buf);
            return vm_raise(vm.valueError, "%s: bytes must be ints in range(256)", what);
        }
        buf[i] = (unsigned char)AS_INT(b);
    }
    *out = buf;
    *outLen = items->count;
    return true;
}

static bool decodeBytes(const unsigned char* b, int n, TextEncoding enc, ErrorMode mode, ObjString** out) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n;) {
        unsigned char c = b[i];
        if (enc == ENC_LATIN1) {
            char tmp[4];
            sb_append(&sb, tmp, utf8Encode(c, tmp));
            i++;
            continue;
        }
        if (c < 0x80) {
            sb_putc(&sb, (char)c);
            i++;
            continue;
        }
        const char* why = NULL;
        int len = 0;
        if (enc == ENC_ASCII) {
            why = "ordinal not in range(128)";
        } else {
            if (c >= 0xC2 && c <= 0xDF) len = 2;
            else if (c >= 0xE0 && c <= 0xEF) len = 3;
            else if (c >= 0xF0 && c <= 0xF4) len = 4;
            if (!len) why = "invalid start byte";
            else if (i + len > n) why = "unexpected end of data";
            else {
                for (int k = 1; k < len && !why; k++)
                    if ((b[i + k] & 0xC0) != 0x80) why = "invalid continuation byte";
                /* overlong forms, UTF-16 surrogates and code points past U+10FFFF */
                if (!why && ((c == 0xE0 && b[i + 1] < 0xA0) || (c == 0xED && b[i + 1] > 0x9F) ||
                             (c == 0xF0 && b[i + 1] < 0x90) || (c == 0xF4 && b[i + 1] > 0x8F)))
                    why = "invalid continuation byte";
            }
        }
        if (!why) {
            sb_append(&sb, (const char*)b + i, len);
            i += len;
            continue;
        }
        if (mode == ERRORS_STRICT) {
            sb_free(&sb);
            return vm_raise(unicodeDecodeError, "'%s' codec can't decode byte 0x%02x in position %d: %s",
                            encodingName(enc), c, i, why);
        }
        if (mode == ERRORS_REPLACE) sb_append(&sb, "\xEF\xBF\xBD", 3);
        i++;
    }
    *out = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    return true;
}

NATIVE(n_str) {
    if (argc == 0) RETURN(OBJ_VAL(copyString("", 0)));
    /* str(data, encoding="utf-8", errors="strict") decodes a list of byte ints */
    Value encV = argc > 1 ? args[1] : NIL_VAL, errV = argc > 2 ? args[2] : NIL_VAL;
    bool decode = argc > 1;
    if (argc <= 1 && getKwarg("encoding", &encV)) decode = true;
    if (argc <= 2 && getKwarg("errors", &errV)) decode = true;
    if (decode) {
        if (IS_STRING(args[0])) return vm_raise(vm.typeError, "decoding str is not supported");
        TextEncoding enc;
        ErrorMode mode;
        if (!parseEncoding(encV, &enc) || !parseErrors(errV, &mode)) return false;
        unsigned char* buf;
        int len;
        if (!toByteBuffer(args[0], "str()", &buf, &len)) return false;
        ObjString* r;
        bool ok = decodeBytes(buf, len, enc, mode, &r);
        free(buf);
        if (!ok) return false;
        RETURN(OBJ_VAL(r));
    }
    ObjString* s = vm_toString(args[0]);
    if (!s) return false;
    RETURN(OBJ_VAL(s));
}

NATIVE(n_repr) {
    UNUSED;
    ObjString* s = vm_repr(args[0]);
    if (!s) return false;
    RETURN(OBJ_VAL(s));
}

NATIVE(n_int) {
    if (argc == 0) RETURN(INT_VAL(0));
    Value v = args[0];
    if (IS_INT(v)) RETURN(v);
    if (IS_BOOL(v)) RETURN(INT_VAL(AS_BOOL(v) ? 1 : 0));
    if (IS_INSTANCE(v) && argc == 1) {
        bool found;
        if (!vm_callDunder0(v, "__int__", result, &found)) return false;
        if (!found && !vm_callDunder0(v, "__index__", result, &found)) return false;
        if (found) {
            if (!IS_INT(*result)) return vm_raise(vm.typeError, "__int__ returned non-int (type %s)", valueTypeName(*result));
            return true;
        }
    }
    if (IS_FLOAT(v)) {
        double d = AS_FLOAT(v);
        if (isnan(d) || isinf(d)) return vm_raise(vm.valueError, "cannot convert %s to int", isnan(d) ? "nan" : "infinity");
        RETURN(INT_VAL((int64_t)d));
    }
    if (IS_STRING(v)) {
        int base = 10;
        if (argc > 1) {
            int64_t b;
            if (!argInt(args[1], "int", 2, &b)) return false;
            base = (int)b;
        }
        const char* s = AS_CSTRING(v);
        while (isspace((unsigned char)*s)) s++;
        char buf[128];
        int n = 0;
        for (; *s && n < 127; s++) if (*s != '_') buf[n++] = *s;
        while (n > 0 && isspace((unsigned char)buf[n - 1])) n--;
        buf[n] = '\0';
        const char* p = buf;
        bool neg = false;
        if (*p == '-' || *p == '+') { neg = *p == '-'; p++; }
        if (base == 16 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
        else if (base == 2 && p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) p += 2;
        else if (base == 8 && p[0] == '0' && (p[1] == 'o' || p[1] == 'O')) p += 2;
        char* end;
        long long r = strtoll(p, &end, base);
        if (*p == '\0' || *end != '\0' || *p == '-' || *p == '+')
            return vm_raise(vm.valueError, "invalid literal for int(): '%s'", AS_CSTRING(v));
        RETURN(INT_VAL(neg ? -r : r));
    }
    return vm_raise(vm.typeError, "int() argument must be a string or number, not '%s'", valueTypeName(v));
}

NATIVE(n_float) {
    if (argc == 0) RETURN(FLOAT_VAL(0));
    Value v = args[0];
    if (IS_FLOAT(v)) RETURN(v);
    if (IS_INSTANCE(v)) {
        bool found;
        if (!vm_callDunder0(v, "__float__", result, &found)) return false;
        if (found) {
            if (IS_INT(*result)) RETURN(FLOAT_VAL((double)AS_INT(*result)));
            if (!IS_FLOAT(*result)) return vm_raise(vm.typeError, "__float__ returned non-float (type %s)", valueTypeName(*result));
            return true;
        }
    }
    if (IS_INT(v)) RETURN(FLOAT_VAL((double)AS_INT(v)));
    if (IS_BOOL(v)) RETURN(FLOAT_VAL(AS_BOOL(v) ? 1.0 : 0.0));
    if (IS_STRING(v)) {
        const char* s = AS_CSTRING(v);
        while (isspace((unsigned char)*s)) s++;
        char* end;
        double d = strtod(s, &end);
        while (isspace((unsigned char)*end)) end++;
        if (end == s || *end != '\0') return vm_raise(vm.valueError, "could not convert string to float: '%s'", AS_CSTRING(v));
        RETURN(FLOAT_VAL(d));
    }
    return vm_raise(vm.typeError, "float() argument must be a string or number, not '%s'", valueTypeName(v));
}

NATIVE(n_bool) {
    if (argc == 0) RETURN(BOOL_VAL(false));
    int t = vm_truth(args[0]);
    if (t < 0) return false;
    RETURN(BOOL_VAL(t != 0));
}

NATIVE(n_type) {
    UNUSED;
    RETURN(OBJ_VAL(cstr(valueTypeName(args[0]))));
}

NATIVE(n_range) {
    int64_t start = 0, stop, step = 1;
    if (argc == 1) {
        if (!argInt(args[0], "range", 1, &stop)) return false;
    } else {
        if (!argInt(args[0], "range", 1, &start)) return false;
        if (!argInt(args[1], "range", 2, &stop)) return false;
        if (argc > 2 && !argInt(args[2], "range", 3, &step)) return false;
    }
    if (step == 0) return vm_raise(vm.valueError, "range() step must not be zero");
    RETURN(OBJ_VAL(newRange(start, stop, step)));
}

NATIVE(n_list) {
    if (argc == 0) RETURN(OBJ_VAL(newList()));
    ObjList* src;
    if (!vm_iterToList(args[0], &src)) return false;
    if (src == (ObjList*)AS_OBJ(args[0]) || IS_LIST(args[0])) {
        ObjList* copy = newList();
        vm_pushRoot(OBJ_VAL(copy));
        for (int i = 0; i < src->items.count; i++) listAppend(copy, src->items.values[i]);
        vm_popRoot();
        RETURN(OBJ_VAL(copy));
    }
    RETURN(OBJ_VAL(src));
}

/* what dict(x) and d.update(x) add from x: a dict, a mapping (keys() and []) or (key, value) pairs;
   d must be reachable */
static bool addToDict(ObjDict* d, Value x, const char* fname) {
    bool notMapping;
    ObjDict* src = vm_mappingAsDict(x, &notMapping);
    if (src != NULL) {
        tableAddAll(&src->table, &d->table);
        vm_popRoot();
        return true;
    }
    if (!notMapping) return false;
    ObjList* l;
    if (!vm_iterToList(x, &l)) return false;
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < l->items.count; i++) {
        Value pair = l->items.values[i];
        if (!IS_SEQ(pair) || AS_LIST(pair)->items.count != 2) {
            vm_popRoot();
            return vm_raise(vm.typeError, "%s() needs a mapping or a sequence of (key, value) pairs", fname);
        }
        Value k = AS_LIST(pair)->items.values[0];
        if (!isHashable(k)) {
            vm_popRoot();
            return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(k));
        }
        tableSet(&d->table, k, AS_LIST(pair)->items.values[1]);
    }
    vm_popRoot();
    return true;
}

NATIVE(n_dict) {
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    if (argc > 0 && !addToDict(d, args[0], "dict")) {
        vm_popRoot();
        return false;
    }
    if (vm.kwargs) tableAddAll(&vm.kwargs->table, &d->table);
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

NATIVE(n_abs) {
    UNUSED;
    Value v = args[0];
    if (IS_INT(v)) RETURN(AS_INT(v) < 0 ? INT_VAL(-AS_INT(v)) : v);
    if (IS_FLOAT(v)) RETURN(FLOAT_VAL(fabs(AS_FLOAT(v))));
    if (IS_BOOL(v)) RETURN(INT_VAL(AS_BOOL(v) ? 1 : 0));
    bool found;
    if (!vm_callDunder0(v, "__abs__", result, &found)) return false;
    if (found) return true;
    return vm_raise(vm.typeError, "bad operand type for abs(): '%s'", valueTypeName(v));
}

static bool callKey(Value key, Value v, Value* out) {
    if (IS_NIL(key)) { *out = v; return true; }
    return vm_call(key, 1, &v, out);
}

static bool minmax(int argc, Value* args, Value* result, bool wantMax) {
    const char* name = wantMax ? "max" : "min";
    ObjList* items;
    if (argc == 1) {
        if (!vm_iterToList(args[0], &items)) return false;
        vm_pushRoot(OBJ_VAL(items));
    } else {
        items = newList();
        vm_pushRoot(OBJ_VAL(items));
        for (int i = 0; i < argc; i++) writeValueArray(&items->items, args[i]);
    }
    Value key = NIL_VAL, def;
    getKwarg("key", &key);
    if (items->items.count == 0) {
        vm_popRoot();
        if (getKwarg("default", &def)) RETURN(def);
        return vm_raise(vm.valueError, "%s() arg is an empty sequence", name);
    }
    Value best = items->items.values[0];
    Value bestKey;
    if (!callKey(key, best, &bestKey)) { vm_popRoot(); return false; }
    vm_pushRoot(bestKey);
    for (int i = 1; i < items->items.count; i++) {
        Value v = items->items.values[i];
        Value k;
        if (!callKey(key, v, &k)) { vm_popRoot(); vm_popRoot(); return false; }
        int c;
        if (!vm_compare(k, bestKey, &c)) { vm_popRoot(); vm_popRoot(); return false; }
        if (wantMax ? c > 0 : c < 0) {
            best = v;
            bestKey = k;
            vm.tempRoots[vm.tempRootCount - 1] = bestKey;
        }
    }
    vm_popRoot();
    vm_popRoot();
    RETURN(best);
}

NATIVE(n_min) { return minmax(argc, args, result, false); }
NATIVE(n_max) { return minmax(argc, args, result, true); }

NATIVE(n_sum) {
    ObjList* l;
    if (!vm_iterToList(args[0], &l)) return false;
    vm_pushRoot(OBJ_VAL(l));
    int64_t isum = 0;
    double fsum = 0;
    bool isFloat = false;
    if (argc > 1) {
        if (IS_FLOAT(args[1])) { isFloat = true; fsum = AS_FLOAT(args[1]); }
        else if (IS_INT(args[1])) isum = AS_INT(args[1]);
    }
    for (int i = 0; i < l->items.count; i++) {
        Value v = l->items.values[i];
        if (IS_INT(v) && !isFloat) {
            int64_t a = isum, b = AS_INT(v);
            if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
                isFloat = true;
                fsum = (double)a + (double)b;
            } else {
                isum = a + b;
            }
        } else if (IS_NUMBER(v) || IS_BOOL(v)) {
            if (!isFloat) { isFloat = true; fsum = (double)isum; }
            fsum += IS_BOOL(v) ? AS_BOOL(v) : AS_NUMBER(v);
        } else {
            vm_popRoot();
            return vm_raise(vm.typeError, "sum() can't add '%s'", valueTypeName(v));
        }
    }
    vm_popRoot();
    RETURN(isFloat ? FLOAT_VAL(fsum) : INT_VAL(isum));
}

NATIVE(n_round) {
    double d;
    if (!argNumber(args[0], "round", 1, &d)) return false;
    if (argc < 2 || IS_NIL(args[1])) {
        if (IS_INT(args[0])) RETURN(args[0]);
        double r = round(d);
        /* banker's rounding like Python */
        if (fabs(d - trunc(d)) == 0.5) r = 2.0 * round(d / 2.0);
        RETURN(INT_VAL((int64_t)r));
    }
    int64_t nd;
    if (!argInt(args[1], "round", 2, &nd)) return false;
    double m = pow(10.0, (double)nd);
    RETURN(FLOAT_VAL(round(d * m) / m));
}

/* merge sort with error propagation */
static bool sortValues(Value* a, Value* keys, int n, bool reverse) {
    if (n < 2) return true;
    Value* tmp = (Value*)malloc(sizeof(Value) * n);
    Value* tmpk = (Value*)malloc(sizeof(Value) * n);
    bool ok = true;
    for (int width = 1; width < n && ok; width *= 2) {
        for (int lo = 0; lo < n && ok; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n;
            int hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                int c;
                if (!vm_compare(keys[j], keys[i], &c)) { ok = false; break; }
                bool takeRight = reverse ? c > 0 : c < 0;
                if (takeRight) { tmp[k] = a[j]; tmpk[k++] = keys[j++]; }
                else { tmp[k] = a[i]; tmpk[k++] = keys[i++]; }
            }
            if (!ok) break;
            while (i < mid) { tmp[k] = a[i]; tmpk[k++] = keys[i++]; }
            while (j < hi) { tmp[k] = a[j]; tmpk[k++] = keys[j++]; }
            for (int x = lo; x < hi; x++) { a[x] = tmp[x]; keys[x] = tmpk[x]; }
        }
    }
    free(tmp);
    free(tmpk);
    return ok;
}

bool sortList(ObjList* l, Value key, bool reverse) {
    int n = l->items.count;
    ObjList* keys = newList();
    vm_pushRoot(OBJ_VAL(keys));
    for (int i = 0; i < n; i++) {
        Value k;
        if (!callKey(key, l->items.values[i], &k)) { vm_popRoot(); return false; }
        listAppend(keys, k);
    }
    /* work on copies so a failing comparison leaves the list intact */
    Value* vals = (Value*)malloc(sizeof(Value) * (n > 0 ? n : 1));
    if (n > 0) memcpy(vals, l->items.values, sizeof(Value) * n);
    bool ok = sortValues(vals, keys->items.values, n, reverse);
    if (ok && n > 0 && l->items.count == n) memcpy(l->items.values, vals, sizeof(Value) * n);
    free(vals);
    vm_popRoot();
    return ok;
}

NATIVE(n_sorted) {
    UNUSED;
    ObjList* src;
    if (!vm_iterToList(args[0], &src)) return false;
    vm_pushRoot(OBJ_VAL(src));
    ObjList* copy = newList();
    vm_pushRoot(OBJ_VAL(copy));
    for (int i = 0; i < src->items.count; i++) listAppend(copy, src->items.values[i]);
    Value key = NIL_VAL, rev = NIL_VAL;
    getKwarg("key", &key);
    getKwarg("reverse", &rev);
    bool ok = sortList(copy, key, !isFalsey(rev));
    vm_popRoot();
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(copy));
}

NATIVE(n_reversed) {
    UNUSED;
    if (IS_STRING(args[0])) {
        ObjString* s = AS_STRING(args[0]);
        char* buf = (char*)malloc(s->length + 1);
        int w = s->length;
        for (int i = 0; i < s->length;) {
            int cp;
            int n = utf8Decode(s->chars + i, s->length - i, &cp);
            w -= n;
            memcpy(buf + w, s->chars + i, n);
            i += n;
        }
        buf[s->length] = '\0';
        RETURN(OBJ_VAL(takeString(buf, s->length)));
    }
    ObjList* src;
    if (!vm_iterToList(args[0], &src)) return false;
    vm_pushRoot(OBJ_VAL(src));
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int i = src->items.count - 1; i >= 0; i--) listAppend(r, src->items.values[i]);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(n_enumerate) {
    ObjList* src;
    if (!vm_iterToList(args[0], &src)) return false;
    int64_t start = 0;
    Value sv;
    if (argc > 1 && !argInt(args[1], "enumerate", 2, &start)) return false;
    if (getKwarg("start", &sv) && !argInt(sv, "enumerate", 2, &start)) return false;
    vm_pushRoot(OBJ_VAL(src));
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int i = 0; i < src->items.count; i++) {
        Value items[2] = {INT_VAL(start + i), src->items.values[i]};
        ObjTuple* pair = newTuple(2, items);
        listAppend(r, OBJ_VAL(pair));
    }
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(n_zip) {
    ObjList* lists[16];
    if (argc > 16) return vm_raise(vm.typeError, "zip() supports at most 16 arguments");
    int minLen = argc > 0 ? 0x7fffffff : 0;
    int roots = 0;
    for (int i = 0; i < argc; i++) {
        if (!vm_iterToList(args[i], &lists[i])) { while (roots--) vm_popRoot(); return false; }
        vm_pushRoot(OBJ_VAL(lists[i]));
        roots++;
        if (lists[i]->items.count < minLen) minLen = lists[i]->items.count;
    }
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int k = 0; k < minLen; k++) {
        Value items[16];
        for (int i = 0; i < argc; i++) items[i] = lists[i]->items.values[k];
        ObjTuple* t = newTuple(argc, items);
        listAppend(r, OBJ_VAL(t));
    }
    vm_popRoot();
    while (roots--) vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(n_map) {
    UNUSED;
    ObjList* src;
    if (!vm_iterToList(args[1], &src)) return false;
    vm_pushRoot(OBJ_VAL(src));
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int i = 0; i < src->items.count; i++) {
        Value v;
        if (!vm_call(args[0], 1, &src->items.values[i], &v)) { vm_popRoot(); vm_popRoot(); return false; }
        listAppend(r, v);
    }
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(n_filter) {
    UNUSED;
    ObjList* src;
    if (!vm_iterToList(args[1], &src)) return false;
    vm_pushRoot(OBJ_VAL(src));
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int i = 0; i < src->items.count; i++) {
        Value keep = src->items.values[i];
        if (!IS_NIL(args[0]) && !vm_call(args[0], 1, &src->items.values[i], &keep)) {
            vm_popRoot(); vm_popRoot(); return false;
        }
        if (!isFalsey(keep)) listAppend(r, src->items.values[i]);
    }
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(n_any) {
    UNUSED;
    ObjList* l;
    if (!vm_iterToList(args[0], &l)) return false;
    for (int i = 0; i < l->items.count; i++) if (!isFalsey(l->items.values[i])) RETURN(BOOL_VAL(true));
    RETURN(BOOL_VAL(false));
}

NATIVE(n_all) {
    UNUSED;
    ObjList* l;
    if (!vm_iterToList(args[0], &l)) return false;
    for (int i = 0; i < l->items.count; i++) if (isFalsey(l->items.values[i])) RETURN(BOOL_VAL(false));
    RETURN(BOOL_VAL(true));
}

NATIVE(n_chr) {
    UNUSED;
    int64_t cp;
    if (!argInt(args[0], "chr", 1, &cp)) return false;
    if (cp < 0 || cp > 0x10FFFF) return vm_raise(vm.valueError, "chr() arg not in range");
    char buf[4];
    int n = utf8Encode((int)cp, buf);
    RETURN(OBJ_VAL(copyString(buf, n)));
}

NATIVE(n_ord) {
    UNUSED;
    ObjString* s;
    if (!argString(args[0], "ord", 1, &s)) return false;
    if (s->cpLength != 1) return vm_raise(vm.typeError, "ord() expected a character, got string of length %d", s->cpLength);
    int cp;
    utf8Decode(s->chars, s->length, &cp);
    RETURN(INT_VAL(cp));
}

static bool intToBase(Value v, int base, const char* prefix, Value* result) {
    int64_t x;
    if (!argInt(v, "hex", 1, &x)) return false;
    char buf[80];
    int n = 0;
    unsigned long long u = (unsigned long long)(x < 0 ? -x : x);
    do {
        int d = (int)(u % base);
        buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        u /= base;
    } while (u);
    char out[96];
    int o = 0;
    if (x < 0) out[o++] = '-';
    for (const char* p = prefix; *p; p++) out[o++] = *p;
    while (n) out[o++] = buf[--n];
    *result = OBJ_VAL(copyString(out, o));
    return true;
}

NATIVE(n_hex) { UNUSED; return intToBase(args[0], 16, "0x", result); }
NATIVE(n_bin) { UNUSED; return intToBase(args[0], 2, "0b", result); }
NATIVE(n_oct) { UNUSED; return intToBase(args[0], 8, "0o", result); }

static bool isInstanceOf(Value v, Value t, bool* out) {
    if (IS_CLASS(t) && AS_CLASS(t) == vm.objectClass) {   /* everything is an object */
        *out = true;
        return true;
    }
    if (IS_CLASS(t)) {
        *out = IS_INSTANCE(v) && classIsSubclass(AS_INSTANCE(v)->klass, AS_CLASS(t));
        return true;
    }
    if (IS_NATIVE(t)) {
        NativeFn f = AS_NATIVE(t)->function;
        if (f == n_int) *out = IS_INT(v);
        else if (f == n_float) *out = IS_FLOAT(v);
        else if (f == n_str) *out = IS_STRING(v);
        else if (f == n_bool) *out = IS_BOOL(v);
        else if (f == n_list) *out = IS_LIST(v);
        else if (f == n_dict) *out = IS_DICT(v);
        else if (f == n_tuple) *out = IS_TUPLE(v);
        else if (f == n_set) *out = IS_SET(v);
        else if (f == n_range) *out = IS_RANGE(v);
        else return vm_raise(vm.typeError, "isinstance() arg 2 must be a type or class");
        return true;
    }
    if (IS_STRING(t)) {
        *out = strcmp(valueTypeName(v), AS_CSTRING(t)) == 0;
        return true;
    }
    if (IS_SEQ(t)) {
        ObjList* l = AS_LIST(t);
        for (int i = 0; i < l->items.count; i++) {
            if (!isInstanceOf(v, l->items.values[i], out)) return false;
            if (*out) return true;
        }
        *out = false;
        return true;
    }
    return vm_raise(vm.typeError, "isinstance() arg 2 must be a type or class");
}

NATIVE(n_isinstance) {
    UNUSED;
    bool r;
    if (!isInstanceOf(args[0], args[1], &r)) return false;
    RETURN(BOOL_VAL(r));
}

NATIVE(n_hasattr) {
    UNUSED;
    ObjString* name;
    if (!argString(args[1], "hasattr", 2, &name)) return false;
    Value v;
    Value savedExc = vm.exception;
    if (vm_getAttr(args[0], name, &v)) RETURN(BOOL_VAL(true));
    vm.exception = savedExc;
    RETURN(BOOL_VAL(false));
}

NATIVE(n_getattr) {
    ObjString* name;
    if (!argString(args[1], "getattr", 2, &name)) return false;
    Value v;
    Value savedExc = vm.exception;
    if (vm_getAttr(args[0], name, &v)) RETURN(v);
    if (argc > 2) {
        vm.exception = savedExc;
        RETURN(args[2]);
    }
    return false;
}

NATIVE(n_setattr) {
    UNUSED;
    ObjString* name;
    if (!argString(args[1], "setattr", 2, &name)) return false;
    if (!vm_setAttr(args[0], name, args[2])) return false;
    RETURN(NIL_VAL);
}

NATIVE(n_callable) {
    UNUSED;
    Value v = args[0];
    if (IS_INSTANCE(v)) {
        bool found;
        classFindMethod(AS_INSTANCE(v)->klass, cstr("__call__"), &found);
        RETURN(BOOL_VAL(found));
    }
    RETURN(BOOL_VAL(IS_CLOSURE(v) || IS_NATIVE(v) || IS_BOUND_METHOD(v) || IS_CLASS(v)));
}

NATIVE(n_id) {
    UNUSED;
    if (IS_OBJ(args[0])) RETURN(INT_VAL((int64_t)(intptr_t)AS_OBJ(args[0])));
    RETURN(INT_VAL((int64_t)hashValue(args[0])));
}

/* slice(stop) / slice(start, stop, step=nil): what a[start:stop:step] passes to __getitem__ */
NATIVE(slice_init) {
    Table* f = &AS_INSTANCE(args[0])->fields;
    Value start = NIL_VAL, stop, step = NIL_VAL;
    if (argc == 2) {
        stop = args[1];
    } else {
        start = args[1];
        stop = args[2];
        if (argc > 3) step = args[3];
    }
    defineValue(f, "start", start);
    defineValue(f, "stop", stop);
    defineValue(f, "step", step);
    RETURN(NIL_VAL);
}

NATIVE(n_copper_slice) {
    UNUSED;
    RETURN(vm_makeSlice(args[0], args[1], args[2]));
}

/* slice.indices(length): (start, stop, step) for a sequence of that length */
NATIVE(slice_indices) {
    UNUSED;
    if (!IS_INT(args[1]) || AS_INT(args[1]) < 0) return vm_raise(vm.valueError, "length should not be negative");
    Value a, b, c;
    vm_sliceParts(args[0], &a, &b, &c);
    int64_t start, stop, step;
    if (!vm_sliceIndices(a, b, c, AS_INT(args[1]), &start, &stop, &step)) return false;
    Value items[3] = {INT_VAL(start), INT_VAL(stop), INT_VAL(step)};
    RETURN(OBJ_VAL(newTuple(3, items)));
}

NATIVE(slice_repr) {
    UNUSED;
    Value parts[3];
    vm_sliceParts(args[0], &parts[0], &parts[1], &parts[2]);
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "slice(");
    for (int i = 0; i < 3; i++) {
        if (i) sb_puts(&sb, ", ");
        ObjString* r = vm_repr(parts[i]);
        if (!r) { sb_free(&sb); return false; }
        sb_append(&sb, r->chars, r->length);
    }
    sb_putc(&sb, ')');
    ObjString* s = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(s));
}

NATIVE(slice_eq) {
    UNUSED;
    if (!vm_isSlice(args[1])) RETURN(BOOL_VAL(false));
    Value a[3], b[3];
    vm_sliceParts(args[0], &a[0], &a[1], &a[2]);
    vm_sliceParts(args[1], &b[0], &b[1], &b[2]);
    for (int i = 0; i < 3; i++)
        if (!valuesEqual(a[i], b[i])) RETURN(BOOL_VAL(false));
    RETURN(BOOL_VAL(true));
}

/* __copper_signature__(fn): the parameters of a CopperLang function or bound method, for
   inspect.signature: a list of (name, kind, has_default, default) tuples, where kind is
   0 positional-or-keyword, 1 *args, 2 keyword-only, 3 **kwargs. A bound method leaves out self. */
NATIVE(n_copper_signature) {
    UNUSED;
    Value fn = args[0];
    if (IS_BOUND_METHOD(fn)) fn = AS_BOUND_METHOD(fn)->method;
    if (!IS_CLOSURE(fn))
        return vm_raise(vm.valueError, "no signature found for %s", valueTypeName(args[0]));
    ObjClosure* c = AS_CLOSURE(fn);
    ObjFunction* f = c->function;
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    int firstDefault = f->arity - f->numDefaults;
    int kwStart = f->arity + (f->hasRest ? 1 : 0);
    int slots = kwStart + f->kwOnlyCount + (f->hasKwargs ? 1 : 0);
    int rank = 0;
    for (int i = 0; i < slots; i++) {
        Value item[4];
        item[0] = OBJ_VAL(f->paramNames[i]);
        item[2] = BOOL_VAL(false);
        item[3] = NIL_VAL;
        if (i < f->arity) {
            item[1] = INT_VAL(0);
            int d = i - firstDefault;
            if (d >= 0 && d < c->numDefaults) { item[2] = BOOL_VAL(true); item[3] = c->defaults[d]; }
        } else if (f->hasRest && i == f->arity) {
            item[1] = INT_VAL(1);
        } else if (i < kwStart + f->kwOnlyCount) {
            item[1] = INT_VAL(2);
            int j = i - kwStart;
            if ((f->kwDefaults >> j) & 1) {
                int at = f->numDefaults + rank++;
                if (at < c->numDefaults) { item[2] = BOOL_VAL(true); item[3] = c->defaults[at]; }
            }
        } else {
            item[1] = INT_VAL(3);
        }
        ObjTuple* t = newTuple(4, item);
        vm_pushRoot(OBJ_VAL(t));
        writeValueArray(&out->items, OBJ_VAL(t));
        vm_popRoot();
    }
    vm_popRoot();
    RETURN(OBJ_VAL(out));
}

/* __import__(name): imports a module by name at run time and returns it */
NATIVE(n_import) {
    UNUSED;
    ObjString* name;
    if (!argString(args[0], "__import__", 1, &name)) return false;
    ObjModule* m = vm_importFrom(name, vm.mainDir);
    if (!m) return false;
    RETURN(OBJ_VAL(m));
}

NATIVE(n_hash) {
    UNUSED;
    if (!isHashable(args[0])) return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(args[0]));
    if (IS_INSTANCE(args[0]) && AS_INSTANCE(args[0])->klass->hasHash) {
        /* hash(x) is what x.__hash__() returns, as in Python */
        Value r;
        bool found;
        if (!vm_userHash(args[0], &r, &found)) return false;
        if (found) RETURN(r);
    }
    RETURN(INT_VAL((int64_t)hashValue(args[0])));
}

NATIVE(n_exit) {
    int64_t code = 0;
    if (argc > 0 && IS_INT(args[0])) code = AS_INT(args[0]);
    fflush(stdout);
    platform_exit((int)code);
    RETURN(NIL_VAL);
}

NATIVE(n_read_file) {
    UNUSED;
    ObjString* path;
    if (!argString(args[0], "read_file", 1, &path)) return false;
    size_t size;
    char* data = platform_readFile(path->chars, &size);
    if (!data) return vm_raise(vm.ioError, "cannot read file '%s'", path->chars);
    /* text, as Python's open().read() gives it: \r\n and \r become \n */
    size_t j = 0;
    for (size_t i = 0; i < size; i++) {
        if (data[i] == '\r') {
            data[j++] = '\n';
            if (i + 1 < size && data[i + 1] == '\n') i++;
        } else {
            data[j++] = data[i];
        }
    }
    size = j;
    ObjString* s = copyString(data, (int)size);
    free(data);
    RETURN(OBJ_VAL(s));
}

static bool writeHelper(int argc, Value* args, Value* result, bool append, const char* name) {
    (void)argc;
    ObjString* path;
    if (!argString(args[0], name, 1, &path)) return false;
    ObjString* s = vm_toString(args[1]);
    if (!s) return false;
    if (!platform_writeFile(path->chars, s->chars, s->length, append))
        return vm_raise(vm.ioError, "cannot write file '%s'", path->chars);
    RETURN(NIL_VAL);
}

NATIVE(n_write_file) { return writeHelper(argc, args, result, false, "write_file"); }
NATIVE(n_append_file) { return writeHelper(argc, args, result, true, "append_file"); }

NATIVE(n_file_exists) {
    UNUSED;
    ObjString* path;
    if (!argString(args[0], "file_exists", 1, &path)) return false;
    RETURN(BOOL_VAL(platform_fileExists(path->chars)));
}

NATIVE(n_iter) {
    UNUSED;
    Value it;
    if (!vm_getIter(args[0], &it)) return false;
    RETURN(it);
}

NATIVE(n_globals) {
    UNUSED;
    ObjModule* m = AS_MODULE(OBJ_VAL(vm.frames[vm.frameCount - 1].closure->function->module));
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    tableAddAll(&m->globals, &d->table);
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

/* exec(source, globals=nil): runs CopperLang source. Without globals it runs in the caller's
   module; with a dict it runs in a namespace made from that dict, and the names it defines go
   back into the dict (exec(code, {"__name__": "__main__"}) runs a program as the main one). */
NATIVE(n_exec) {
    UNUSED;
    ObjString* src;
    if (!argString(args[0], "exec", 1, &src)) return false;
    ObjDict* d = NULL;
    if (argc > 1 && !IS_NIL(args[1])) {
        if (!IS_DICT(args[1])) return vm_raise(vm.typeError, "exec() takes a dict for globals, not %s", valueTypeName(args[1]));
        d = AS_DICT(args[1]);
    }
    ObjModule* m;
    if (d == NULL) {
        m = vm.frames[vm.frameCount - 1].closure->function->module;
    } else {
        /* a "__file__" in the dict names the source in tracebacks and syntax errors */
        ObjString* path = copyString("__file__", 8);
        vm_pushRoot(OBJ_VAL(path));     /* the next allocation can collect */
        Value file;
        bool named = tableGetStr(&d->table, path, &file) && IS_STRING(file);
        vm_popRoot();
        path = named ? AS_STRING(file) : copyString("<string>", 8);
        vm_pushRoot(OBJ_VAL(path));
        ObjString* name = copyString("<exec>", 6);
        vm_pushRoot(OBJ_VAL(name));
        m = newModule(name, path);
        vm_popRoot();
        vm_popRoot();
    }
    vm_pushRoot(OBJ_VAL(m));
    if (d != NULL) tableAddAll(&d->table, &m->globals);
    compilerSetQuiet(true);
    ObjFunction* fn = compile(src->chars, d != NULL ? m->path->chars : "<string>", m, false);
    compilerSetQuiet(false);
    bool ok;
    if (fn == NULL) {
        ok = vm_raise(syntaxError, "%s", compilerLastError());
    } else {
        ok = vm_runModuleFunction(fn, m);
    }
    if (d != NULL) tableAddAll(&m->globals, &d->table);   /* what it defined, even when it failed */
    vm_popRoot();
    if (!ok) return false;
    RETURN(NIL_VAL);
}

/* ---------------- Error class ---------------- */

NATIVE(n_error_init) {
    ObjInstance* self = AS_INSTANCE(args[0]);
    Value msg = argc > 1 ? args[1] : OBJ_VAL(copyString("", 0));
    if (!IS_STRING(msg)) {
        ObjString* s = vm_toString(msg);
        if (!s) return false;
        msg = OBJ_VAL(s);
    }
    vm_pushRoot(msg);   /* the key below is a new string: an allocation that can collect */
    ObjString* key = cstr("message");
    vm_pushRoot(OBJ_VAL(key));
    tableSetStr(&self->fields, key, msg);
    vm_popRoot();
    vm_popRoot();
    RETURN(NIL_VAL);
}

NATIVE(n_error_str) {
    UNUSED;
    Value m;
    if (tableGetStr(&AS_INSTANCE(args[0])->fields, cstr("message"), &m)) {
        ObjString* s = vm_toString(m);
        if (!s) return false;
        RETURN(OBJ_VAL(s));
    }
    RETURN(OBJ_VAL(copyString("", 0)));
}

/* ------------------------------------------------------------------ */
/* string methods                                                      */
/* ------------------------------------------------------------------ */

#define SELF_STR (AS_STRING(args[0]))

static int mapCase(int cp, bool upper) {
    if (upper) {
        if (cp >= 'a' && cp <= 'z') return cp - 32;
        if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 32;
        if (cp == 0x131) return 'I';           /* ı -> I */
        if (cp >= 0x100 && cp <= 0x17F && (cp & 1) && cp != 0x131 && cp != 0x138 && cp != 0x149) {
            if ((cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E)) return cp;
            return cp - 1;
        }
        if (cp >= 0x139 && cp <= 0x148 && !(cp & 1)) return cp - 1;
        if (cp >= 0x179 && cp <= 0x17E && !(cp & 1)) return cp - 1;
        if (cp >= 0x3B1 && cp <= 0x3C9 && cp != 0x3C2) return cp - 32;
        if (cp >= 0x430 && cp <= 0x44F) return cp - 32;
        return cp;
    }
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 32;
    if (cp == 0x130) return 'i';               /* İ -> i */
    if (cp >= 0x100 && cp <= 0x17F && !(cp & 1) && cp != 0x130 && cp != 0x138) {
        if ((cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E)) return cp;
        return cp + 1;
    }
    if (cp >= 0x139 && cp <= 0x148 && (cp & 1)) return cp + 1;
    if (cp >= 0x179 && cp <= 0x17E && (cp & 1)) return cp + 1;
    if (cp >= 0x391 && cp <= 0x3A9) return cp + 32;
    if (cp >= 0x410 && cp <= 0x42F) return cp + 32;
    return cp;
}

int unicode_lower(int cp) { return mapCase(cp, false); }
int unicode_upper(int cp) { return mapCase(cp, true); }

static ObjString* caseMap(ObjString* s, int mode) {
    /* mode: 0 lower, 1 upper, 2 title, 3 capitalize */
    StrBuf sb;
    sb_init(&sb);
    bool startWord = true;
    bool first = true;
    for (int i = 0; i < s->length;) {
        int cp;
        int n = utf8Decode(s->chars + i, s->length - i, &cp);
        int out;
        if (mode == 0) out = mapCase(cp, false);
        else if (mode == 1) out = mapCase(cp, true);
        else if (mode == 2) out = mapCase(cp, startWord);
        else out = mapCase(cp, first);
        char buf[4];
        int m = utf8Encode(out, buf);
        sb_append(&sb, buf, m);
        bool alpha = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp >= 0xC0;
        startWord = !alpha;
        first = false;
        i += n;
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    return r;
}

/* str.encode(encoding="utf-8", errors="strict") -> list of byte ints */
NATIVE(s_encode) {
    ObjString* s = SELF_STR;
    Value encV = argc > 1 ? args[1] : NIL_VAL, errV = argc > 2 ? args[2] : NIL_VAL;
    if (argc <= 1) getKwarg("encoding", &encV);
    if (argc <= 2) getKwarg("errors", &errV);
    TextEncoding enc;
    ErrorMode mode;
    if (!parseEncoding(encV, &enc) || !parseErrors(errV, &mode)) return false;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    int pos = 0;
    for (int i = 0; i < s->length; pos++) {
        int cp;
        int n = utf8Decode(s->chars + i, s->length - i, &cp);
        if (enc == ENC_UTF8) {
            for (int k = 0; k < n; k++) listAppend(l, INT_VAL((unsigned char)s->chars[i + k]));
        } else {
            int limit = enc == ENC_ASCII ? 0x80 : 0x100;
            if (cp < limit) {
                listAppend(l, INT_VAL(cp));
            } else if (mode == ERRORS_REPLACE) {
                listAppend(l, INT_VAL('?'));
            } else if (mode == ERRORS_STRICT) {
                vm_popRoot();
                char shown[16];
                snprintf(shown, sizeof shown, cp < 0x100 ? "\\x%02x" : cp < 0x10000 ? "\\u%04x" : "\\U%08x", cp);
                return vm_raise(unicodeEncodeError, "'%s' codec can't encode character '%s' in position %d: ordinal not in range(%d)",
                                encodingName(enc), shown, pos, limit);
            }
        }
        i += n;
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(s_upper) { UNUSED; RETURN(OBJ_VAL(caseMap(SELF_STR, 1))); }
NATIVE(s_lower) { UNUSED; RETURN(OBJ_VAL(caseMap(SELF_STR, 0))); }
NATIVE(s_title) { UNUSED; RETURN(OBJ_VAL(caseMap(SELF_STR, 2))); }
NATIVE(s_capitalize) {
    UNUSED;
    ObjString* low = caseMap(SELF_STR, 0);
    vm_pushRoot(OBJ_VAL(low));
    ObjString* r = caseMap(low, 3);
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

static bool inChars(char c, const char* set, int setLen) {
    if (set == NULL) return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    return memchr(set, c, setLen) != NULL;
}

static bool stripImpl(int argc, Value* args, Value* result, bool left, bool right) {
    ObjString* s = SELF_STR;
    const char* set = NULL;
    int setLen = 0;
    if (argc > 1 && IS_STRING(args[1])) { set = AS_CSTRING(args[1]); setLen = AS_STRING(args[1])->length; }
    int a = 0, b = s->length;
    if (left) while (a < b && inChars(s->chars[a], set, setLen)) a++;
    if (right) while (b > a && inChars(s->chars[b - 1], set, setLen)) b--;
    RETURN(OBJ_VAL(copyString(s->chars + a, b - a)));
}

NATIVE(s_strip) { return stripImpl(argc, args, result, true, true); }
NATIVE(s_lstrip) { return stripImpl(argc, args, result, true, false); }
NATIVE(s_rstrip) { return stripImpl(argc, args, result, false, true); }

NATIVE(s_split) {
    ObjString* s = SELF_STR;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    int64_t maxsplit = -1;
    if (argc > 2 && !argInt(args[2], "split", 2, &maxsplit)) { vm_popRoot(); return false; }
    if (argc < 2 || IS_NIL(args[1])) {
        int i = 0;
        int splits = 0;
        while (i < s->length) {
            while (i < s->length && inChars(s->chars[i], NULL, 0)) i++;
            if (i >= s->length) break;
            int start = i;
            if (maxsplit >= 0 && splits >= maxsplit) {
                int end = s->length;
                while (end > start && inChars(s->chars[end - 1], NULL, 0)) end--;
                listAppend(l, OBJ_VAL(copyString(s->chars + start, end - start)));
                break;
            }
            while (i < s->length && !inChars(s->chars[i], NULL, 0)) i++;
            listAppend(l, OBJ_VAL(copyString(s->chars + start, i - start)));
            splits++;
        }
    } else {
        ObjString* sep;
        if (!argString(args[1], "split", 1, &sep)) { vm_popRoot(); return false; }
        if (sep->length == 0) { vm_popRoot(); return vm_raise(vm.valueError, "empty separator"); }
        int start = 0;
        int splits = 0;
        for (int i = 0; i + sep->length <= s->length;) {
            if ((maxsplit < 0 || splits < maxsplit) && memcmp(s->chars + i, sep->chars, sep->length) == 0) {
                listAppend(l, OBJ_VAL(copyString(s->chars + start, i - start)));
                i += sep->length;
                start = i;
                splits++;
            } else {
                i++;
            }
        }
        listAppend(l, OBJ_VAL(copyString(s->chars + start, s->length - start)));
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(s_splitlines) {
    UNUSED;
    ObjString* s = SELF_STR;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    int start = 0;
    for (int i = 0; i < s->length; i++) {
        if (s->chars[i] == '\n' || s->chars[i] == '\r') {
            listAppend(l, OBJ_VAL(copyString(s->chars + start, i - start)));
            if (s->chars[i] == '\r' && i + 1 < s->length && s->chars[i + 1] == '\n') i++;
            start = i + 1;
        }
    }
    if (start < s->length) listAppend(l, OBJ_VAL(copyString(s->chars + start, s->length - start)));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(s_join) {
    UNUSED;
    ObjString* sep = SELF_STR;
    ObjList* l;
    if (!vm_iterToList(args[1], &l)) return false;
    vm_pushRoot(OBJ_VAL(l));
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < l->items.count; i++) {
        if (i) sb_append(&sb, sep->chars, sep->length);
        Value v = l->items.values[i];
        if (!IS_STRING(v)) {
            sb_free(&sb);
            vm_popRoot();
            return vm_raise(vm.typeError, "join() expected str items, found %s", valueTypeName(v));
        }
        sb_append(&sb, AS_CSTRING(v), AS_STRING(v)->length);
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(s_replace) {
    ObjString* s = SELF_STR;
    ObjString *from, *to;
    if (!argString(args[1], "replace", 1, &from) || !argString(args[2], "replace", 2, &to)) return false;
    int64_t count = -1;
    if (argc > 3 && !argInt(args[3], "replace", 3, &count)) return false;
    if (from->length == 0) RETURN(OBJ_VAL(s));
    StrBuf sb;
    sb_init(&sb);
    int i = 0;
    int64_t done = 0;
    while (i < s->length) {
        if ((count < 0 || done < count) && i + from->length <= s->length && memcmp(s->chars + i, from->chars, from->length) == 0) {
            sb_append(&sb, to->chars, to->length);
            i += from->length;
            done++;
        } else {
            sb_putc(&sb, s->chars[i++]);
        }
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

static int findBytesIn(ObjString* h, ObjString* n, int from, int to) {
    for (int i = from; i + n->length <= to; i++)
        if (memcmp(h->chars + i, n->chars, n->length) == 0) return i;
    return -1;
}

static int findBytes(ObjString* h, ObjString* n, int from) { return findBytesIn(h, n, from, h->length); }

/* the optional start and end arguments of find, count, startswith...: code point indices with
   slice rules (negative from the end, clamped, nil for none), as byte offsets into s */
static bool strSpan(ObjString* s, int argc, Value* args, int first, const char* fname, int* from, int* to) {
    int64_t n = s->cpLength, idx[2] = {0, n};
    for (int k = 0; k < 2; k++) {
        if (first + k >= argc || IS_NIL(args[first + k])) continue;
        if (!IS_INT(args[first + k]))
            return vm_raise(vm.typeError, "%s(): slice indices must be integers or None", fname);
        int64_t v = AS_INT(args[first + k]);
        if (v < 0) v += n;
        if (v < 0) v = 0;
        if (v > n) v = n;
        idx[k] = v;
    }
    *from = utf8Offset(s, idx[0]);
    *to = idx[1] < idx[0] ? *from : utf8Offset(s, idx[1]);
    return true;
}

NATIVE(s_find) {
    ObjString* sub;
    int from, to;
    if (!argString(args[1], "find", 1, &sub) || !strSpan(SELF_STR, argc, args, 2, "find", &from, &to)) return false;
    int pos = findBytesIn(SELF_STR, sub, from, to);
    if (pos < 0) RETURN(INT_VAL(-1));
    RETURN(INT_VAL(utf8Count(SELF_STR->chars, pos)));
}

NATIVE(s_index) {
    ObjString* sub;
    int from, to;
    if (!argString(args[1], "index", 1, &sub) || !strSpan(SELF_STR, argc, args, 2, "index", &from, &to)) return false;
    int pos = findBytesIn(SELF_STR, sub, from, to);
    if (pos < 0) return vm_raise(vm.valueError, "substring not found");
    RETURN(INT_VAL(utf8Count(SELF_STR->chars, pos)));
}

NATIVE(s_count) {
    ObjString* sub;
    int from, to;
    if (!argString(args[1], "count", 1, &sub) || !strSpan(SELF_STR, argc, args, 2, "count", &from, &to)) return false;
    if (sub->length == 0) RETURN(INT_VAL(utf8Count(SELF_STR->chars + from, to - from) + 1));
    int64_t c = 0;
    int pos = from;
    while ((pos = findBytesIn(SELF_STR, sub, pos, to)) >= 0) { c++; pos += sub->length; }
    RETURN(INT_VAL(c));
}



typedef int (*CharPred)(int);
static bool allChars(ObjString* s, CharPred pred) {
    if (s->length == 0) return false;
    for (int i = 0; i < s->length; i++) {
        unsigned char c = (unsigned char)s->chars[i];
        if (c >= 0x80) {
            if (pred == isalpha || pred == isalnum) continue;  /* treat non-ASCII letters as alpha */
            return false;
        }
        if (!pred(c)) return false;
    }
    return true;
}

NATIVE(s_isdigit) { UNUSED; RETURN(BOOL_VAL(allChars(SELF_STR, isdigit))); }
NATIVE(s_isalpha) { UNUSED; RETURN(BOOL_VAL(allChars(SELF_STR, isalpha))); }
NATIVE(s_isalnum) { UNUSED; RETURN(BOOL_VAL(allChars(SELF_STR, isalnum))); }
NATIVE(s_isspace) { UNUSED; RETURN(BOOL_VAL(allChars(SELF_STR, isspace))); }
NATIVE(s_isupper) {
    UNUSED;
    ObjString* up = caseMap(SELF_STR, 1);
    ObjString* low = caseMap(SELF_STR, 0);
    RETURN(BOOL_VAL(up == SELF_STR && low != SELF_STR));
}
NATIVE(s_islower) {
    UNUSED;
    ObjString* up = caseMap(SELF_STR, 1);
    ObjString* low = caseMap(SELF_STR, 0);
    RETURN(BOOL_VAL(low == SELF_STR && up != SELF_STR));
}

static bool padImpl(int argc, Value* args, Value* result, int mode, const char* name) {
    ObjString* s = SELF_STR;
    int64_t width;
    if (!argInt(args[1], name, 1, &width)) return false;
    const char* fill = " ";
    int fillLen = 1;
    if (argc > 2) {
        ObjString* f;
        if (!argString(args[2], name, 2, &f)) return false;
        if (f->cpLength != 1) return vm_raise(vm.typeError, "fill character must be exactly one character");
        fill = f->chars;
        fillLen = f->length;
    }
    int64_t pad = width - s->cpLength;
    if (pad <= 0) RETURN(OBJ_VAL(s));
    int64_t left = mode == 0 ? 0 : mode == 1 ? pad : pad / 2;
    int64_t right = pad - left;
    StrBuf sb;
    sb_init(&sb);
    for (int64_t i = 0; i < left; i++) sb_append(&sb, fill, fillLen);
    sb_append(&sb, s->chars, s->length);
    for (int64_t i = 0; i < right; i++) sb_append(&sb, fill, fillLen);
    ObjString* r = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

NATIVE(s_ljust) { return padImpl(argc, args, result, 0, "ljust"); }
NATIVE(s_rjust) { return padImpl(argc, args, result, 1, "rjust"); }
NATIVE(s_center) { return padImpl(argc, args, result, 2, "center"); }

NATIVE(s_zfill) {
    UNUSED;
    ObjString* s = SELF_STR;
    int64_t width;
    if (!argInt(args[1], "zfill", 1, &width)) return false;
    int64_t pad = width - s->cpLength;
    if (pad <= 0) RETURN(OBJ_VAL(s));
    StrBuf sb;
    sb_init(&sb);
    int i = 0;
    if (s->length > 0 && (s->chars[0] == '-' || s->chars[0] == '+')) { sb_putc(&sb, s->chars[0]); i = 1; }
    for (int64_t k = 0; k < pad; k++) sb_putc(&sb, '0');
    sb_append(&sb, s->chars + i, s->length - i);
    ObjString* r = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

NATIVE(s_chars) {
    UNUSED;
    ObjString* s = SELF_STR;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < s->length;) {
        int cp;
        int n = utf8Decode(s->chars + i, s->length - i, &cp);
        listAppend(l, OBJ_VAL(copyString(s->chars + i, n)));
        i += n;
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(s_format) {
    /* "{} and {}".format(a, b)  /  "{0} {name}".format(x, name=y) */
    ObjString* s = SELF_STR;
    StrBuf sb;
    sb_init(&sb);
    int auto_idx = 1;
    for (int i = 0; i < s->length; i++) {
        char c = s->chars[i];
        if (c == '{' && i + 1 < s->length && s->chars[i + 1] == '{') { sb_putc(&sb, '{'); i++; continue; }
        if (c == '}' && i + 1 < s->length && s->chars[i + 1] == '}') { sb_putc(&sb, '}'); i++; continue; }
        if (c != '{') { sb_putc(&sb, c); continue; }
        int j = i + 1;
        while (j < s->length && s->chars[j] != '}') j++;
        if (j >= s->length) { sb_free(&sb); return vm_raise(vm.valueError, "unmatched '{' in format string"); }
        char key[128];
        int klen = j - i - 1;
        if (klen > 127) klen = 127;
        memcpy(key, s->chars + i + 1, klen);
        key[klen] = '\0';
        Value v;
        if (klen == 0) {
            if (auto_idx >= argc) { sb_free(&sb); return vm_raise(vm.indexError, "not enough arguments for format string"); }
            v = args[auto_idx++];
        } else if (isdigit((unsigned char)key[0])) {
            int idx = atoi(key) + 1;
            if (idx >= argc) { sb_free(&sb); return vm_raise(vm.indexError, "format index %d out of range", idx - 1); }
            v = args[idx];
        } else if (!getKwarg(key, &v)) {
            sb_free(&sb);
            return vm_raise(vm.keyError, "'%s'", key);
        }
        ObjString* str = vm_toString(v);
        if (!str) { sb_free(&sb); return false; }
        sb_append(&sb, str->chars, str->length);
        i = j;
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

/* ------------------------------------------------------------------ */
/* list methods                                                        */
/* ------------------------------------------------------------------ */

#define SELF_LIST (AS_LIST(args[0]))

NATIVE(l_append) { UNUSED; writeValueArray(&SELF_LIST->items, args[1]); RETURN(NIL_VAL); }

NATIVE(l_pop) {
    ObjList* l = SELF_LIST;
    if (l->items.count == 0) return vm_raise(vm.indexError, "pop from empty list");
    int64_t i = l->items.count - 1;
    if (argc > 1) {
        if (!argInt(args[1], "pop", 1, &i)) return false;
        if (i < 0) i += l->items.count;
        if (i < 0 || i >= l->items.count) return vm_raise(vm.indexError, "pop index out of range");
    }
    Value v = l->items.values[i];
    memmove(&l->items.values[i], &l->items.values[i + 1], sizeof(Value) * (l->items.count - i - 1));
    l->items.count--;
    RETURN(v);
}

NATIVE(l_insert) {
    UNUSED;
    ObjList* l = SELF_LIST;
    int64_t i;
    if (!argInt(args[1], "insert", 1, &i)) return false;
    if (i < 0) i += l->items.count;
    if (i < 0) i = 0;
    if (i > l->items.count) i = l->items.count;
    writeValueArray(&l->items, NIL_VAL);
    memmove(&l->items.values[i + 1], &l->items.values[i], sizeof(Value) * (l->items.count - 1 - i));
    l->items.values[i] = args[2];
    RETURN(NIL_VAL);
}

NATIVE(l_index) {
    UNUSED;
    ObjList* l = SELF_LIST;
    for (int i = 0; i < l->items.count; i++) {
        bool eq;
        if (!vm_equals(l->items.values[i], args[1], &eq)) return false;
        if (eq) RETURN(INT_VAL(i));
    }
    return vm_raise(vm.valueError, "value not in list");
}

NATIVE(l_remove) {
    UNUSED;
    ObjList* l = SELF_LIST;
    for (int i = 0; i < l->items.count; i++) {
        bool eq;
        if (!vm_equals(l->items.values[i], args[1], &eq)) return false;
        if (eq) {
            memmove(&l->items.values[i], &l->items.values[i + 1], sizeof(Value) * (l->items.count - i - 1));
            l->items.count--;
            RETURN(NIL_VAL);
        }
    }
    return vm_raise(vm.valueError, "list.remove(x): x not in list");
}

NATIVE(l_count) {
    UNUSED;
    ObjList* l = SELF_LIST;
    int64_t c = 0;
    for (int i = 0; i < l->items.count; i++) {
        bool eq;
        if (!vm_equals(l->items.values[i], args[1], &eq)) return false;
        if (eq) c++;
    }
    RETURN(INT_VAL(c));
}

NATIVE(l_extend) {
    UNUSED;
    ObjList* src;
    if (!vm_iterToList(args[1], &src)) return false;
    vm_pushRoot(OBJ_VAL(src));
    int n = src->items.count;
    for (int i = 0; i < n; i++) writeValueArray(&SELF_LIST->items, src->items.values[i]);
    vm_popRoot();
    RETURN(NIL_VAL);
}

NATIVE(l_clear) { UNUSED; SELF_LIST->items.count = 0; RETURN(NIL_VAL); }

NATIVE(l_copy) {
    UNUSED;
    ObjList* r = newList();
    vm_pushRoot(OBJ_VAL(r));
    for (int i = 0; i < SELF_LIST->items.count; i++) listAppend(r, SELF_LIST->items.values[i]);
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(l_reverse) {
    UNUSED;
    ObjList* l = SELF_LIST;
    for (int i = 0, j = l->items.count - 1; i < j; i++, j--) {
        Value t = l->items.values[i];
        l->items.values[i] = l->items.values[j];
        l->items.values[j] = t;
    }
    RETURN(NIL_VAL);
}

NATIVE(l_sort) {
    UNUSED;
    Value key = NIL_VAL, rev = NIL_VAL;
    getKwarg("key", &key);
    getKwarg("reverse", &rev);
    if (!sortList(SELF_LIST, key, !isFalsey(rev))) return false;
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* dict methods                                                        */
/* ------------------------------------------------------------------ */

#define SELF_DICT (AS_DICT(args[0]))

NATIVE(d_keys) {
    UNUSED;
    Table* t = &SELF_DICT->table;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < t->entryCount; i++) if (t->entries[i].live) listAppend(l, t->entries[i].key);
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(d_values) {
    UNUSED;
    Table* t = &SELF_DICT->table;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < t->entryCount; i++) if (t->entries[i].live) listAppend(l, t->entries[i].value);
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(d_items) {
    UNUSED;
    Table* t = &SELF_DICT->table;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < t->entryCount; i++) {
        if (!t->entries[i].live) continue;
        Value items[2] = {t->entries[i].key, t->entries[i].value};
        ObjTuple* p = newTuple(2, items);
        listAppend(l, OBJ_VAL(p));
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(d_get) {
    Value v;
    if (isHashable(args[1]) && tableGet(&SELF_DICT->table, args[1], &v)) RETURN(v);
    RETURN(argc > 2 ? args[2] : NIL_VAL);
}

NATIVE(d_pop) {
    Value v;
    if (isHashable(args[1]) && tableGet(&SELF_DICT->table, args[1], &v)) {
        tableDelete(&SELF_DICT->table, args[1]);
        RETURN(v);
    }
    if (argc > 2) RETURN(args[2]);
    ObjString* r = vm_repr(args[1]);
    return vm_raise(vm.keyError, "%s", r ? r->chars : "?");
}

NATIVE(d_setdefault) {
    Value v;
    if (!isHashable(args[1])) return vm_raise(vm.typeError, "unhashable type: '%s'", valueTypeName(args[1]));
    if (tableGet(&SELF_DICT->table, args[1], &v)) RETURN(v);
    Value def = argc > 2 ? args[2] : NIL_VAL;
    tableSet(&SELF_DICT->table, args[1], def);
    RETURN(def);
}

NATIVE(d_update) {
    if (argc > 1 && !addToDict(SELF_DICT, args[1], "update")) return false;
    if (vm.kwargs) tableAddAll(&vm.kwargs->table, &SELF_DICT->table);
    RETURN(NIL_VAL);
}

NATIVE(d_clear) { UNUSED; freeTable(&SELF_DICT->table); RETURN(NIL_VAL); }

NATIVE(d_copy) {
    UNUSED;
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    tableAddAll(&SELF_DICT->table, &d->table);
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

/* ------------------------------------------------------------------ */
/* registration                                                        */
/* ------------------------------------------------------------------ */

/* property(fget=nil, fset=nil): managed attributes, usable as a decorator */
NATIVE(p_init) {
    ObjInstance* self = AS_INSTANCE(args[0]);
    Value fget = argc > 1 ? args[1] : NIL_VAL;
    Value fset = argc > 2 ? args[2] : NIL_VAL;
    Value v;
    if (getKwarg("fget", &v)) fget = v;
    if (getKwarg("fset", &v)) fset = v;
    tableSetStr(&self->fields, vm.fgetString, fget);
    tableSetStr(&self->fields, vm.fsetString, fset);
    RETURN(NIL_VAL);
}

static bool copyProperty(Value self, Value fget, Value fset, Value* result) {
    Value args[2] = {fget, fset};
    return vm_call(OBJ_VAL(vm.propertyClass), 2, args, result);
}

static Value propField(Value self, ObjString* name) {
    Value v = NIL_VAL;
    tableGetStr(&AS_INSTANCE(self)->fields, name, &v);
    return v;
}

NATIVE(p_setter) {
    UNUSED;
    return copyProperty(args[0], propField(args[0], vm.fgetString), args[1], result);
}

NATIVE(p_getter) {
    UNUSED;
    return copyProperty(args[0], args[1], propField(args[0], vm.fsetString), result);
}

static ObjClass* errorSub(const char* name, ObjClass* base) {
    return defineNativeClass(&vm.builtins, name, base);
}

/* ------------------------------------------------------------------ */
/* more str methods                                                    */
/* ------------------------------------------------------------------ */

static int rfindBytesIn(ObjString* h, ObjString* n, int from, int to) {
    for (int i = to - n->length; i >= from; i--)
        if (memcmp(h->chars + i, n->chars, n->length) == 0) return i;
    return -1;
}

NATIVE(s_rfind) {
    ObjString* sub;
    int from, to;
    if (!argString(args[1], "rfind", 1, &sub) || !strSpan(SELF_STR, argc, args, 2, "rfind", &from, &to)) return false;
    int pos = rfindBytesIn(SELF_STR, sub, from, to);
    RETURN(INT_VAL(pos < 0 ? -1 : utf8Count(SELF_STR->chars, pos)));
}

NATIVE(s_rindex) {
    ObjString* sub;
    int from, to;
    if (!argString(args[1], "rindex", 1, &sub) || !strSpan(SELF_STR, argc, args, 2, "rindex", &from, &to)) return false;
    int pos = rfindBytesIn(SELF_STR, sub, from, to);
    if (pos < 0) return vm_raise(vm.valueError, "substring not found");
    RETURN(INT_VAL(utf8Count(SELF_STR->chars, pos)));
}

static bool partitionImpl(Value* args, Value* result, bool fromRight) {
    ObjString* s = SELF_STR;
    ObjString* sep;
    if (!argString(args[1], fromRight ? "rpartition" : "partition", 1, &sep)) return false;
    if (sep->length == 0) return vm_raise(vm.valueError, "empty separator");
    int pos = fromRight ? rfindBytesIn(s, sep, 0, s->length) : findBytes(s, sep, 0);
    Value parts[3];
    ObjString* empty = copyString("", 0);
    if (pos < 0) {
        parts[0] = fromRight ? OBJ_VAL(empty) : OBJ_VAL(s);
        parts[1] = OBJ_VAL(empty);
        parts[2] = fromRight ? OBJ_VAL(s) : OBJ_VAL(empty);
        RETURN(OBJ_VAL(newTuple(3, parts)));
    }
    ObjString* before = copyString(s->chars, pos);
    vm_pushRoot(OBJ_VAL(before));
    ObjString* after = copyString(s->chars + pos + sep->length, s->length - pos - sep->length);
    vm_pushRoot(OBJ_VAL(after));
    parts[0] = OBJ_VAL(before);
    parts[1] = OBJ_VAL(sep);
    parts[2] = OBJ_VAL(after);
    ObjTuple* t = newTuple(3, parts);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(s_partition) { UNUSED; return partitionImpl(args, result, false); }
NATIVE(s_rpartition) { UNUSED; return partitionImpl(args, result, true); }

/* rsplit(sep=nil, maxsplit=-1): like split, but the splits are counted from the right */
NATIVE(s_rsplit) {
    int64_t maxsplit = -1;
    if (argc > 2 && !argInt(args[2], "rsplit", 2, &maxsplit)) return false;
    Value mv;
    if (getKwarg("maxsplit", &mv) && !argInt(mv, "rsplit", 2, &maxsplit)) return false;
    ObjString* s = SELF_STR;
    ObjString* sep = NULL;
    Value sv = argc > 1 ? args[1] : NIL_VAL;
    getKwarg("sep", &sv);
    if (!IS_NIL(sv)) {
        if (!argString(sv, "rsplit", 1, &sep)) return false;
        if (sep->length == 0) return vm_raise(vm.valueError, "empty separator");
    }
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    int end = s->length, splits = 0;
    if (sep == NULL) {
        int i = s->length;
        while (i > 0) {
            while (i > 0 && inChars(s->chars[i - 1], NULL, 0)) i--;
            if (i == 0) break;
            end = i;
            if (maxsplit >= 0 && splits >= maxsplit) {
                int start = 0;
                while (start < end && inChars(s->chars[start], NULL, 0)) start++;
                listAppend(l, OBJ_VAL(copyString(s->chars + start, end - start)));
                break;
            }
            while (i > 0 && !inChars(s->chars[i - 1], NULL, 0)) i--;
            listAppend(l, OBJ_VAL(copyString(s->chars + i, end - i)));
            splits++;
        }
    } else {
        for (int i = s->length - sep->length; i >= 0;) {
            if ((maxsplit < 0 || splits < maxsplit) && memcmp(s->chars + i, sep->chars, sep->length) == 0) {
                listAppend(l, OBJ_VAL(copyString(s->chars + i + sep->length, end - i - sep->length)));
                end = i;
                i -= sep->length;
                splits++;
            } else {
                i--;
            }
        }
        listAppend(l, OBJ_VAL(copyString(s->chars, end)));
    }
    /* collected right to left */
    for (int i = 0, j = l->items.count - 1; i < j; i++, j--) {
        Value t = l->items.values[i];
        l->items.values[i] = l->items.values[j];
        l->items.values[j] = t;
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(s_removeprefix) {
    UNUSED;
    ObjString* s = SELF_STR;
    ObjString* p;
    if (!argString(args[1], "removeprefix", 1, &p)) return false;
    if (p->length <= s->length && memcmp(s->chars, p->chars, p->length) == 0)
        RETURN(OBJ_VAL(copyString(s->chars + p->length, s->length - p->length)));
    RETURN(args[0]);
}

NATIVE(s_removesuffix) {
    UNUSED;
    ObjString* s = SELF_STR;
    ObjString* p;
    if (!argString(args[1], "removesuffix", 1, &p)) return false;
    if (p->length > 0 && p->length <= s->length && memcmp(s->chars + s->length - p->length, p->chars, p->length) == 0)
        RETURN(OBJ_VAL(copyString(s->chars, s->length - p->length)));
    RETURN(args[0]);
}

NATIVE(s_swapcase) {
    UNUSED;
    ObjString* s = SELF_STR;
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < s->length;) {
        int cp;
        int n = utf8Decode(s->chars + i, s->length - i, &cp);
        int up = mapCase(cp, true);
        int out = up != cp ? up : mapCase(cp, false);
        char buf[4];
        sb_append(&sb, buf, utf8Encode(out, buf));
        i += n;
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

/* startswith/endswith (with a tuple of candidates) within the bytes [from, to) of s */
static bool affixMatch(ObjString* s, int from, int to, Value cand, bool end, const char* fname, bool* out) {
    if (IS_SEQ(cand)) {
        ObjList* l = AS_LIST(cand);
        *out = false;
        for (int i = 0; i < l->items.count && !*out; i++)
            if (!affixMatch(s, from, to, l->items.values[i], end, fname, out)) return false;
        return true;
    }
    ObjString* p;
    if (!argString(cand, fname, 1, &p)) return false;
    *out = p->length <= to - from &&
           memcmp(end ? s->chars + to - p->length : s->chars + from, p->chars, p->length) == 0;
    return true;
}

NATIVE(s_startswith2) {
    bool r;
    int from, to;
    if (!strSpan(SELF_STR, argc, args, 2, "startswith", &from, &to) ||
        !affixMatch(SELF_STR, from, to, args[1], false, "startswith", &r))
        return false;
    RETURN(BOOL_VAL(r));
}

NATIVE(s_endswith2) {
    bool r;
    int from, to;
    if (!strSpan(SELF_STR, argc, args, 2, "endswith", &from, &to) ||
        !affixMatch(SELF_STR, from, to, args[1], true, "endswith", &r))
        return false;
    RETURN(BOOL_VAL(r));
}

NATIVE(d_popitem) {
    UNUSED;
    Table* t = &SELF_DICT->table;
    for (int i = t->entryCount - 1; i >= 0; i--) {
        if (!t->entries[i].live) continue;
        Value pair[2] = {t->entries[i].key, t->entries[i].value};
        ObjTuple* r = newTuple(2, pair);   /* the dict still holds both */
        tableDelete(t, pair[0]);
        RETURN(OBJ_VAL(r));
    }
    return vm_raise(vm.keyError, "popitem(): dictionary is empty");
}

/* ------------------------------------------------------------------ */
/* staticmethod, classmethod, object and more builtins                 */
/* ------------------------------------------------------------------ */

NATIVE(wrap_init) {   /* staticmethod(f), classmethod(f) */
    UNUSED;
    tableSetStr(&AS_INSTANCE(args[0])->fields, cstr("__func__"), args[1]);
    RETURN(NIL_VAL);
}

NATIVE(object_init) { UNUSED; RETURN(NIL_VAL); }

/* object.__new__(cls): an instance whose __init__ has not run */
NATIVE(object_new) {
    UNUSED;
    if (!IS_CLASS(args[0])) return vm_raise(vm.typeError, "object.__new__(X): X is not a class");
    RETURN(OBJ_VAL(newInstance(AS_CLASS(args[0]))));
}

/* object.__setattr__(obj, name, value): stores the field itself, for a __setattr__ to call */
NATIVE(object_setattr) {
    UNUSED;
    ObjString* name;
    if (!IS_INSTANCE(args[0])) return vm_raise(vm.typeError, "object.__setattr__() needs an instance");
    if (!argString(args[1], "__setattr__", 2, &name)) return false;
    tableSetStr(&AS_INSTANCE(args[0])->fields, name, args[2]);
    RETURN(NIL_VAL);
}

NATIVE(n_divmod) {
    UNUSED;
    Value q, r;
    if (!vm_binaryOp(OP_FLOORDIV, args[0], args[1], &q)) return false;
    vm_pushRoot(q);
    bool ok = vm_binaryOp(OP_MOD, args[0], args[1], &r);
    if (!ok) { vm_popRoot(); return false; }
    vm_pushRoot(r);
    Value items[2] = {q, r};
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

static uint64_t mulMod(uint64_t a, uint64_t b, uint64_t m) {
#if defined(__SIZEOF_INT128__)
    return (uint64_t)((unsigned __int128)a * b % m);
#else
    uint64_t r = 0;
    a %= m;
    while (b) {   /* double and add, without overflow */
        if (b & 1) r = r >= m - a ? r - (m - a) : r + a;
        b >>= 1;
        a = a >= m - a ? a - (m - a) : a + a;
    }
    return r;
#endif
}

/* pow(base, exp[, mod]) */
NATIVE(n_pow) {
    if (argc < 3 || IS_NIL(args[2])) return vm_binaryOp(OP_POW, args[0], args[1], result);
    if (!IS_INT(args[0]) || !IS_INT(args[1]) || !IS_INT(args[2]))
        return vm_raise(vm.typeError, "pow() 3rd argument not allowed unless all arguments are integers");
    int64_t base = AS_INT(args[0]), exp = AS_INT(args[1]), mod = AS_INT(args[2]);
    if (mod == 0) return vm_raise(vm.valueError, "pow() 3rd argument cannot be 0");
    if (exp < 0) return vm_raise(vm.valueError, "pow() 2nd argument cannot be negative when 3rd argument specified");
    uint64_t m = mod < 0 ? (uint64_t)0 - (uint64_t)mod : (uint64_t)mod;
    int64_t bm = base % (int64_t)(m > INT64_MAX ? INT64_MAX : m);
    uint64_t b = bm < 0 ? (uint64_t)(bm + (int64_t)m) : (uint64_t)bm;
    uint64_t r = 1 % m;
    for (uint64_t e = (uint64_t)exp; e; e >>= 1) {
        if (e & 1) r = mulMod(r, b, m);
        b = mulMod(b, b, m);
    }
    int64_t out = (int64_t)r;
    if (mod < 0 && out != 0) out += mod;   /* takes the sign of mod, like Python */
    RETURN(INT_VAL(out));
}

static bool isSubclassOf(Value c, Value t, bool* out) {
    if (IS_SEQ(t)) {
        ObjList* l = AS_LIST(t);
        *out = false;
        for (int i = 0; i < l->items.count && !*out; i++)
            if (!isSubclassOf(c, l->items.values[i], out)) return false;
        return true;
    }
    if (IS_NATIVE(t)) {   /* int, str, ...: no class derives from them */
        *out = false;
        return true;
    }
    if (!IS_CLASS(t)) return vm_raise(vm.typeError, "issubclass() arg 2 must be a class or tuple of classes");
    *out = AS_CLASS(t) == vm.objectClass || classIsSubclass(AS_CLASS(c), AS_CLASS(t));
    return true;
}

NATIVE(n_issubclass) {
    UNUSED;
    if (!IS_CLASS(args[0])) return vm_raise(vm.typeError, "issubclass() arg 1 must be a class");
    bool r;
    if (!isSubclassOf(args[0], args[1], &r)) return false;
    RETURN(BOOL_VAL(r));
}

NATIVE(n_delattr) {
    UNUSED;
    ObjString* name;
    if (!argString(args[1], "delattr", 2, &name)) return false;
    if (IS_INSTANCE(args[0]) && tableDelete(&AS_INSTANCE(args[0])->fields, OBJ_VAL(name))) RETURN(NIL_VAL);
    if (IS_MODULE(args[0]) && tableDelete(&AS_MODULE(args[0])->globals, OBJ_VAL(name))) RETURN(NIL_VAL);
    return vm_raise(vm.attrError, "'%s' object has no attribute '%s'", valueTypeName(args[0]), name->chars);
}

static void addKeys(ObjDict* seen, Table* t) {
    for (int i = 0; i < t->entryCount; i++)
        if (t->entries[i].live && IS_STRING(t->entries[i].key)) tableSet(&seen->table, t->entries[i].key, NIL_VAL);
}

/* dir(obj): sorted attribute names */
NATIVE(n_dir) {
    UNUSED;
    Value v = args[0];
    ObjDict* seen = newDict();
    vm_pushRoot(OBJ_VAL(seen));
    ObjClass* k = NULL;
    if (IS_INSTANCE(v)) {
        addKeys(seen, &AS_INSTANCE(v)->fields);
        k = AS_INSTANCE(v)->klass;
    } else if (IS_CLASS(v)) {
        k = AS_CLASS(v);
    } else if (IS_MODULE(v)) {
        addKeys(seen, &AS_MODULE(v)->globals);
    } else if (IS_OBJ(v)) {
        switch (OBJ_TYPE(v)) {
            case OBJ_STRING: addKeys(seen, &vm.stringMethods); break;
            case OBJ_LIST: addKeys(seen, &vm.listMethods); break;
            case OBJ_DICT: addKeys(seen, &vm.dictMethods); break;
            case OBJ_TUPLE: addKeys(seen, &vm.tupleMethods); break;
            case OBJ_SET: addKeys(seen, &vm.setMethods); break;
            case OBJ_GENERATOR: addKeys(seen, &vm.generatorMethods); break;
            default: break;
        }
    }
    for (; k != NULL; k = k->superclass) addKeys(seen, &k->methods);
    ObjList* names = newList();
    vm_pushRoot(OBJ_VAL(names));
    for (int i = 0; i < seen->table.entryCount; i++)
        if (seen->table.entries[i].live) listAppend(names, seen->table.entries[i].key);
    bool ok = sortList(names, NIL_VAL, false);
    vm_popRoot();
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(names));
}

/* vars(obj): a dict of its attributes */
NATIVE(n_vars) {
    UNUSED;
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    if (IS_INSTANCE(args[0])) tableAddAll(&AS_INSTANCE(args[0])->fields, &d->table);
    else if (IS_MODULE(args[0])) tableAddAll(&AS_MODULE(args[0])->globals, &d->table);
    else if (IS_CLASS(args[0])) tableAddAll(&AS_CLASS(args[0])->methods, &d->table);
    else { vm_popRoot(); return vm_raise(vm.typeError, "vars() argument must have attributes"); }
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

NATIVE(n_format) {
    ObjString* spec = NULL;
    if (argc > 1 && !argString(args[1], "format", 2, &spec)) return false;
    ObjString* s = vm_format(args[0], spec);
    if (!s) return false;
    RETURN(OBJ_VAL(s));
}

void initBuiltins(void) {
    Table* b = &vm.builtins;
    vm.sliceClass = defineNativeClass(b, "slice", NULL);
    vm_addObjRoot((Obj**)&vm.sliceClass);
    defineNative(&vm.sliceClass->methods, "__init__", slice_init, 2, 4);
    defineNative(&vm.sliceClass->methods, "indices", slice_indices, 2, 2);
    defineNative(&vm.sliceClass->methods, "__repr__", slice_repr, 1, 1);
    defineNative(&vm.sliceClass->methods, "__eq__", slice_eq, 2, 2);
    defineNative(b, "__copper_slice__", n_copper_slice, 3, 3);
    defineNative(b, "__import__", n_import, 1, 1);
    defineNative(b, "__copper_signature__", n_copper_signature, 1, 1);
    vm.propertyClass = defineNativeClass(b, "property", NULL);
    defineNative(&vm.propertyClass->methods, "__init__", p_init, 1, 3);
    defineNative(&vm.propertyClass->methods, "setter", p_setter, 2, 2);
    defineNative(&vm.propertyClass->methods, "getter", p_getter, 2, 2);
    defineNative(b, "print", n_print, 0, -1);
    defineNative(b, "input", n_input, 0, 1);
    defineNative(b, "len", n_len, 1, 1);
    defineNative(b, "str", n_str, 0, 3);
    defineNative(b, "repr", n_repr, 1, 1);
    defineNative(b, "int", n_int, 0, 2);
    defineNative(b, "float", n_float, 0, 1);
    defineNative(b, "bool", n_bool, 0, 1);
    defineNative(b, "type", n_type, 1, 1);
    defineNative(b, "range", n_range, 1, 3);
    defineNative(b, "list", n_list, 0, 1);
    defineNative(b, "dict", n_dict, 0, 1);
    defineNative(b, "abs", n_abs, 1, 1);
    defineNative(b, "min", n_min, 1, -1);
    defineNative(b, "max", n_max, 1, -1);
    defineNative(b, "sum", n_sum, 1, 2);
    defineNative(b, "round", n_round, 1, 2);
    defineNative(b, "sorted", n_sorted, 1, 1);
    defineNative(b, "reversed", n_reversed, 1, 1);
    defineNative(b, "enumerate", n_enumerate, 1, 2);
    defineNative(b, "zip", n_zip, 0, -1);
    defineNative(b, "map", n_map, 2, 2);
    defineNative(b, "filter", n_filter, 2, 2);
    defineNative(b, "any", n_any, 1, 1);
    defineNative(b, "all", n_all, 1, 1);
    defineNative(b, "chr", n_chr, 1, 1);
    defineNative(b, "ord", n_ord, 1, 1);
    defineNative(b, "hex", n_hex, 1, 1);
    defineNative(b, "bin", n_bin, 1, 1);
    defineNative(b, "oct", n_oct, 1, 1);
    defineNative(b, "isinstance", n_isinstance, 2, 2);
    defineNative(b, "hasattr", n_hasattr, 2, 2);
    defineNative(b, "getattr", n_getattr, 2, 3);
    defineNative(b, "setattr", n_setattr, 3, 3);
    defineNative(b, "callable", n_callable, 1, 1);
    defineNative(b, "id", n_id, 1, 1);
    defineNative(b, "hash", n_hash, 1, 1);
    defineNative(b, "exit", n_exit, 0, 1);
    defineNative(b, "iter", n_iter, 1, 1);
    defineNative(b, "globals", n_globals, 0, 0);
    defineNative(b, "exec", n_exec, 1, 2);
    defineNative(b, "read_file", n_read_file, 1, 1);
    defineNative(b, "write_file", n_write_file, 2, 2);
    defineNative(b, "append_file", n_append_file, 2, 2);
    defineNative(b, "file_exists", n_file_exists, 1, 1);

    /* BaseException: Exception (Error) and the ones that are not errors (KeyboardInterrupt) */
    ObjClass* baseException = errorSub("BaseException", NULL);
    defineNative(&baseException->methods, "__init__", n_error_init, 1, 2);
    defineNative(&baseException->methods, "__str__", n_error_str, 1, 1);
    vm.errorClass = errorSub("Error", baseException);
    defineValue(b, "Exception", OBJ_VAL(vm.errorClass));  /* Python alias */
    vm.typeError = errorSub("TypeError", vm.errorClass);
    vm.valueError = errorSub("ValueError", vm.errorClass);
    vm.indexError = errorSub("IndexError", vm.errorClass);
    vm.keyError = errorSub("KeyError", vm.errorClass);
    vm.zeroDivError = errorSub("ZeroDivisionError", vm.errorClass);
    vm.nameError = errorSub("NameError", vm.errorClass);
    vm.attrError = errorSub("AttributeError", vm.errorClass);
    vm.ioError = errorSub("IOError", vm.errorClass);
    vm.importError = errorSub("ImportError", vm.errorClass);
    vm.assertError = errorSub("AssertionError", vm.errorClass);
    vm.recursionError = errorSub("RecursionError", vm.errorClass);
    vm.stopIteration = errorSub("StopIteration", vm.errorClass);
    /* not an Exception: `except Exception` lets Ctrl-C through, as in Python */
    vm.keyboardInterrupt = errorSub("KeyboardInterrupt", baseException);
    defineValue(b, "RuntimeError", OBJ_VAL(errorSub("RuntimeError", vm.errorClass)));
    syntaxError = errorSub("SyntaxError", vm.errorClass);
    vm_addObjRoot((Obj**)&syntaxError);
    ObjClass* unicodeError = errorSub("UnicodeError", vm.valueError);
    unicodeEncodeError = errorSub("UnicodeEncodeError", unicodeError);
    unicodeDecodeError = errorSub("UnicodeDecodeError", unicodeError);
    vm_addObjRoot((Obj**)&unicodeEncodeError);
    vm_addObjRoot((Obj**)&unicodeDecodeError);
    initCollections();
    initFileIO();
    vm.staticMethodClass = defineNativeClass(b, "staticmethod", NULL);
    defineNative(&vm.staticMethodClass->methods, "__init__", wrap_init, 2, 2);
    vm.classMethodClass = defineNativeClass(b, "classmethod", NULL);
    defineNative(&vm.classMethodClass->methods, "__init__", wrap_init, 2, 2);
    vm.objectClass = defineNativeClass(b, "object", NULL);
    defineNative(&vm.objectClass->methods, "__init__", object_init, 1, 1);
    defineNative(&vm.objectClass->methods, "__setattr__", object_setattr, 3, 3);
    defineNative(&vm.objectClass->methods, "__new__", object_new, 1, -1);
    defineNative(b, "divmod", n_divmod, 2, 2);
    defineNative(b, "pow", n_pow, 2, 3);
    defineNative(b, "issubclass", n_issubclass, 2, 2);
    defineNative(b, "delattr", n_delattr, 2, 2);
    defineNative(b, "dir", n_dir, 1, 1);
    defineNative(b, "vars", n_vars, 1, 1);
    defineNative(b, "format", n_format, 1, 2);

    Table* s = &vm.stringMethods;
    defineNative(s, "upper", s_upper, 1, 1);
    defineNative(s, "encode", s_encode, 1, 3);
    defineNative(s, "lower", s_lower, 1, 1);
    defineNative(s, "title", s_title, 1, 1);
    defineNative(s, "capitalize", s_capitalize, 1, 1);
    defineNative(s, "strip", s_strip, 1, 2);
    defineNative(s, "lstrip", s_lstrip, 1, 2);
    defineNative(s, "rstrip", s_rstrip, 1, 2);
    defineNative(s, "split", s_split, 1, 3);
    defineNative(s, "splitlines", s_splitlines, 1, 1);
    defineNative(s, "join", s_join, 2, 2);
    defineNative(s, "replace", s_replace, 3, 4);
    defineNative(s, "find", s_find, 2, 4);
    defineNative(s, "index", s_index, 2, 4);
    defineNative(s, "count", s_count, 2, 4);
    defineNative(s, "startswith", s_startswith2, 2, 4);
    defineNative(s, "endswith", s_endswith2, 2, 4);
    defineNative(s, "rfind", s_rfind, 2, 4);
    defineNative(s, "rindex", s_rindex, 2, 4);
    defineNative(s, "partition", s_partition, 2, 2);
    defineNative(s, "rpartition", s_rpartition, 2, 2);
    defineNative(s, "rsplit", s_rsplit, 1, 3);
    defineNative(s, "removeprefix", s_removeprefix, 2, 2);
    defineNative(s, "removesuffix", s_removesuffix, 2, 2);
    defineNative(s, "swapcase", s_swapcase, 1, 1);
    defineNative(s, "casefold", s_lower, 1, 1);
    defineNative(s, "isnumeric", s_isdigit, 1, 1);
    defineNative(s, "isdecimal", s_isdigit, 1, 1);
    defineNative(s, "isdigit", s_isdigit, 1, 1);
    defineNative(s, "isalpha", s_isalpha, 1, 1);
    defineNative(s, "isalnum", s_isalnum, 1, 1);
    defineNative(s, "isspace", s_isspace, 1, 1);
    defineNative(s, "isupper", s_isupper, 1, 1);
    defineNative(s, "islower", s_islower, 1, 1);
    defineNative(s, "ljust", s_ljust, 2, 3);
    defineNative(s, "rjust", s_rjust, 2, 3);
    defineNative(s, "center", s_center, 2, 3);
    defineNative(s, "zfill", s_zfill, 2, 2);
    defineNative(s, "chars", s_chars, 1, 1);
    defineNative(s, "format", s_format, 1, -1);

    Table* l = &vm.listMethods;
    defineNative(l, "append", l_append, 2, 2);
    defineNative(l, "push", l_append, 2, 2);
    defineNative(l, "pop", l_pop, 1, 2);
    defineNative(l, "insert", l_insert, 3, 3);
    defineNative(l, "index", l_index, 2, 2);
    defineNative(l, "remove", l_remove, 2, 2);
    defineNative(l, "count", l_count, 2, 2);
    defineNative(l, "extend", l_extend, 2, 2);
    defineNative(l, "clear", l_clear, 1, 1);
    defineNative(l, "copy", l_copy, 1, 1);
    defineNative(l, "reverse", l_reverse, 1, 1);
    defineNative(l, "sort", l_sort, 1, 1);

    Table* d = &vm.dictMethods;
    defineNative(d, "keys", d_keys, 1, 1);
    defineNative(d, "values", d_values, 1, 1);
    defineNative(d, "items", d_items, 1, 1);
    defineNative(d, "get", d_get, 2, 3);
    defineNative(d, "pop", d_pop, 2, 3);
    defineNative(d, "setdefault", d_setdefault, 2, 3);
    defineNative(d, "update", d_update, 1, 2);
    defineNative(d, "clear", d_clear, 1, 1);
    defineNative(d, "copy", d_copy, 1, 1);
    defineNative(d, "popitem", d_popitem, 1, 1);
}
