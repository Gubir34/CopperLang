/* Core standard library modules: math, time, random, os, json */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../builtins.h"
#include "../memory.h"
#include "../platform.h"
#include "../util.h"
#include "modules.h"

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

/* ================================ math ================================ */

#define MATH1(fname, cfn)                                         \
    NATIVE(m_##fname) {                                           \
        UNUSED;                                                   \
        double x;                                                 \
        if (!argNumber(args[0], #fname, 1, &x)) return false;     \
        RETURN(FLOAT_VAL(cfn(x)));                                \
    }

MATH1(sin, sin)
MATH1(cos, cos)
MATH1(tan, tan)
MATH1(asin, asin)
MATH1(acos, acos)
MATH1(atan, atan)
MATH1(exp, exp)
MATH1(log2, log2)
MATH1(log10, log10)
MATH1(sinh, sinh)
MATH1(cosh, cosh)
MATH1(tanh, tanh)

NATIVE(m_sqrt) {
    UNUSED;
    double x;
    if (!argNumber(args[0], "sqrt", 1, &x)) return false;
    if (x < 0) return vm_raise(vm.valueError, "math domain error");
    RETURN(FLOAT_VAL(sqrt(x)));
}

NATIVE(m_log) {
    double x;
    if (!argNumber(args[0], "log", 1, &x)) return false;
    if (x <= 0) return vm_raise(vm.valueError, "math domain error");
    if (argc > 1) {
        double b;
        if (!argNumber(args[1], "log", 2, &b)) return false;
        RETURN(FLOAT_VAL(log(x) / log(b)));
    }
    RETURN(FLOAT_VAL(log(x)));
}

NATIVE(m_atan2) {
    UNUSED;
    double y, x;
    if (!argNumber(args[0], "atan2", 1, &y) || !argNumber(args[1], "atan2", 2, &x)) return false;
    RETURN(FLOAT_VAL(atan2(y, x)));
}

NATIVE(m_pow) {
    UNUSED;
    double x, y;
    if (!argNumber(args[0], "pow", 1, &x) || !argNumber(args[1], "pow", 2, &y)) return false;
    RETURN(FLOAT_VAL(pow(x, y)));
}

NATIVE(m_hypot) {
    UNUSED;
    double x, y;
    if (!argNumber(args[0], "hypot", 1, &x) || !argNumber(args[1], "hypot", 2, &y)) return false;
    RETURN(FLOAT_VAL(hypot(x, y)));
}

NATIVE(m_floor) {
    UNUSED;
    if (IS_INT(args[0])) RETURN(args[0]);
    double x;
    if (!argNumber(args[0], "floor", 1, &x)) return false;
    RETURN(INT_VAL((int64_t)floor(x)));
}

NATIVE(m_ceil) {
    UNUSED;
    if (IS_INT(args[0])) RETURN(args[0]);
    double x;
    if (!argNumber(args[0], "ceil", 1, &x)) return false;
    RETURN(INT_VAL((int64_t)ceil(x)));
}

NATIVE(m_trunc) {
    UNUSED;
    if (IS_INT(args[0])) RETURN(args[0]);
    double x;
    if (!argNumber(args[0], "trunc", 1, &x)) return false;
    RETURN(INT_VAL((int64_t)trunc(x)));
}

NATIVE(m_fabs) {
    UNUSED;
    double x;
    if (!argNumber(args[0], "fabs", 1, &x)) return false;
    RETURN(FLOAT_VAL(fabs(x)));
}

NATIVE(m_radians) {
    UNUSED;
    double x;
    if (!argNumber(args[0], "radians", 1, &x)) return false;
    RETURN(FLOAT_VAL(x * M_PI / 180.0));
}

NATIVE(m_degrees) {
    UNUSED;
    double x;
    if (!argNumber(args[0], "degrees", 1, &x)) return false;
    RETURN(FLOAT_VAL(x * 180.0 / M_PI));
}

NATIVE(m_isnan) {
    UNUSED;
    RETURN(BOOL_VAL(IS_FLOAT(args[0]) && isnan(AS_FLOAT(args[0]))));
}

NATIVE(m_isinf) {
    UNUSED;
    RETURN(BOOL_VAL(IS_FLOAT(args[0]) && isinf(AS_FLOAT(args[0]))));
}

NATIVE(m_gcd) {
    UNUSED;
    int64_t a, b;
    if (!argInt(args[0], "gcd", 1, &a) || !argInt(args[1], "gcd", 2, &b)) return false;
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b) { int64_t t = a % b; a = b; b = t; }
    RETURN(INT_VAL(a));
}

NATIVE(m_factorial) {
    UNUSED;
    int64_t n;
    if (!argInt(args[0], "factorial", 1, &n)) return false;
    if (n < 0) return vm_raise(vm.valueError, "factorial() not defined for negative values");
    int64_t r = 1;
    double rf = 1;
    bool big = false;
    for (int64_t i = 2; i <= n; i++) {
        if (!big && r > INT64_MAX / i) { big = true; rf = (double)r; }
        if (big) rf *= (double)i;
        else r *= i;
    }
    RETURN(big ? FLOAT_VAL(rf) : INT_VAL(r));
}

NATIVE(m_clamp) {
    UNUSED;
    double x, lo, hi;
    if (!argNumber(args[0], "clamp", 1, &x) || !argNumber(args[1], "clamp", 2, &lo) || !argNumber(args[2], "clamp", 3, &hi)) return false;
    Value r = x < lo ? args[1] : x > hi ? args[2] : args[0];
    RETURN(r);
}

static ObjModule* initMath(void) {
    ObjModule* m = makeModule("math");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    defineNative(g, "sqrt", m_sqrt, 1, 1);
    defineNative(g, "sin", m_sin, 1, 1);
    defineNative(g, "cos", m_cos, 1, 1);
    defineNative(g, "tan", m_tan, 1, 1);
    defineNative(g, "asin", m_asin, 1, 1);
    defineNative(g, "acos", m_acos, 1, 1);
    defineNative(g, "atan", m_atan, 1, 1);
    defineNative(g, "atan2", m_atan2, 2, 2);
    defineNative(g, "sinh", m_sinh, 1, 1);
    defineNative(g, "cosh", m_cosh, 1, 1);
    defineNative(g, "tanh", m_tanh, 1, 1);
    defineNative(g, "exp", m_exp, 1, 1);
    defineNative(g, "log", m_log, 1, 2);
    defineNative(g, "log2", m_log2, 1, 1);
    defineNative(g, "log10", m_log10, 1, 1);
    defineNative(g, "pow", m_pow, 2, 2);
    defineNative(g, "hypot", m_hypot, 2, 2);
    defineNative(g, "floor", m_floor, 1, 1);
    defineNative(g, "ceil", m_ceil, 1, 1);
    defineNative(g, "trunc", m_trunc, 1, 1);
    defineNative(g, "fabs", m_fabs, 1, 1);
    defineNative(g, "radians", m_radians, 1, 1);
    defineNative(g, "degrees", m_degrees, 1, 1);
    defineNative(g, "isnan", m_isnan, 1, 1);
    defineNative(g, "isinf", m_isinf, 1, 1);
    defineNative(g, "gcd", m_gcd, 2, 2);
    defineNative(g, "factorial", m_factorial, 1, 1);
    defineNative(g, "clamp", m_clamp, 3, 3);
    defineValue(g, "pi", FLOAT_VAL(M_PI));
    defineValue(g, "e", FLOAT_VAL(M_E));
    defineValue(g, "tau", FLOAT_VAL(2 * M_PI));
    defineValue(g, "inf", FLOAT_VAL(INFINITY));
    defineValue(g, "nan", FLOAT_VAL(NAN));
    vm_pop();
    return m;
}

/* ================================ time ================================ */

NATIVE(t_time) { UNUSED; RETURN(FLOAT_VAL(platform_time())); }
NATIVE(t_clock) { UNUSED; RETURN(FLOAT_VAL(platform_clock())); }
NATIVE(t_time_ns) { UNUSED; RETURN(INT_VAL(platform_timeNs())); }
NATIVE(t_monotonic_ns) { UNUSED; RETURN(INT_VAL((int64_t)(platform_clock() * 1e9))); }

NATIVE(t_sleep) {
    UNUSED;
    double s;
    if (!argNumber(args[0], "sleep", 1, &s)) return false;
    fflush(stdout);
    platform_sleep(s);
    RETURN(NIL_VAL);
}

NATIVE(t_strftime) {
    ObjString* fmt;
    if (!argString(args[0], "strftime", 1, &fmt)) return false;
    time_t t = argc > 1 && IS_NUMBER(args[1]) ? (time_t)AS_NUMBER(args[1]) : time(NULL);
    struct tm* tm = localtime(&t);
    char buf[512];
    size_t n = strftime(buf, sizeof buf, fmt->chars, tm);
    RETURN(OBJ_VAL(copyString(buf, (int)n)));
}

/* (year, month, day, hour, minute, second, weekday (0 = Monday), yearday, isdst) */
static Value tmTuple(struct tm* tm) {
    Value items[9] = {INT_VAL(tm->tm_year + 1900), INT_VAL(tm->tm_mon + 1), INT_VAL(tm->tm_mday),
                      INT_VAL(tm->tm_hour), INT_VAL(tm->tm_min), INT_VAL(tm->tm_sec),
                      INT_VAL((tm->tm_wday + 6) % 7), INT_VAL(tm->tm_yday + 1), INT_VAL(tm->tm_isdst > 0)};
    return OBJ_VAL(newTuple(9, items));
}

NATIVE(t_localtime) {
    time_t t = argc > 0 && IS_NUMBER(args[0]) ? (time_t)floor(AS_NUMBER(args[0])) : time(NULL);
    struct tm* tm = localtime(&t);
    if (!tm) return vm_raise(vm.valueError, "timestamp out of range");
    RETURN(tmTuple(tm));
}

NATIVE(t_gmtime) {
    time_t t = argc > 0 && IS_NUMBER(args[0]) ? (time_t)floor(AS_NUMBER(args[0])) : time(NULL);
    struct tm* tm = gmtime(&t);
    if (!tm) return vm_raise(vm.valueError, "timestamp out of range");
    RETURN(tmTuple(tm));
}

/* mktime((year, month, day, hour, minute, second, ...)): local time -> timestamp */
NATIVE(t_mktime) {
    UNUSED;
    if (!IS_SEQ(args[0]) || AS_LIST(args[0])->items.count < 6) return vm_raise(vm.typeError, "mktime() needs a time tuple");
    Value* v = AS_LIST(args[0])->items.values;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    int64_t f[6];
    for (int i = 0; i < 6; i++) {
        if (!IS_INT(v[i])) return vm_raise(vm.typeError, "mktime() needs integers");
        f[i] = AS_INT(v[i]);
    }
    tm.tm_year = (int)f[0] - 1900;
    tm.tm_mon = (int)f[1] - 1;
    tm.tm_mday = (int)f[2];
    tm.tm_hour = (int)f[3];
    tm.tm_min = (int)f[4];
    tm.tm_sec = (int)f[5];
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return vm_raise(vm.valueError, "mktime argument out of range");
    RETURN(FLOAT_VAL((double)t));
}

NATIVE(t_date) {
    time_t t = argc > 0 && IS_NUMBER(args[0]) ? (time_t)AS_NUMBER(args[0]) : time(NULL);
    struct tm* tm = localtime(&t);
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    tableSet(&d->table, OBJ_VAL(cstr("year")), INT_VAL(tm->tm_year + 1900));
    tableSet(&d->table, OBJ_VAL(cstr("month")), INT_VAL(tm->tm_mon + 1));
    tableSet(&d->table, OBJ_VAL(cstr("day")), INT_VAL(tm->tm_mday));
    tableSet(&d->table, OBJ_VAL(cstr("hour")), INT_VAL(tm->tm_hour));
    tableSet(&d->table, OBJ_VAL(cstr("minute")), INT_VAL(tm->tm_min));
    tableSet(&d->table, OBJ_VAL(cstr("second")), INT_VAL(tm->tm_sec));
    tableSet(&d->table, OBJ_VAL(cstr("weekday")), INT_VAL((tm->tm_wday + 6) % 7));
    tableSet(&d->table, OBJ_VAL(cstr("yearday")), INT_VAL(tm->tm_yday + 1));
    vm_popRoot();
    RETURN(OBJ_VAL(d));
}

static ObjModule* initTime(void) {
    ObjModule* m = makeModule("time");
    vm_push(OBJ_VAL(m));
    defineNative(&m->globals, "time", t_time, 0, 0);
    defineNative(&m->globals, "clock", t_clock, 0, 0);
    defineNative(&m->globals, "perf_counter", t_clock, 0, 0);
    defineNative(&m->globals, "sleep", t_sleep, 1, 1);
    defineNative(&m->globals, "strftime", t_strftime, 1, 2);
    defineNative(&m->globals, "date", t_date, 0, 1);
    defineNative(&m->globals, "localtime", t_localtime, 0, 1);
    defineNative(&m->globals, "gmtime", t_gmtime, 0, 1);
    defineNative(&m->globals, "mktime", t_mktime, 1, 1);
    defineNative(&m->globals, "monotonic", t_clock, 0, 0);
    defineNative(&m->globals, "time_ns", t_time_ns, 0, 0);
    defineNative(&m->globals, "monotonic_ns", t_monotonic_ns, 0, 0);
    vm_pop();
    return m;
}

/* =============================== random =============================== */

static uint64_t rngState[2] = {0x9E3779B97F4A7C15ULL, 0xBF58476D1CE4E5B9ULL};

static uint64_t rngNext(void) {
    /* xorshift128+ */
    uint64_t s1 = rngState[0];
    uint64_t s0 = rngState[1];
    rngState[0] = s0;
    s1 ^= s1 << 23;
    rngState[1] = s1 ^ s0 ^ (s1 >> 18) ^ (s0 >> 5);
    return rngState[1] + s0;
}

static double rngDouble(void) { return (double)(rngNext() >> 11) * (1.0 / 9007199254740992.0); }

static void rngSeed(uint64_t seed) {
    rngState[0] = seed ^ 0x9E3779B97F4A7C15ULL;
    rngState[1] = (seed * 0xBF58476D1CE4E5B9ULL) ^ 0x94D049BB133111EBULL;
    if (rngState[0] == 0 && rngState[1] == 0) rngState[1] = 1;
    for (int i = 0; i < 16; i++) rngNext();
}

static int64_t rngRange(int64_t lo, int64_t hi) { /* inclusive */
    uint64_t span = (uint64_t)(hi - lo) + 1;
    if (span == 0) return (int64_t)rngNext();
    return lo + (int64_t)(rngNext() % span);
}

NATIVE(r_random) { UNUSED; RETURN(FLOAT_VAL(rngDouble())); }

NATIVE(r_seed) {
    int64_t s = (int64_t)(platform_time() * 1000);
    if (argc > 0 && !argInt(args[0], "seed", 1, &s)) return false;
    rngSeed((uint64_t)s);
    RETURN(NIL_VAL);
}

NATIVE(r_randint) {
    UNUSED;
    int64_t a, b;
    if (!argInt(args[0], "randint", 1, &a) || !argInt(args[1], "randint", 2, &b)) return false;
    if (b < a) return vm_raise(vm.valueError, "randint(): empty range");
    RETURN(INT_VAL(rngRange(a, b)));
}

NATIVE(r_uniform) {
    UNUSED;
    double a, b;
    if (!argNumber(args[0], "uniform", 1, &a) || !argNumber(args[1], "uniform", 2, &b)) return false;
    RETURN(FLOAT_VAL(a + (b - a) * rngDouble()));
}

NATIVE(r_choice) {
    UNUSED;
    ObjList* l;
    if (!vm_iterToList(args[0], &l)) return false;
    if (l->items.count == 0) return vm_raise(vm.indexError, "cannot choose from an empty sequence");
    RETURN(l->items.values[rngRange(0, l->items.count - 1)]);
}

NATIVE(r_shuffle) {
    UNUSED;
    if (!IS_LIST(args[0])) return vm_raise(vm.typeError, "shuffle() needs a list");
    ObjList* l = AS_LIST(args[0]);
    for (int i = l->items.count - 1; i > 0; i--) {
        int j = (int)rngRange(0, i);
        Value t = l->items.values[i];
        l->items.values[i] = l->items.values[j];
        l->items.values[j] = t;
    }
    RETURN(NIL_VAL);
}

NATIVE(r_sample) {
    UNUSED;
    ObjList* src;
    if (!vm_iterToList(args[0], &src)) return false;
    int64_t k;
    if (!argInt(args[1], "sample", 2, &k)) return false;
    if (k < 0 || k > src->items.count) return vm_raise(vm.valueError, "sample larger than population");
    vm_pushRoot(OBJ_VAL(src));
    ObjList* pool = newList();
    vm_pushRoot(OBJ_VAL(pool));
    for (int i = 0; i < src->items.count; i++) listAppend(pool, src->items.values[i]);
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    for (int64_t i = 0; i < k; i++) {
        int j = (int)rngRange(i, pool->items.count - 1);
        Value t = pool->items.values[i];
        pool->items.values[i] = pool->items.values[j];
        pool->items.values[j] = t;
        listAppend(out, pool->items.values[i]);
    }
    vm_popRoot();
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(out));
}

static ObjModule* initRandom(void) {
    ObjModule* m = makeModule("random");
    vm_push(OBJ_VAL(m));
    rngSeed((uint64_t)(platform_time() * 1e6) ^ (uint64_t)(uintptr_t)m);
    defineNative(&m->globals, "random", r_random, 0, 0);
    defineNative(&m->globals, "seed", r_seed, 0, 1);
    defineNative(&m->globals, "randint", r_randint, 2, 2);
    defineNative(&m->globals, "uniform", r_uniform, 2, 2);
    defineNative(&m->globals, "choice", r_choice, 1, 1);
    defineNative(&m->globals, "shuffle", r_shuffle, 1, 1);
    defineNative(&m->globals, "sample", r_sample, 2, 2);
    vm_pop();
    return m;
}

/* ================================= os ================================= */

NATIVE(o_getenv) {
    ObjString* name;
    if (!argString(args[0], "getenv", 1, &name)) return false;
    const char* v = getenv(name->chars);
    if (!v) RETURN(argc > 1 ? args[1] : NIL_VAL);
    RETURN(OBJ_VAL(cstr(v)));
}

NATIVE(o_system) {
    UNUSED;
    ObjString* cmd;
    if (!argString(args[0], "system", 1, &cmd)) return false;
    RETURN(INT_VAL(platform_system(cmd->chars)));
}

static void listCb(const char* name, void* ud) {
    listAppend((ObjList*)ud, OBJ_VAL(cstr(name)));
}

NATIVE(o_listdir) {
    const char* path = ".";
    if (argc > 0) {
        ObjString* p;
        if (!argString(args[0], "listdir", 1, &p)) return false;
        path = p->chars;
    }
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    bool ok = platform_listDir(path, listCb, l);
    if (!ok) {
        vm_popRoot();
        return vm_raise(vm.ioError, "cannot list directory '%s'", path);
    }
    ok = sortList(l, NIL_VAL, false);
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(l));
}

NATIVE(o_isdir) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "isdir", 1, &p)) return false;
    RETURN(BOOL_VAL(platform_isDir(p->chars)));
}

NATIVE(o_exists) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "exists", 1, &p)) return false;
    RETURN(BOOL_VAL(platform_fileExists(p->chars)));
}

NATIVE(o_mkdir) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "mkdir", 1, &p)) return false;
    if (!platform_mkdir(p->chars)) return vm_raise(vm.ioError, "cannot create directory '%s'", p->chars);
    RETURN(NIL_VAL);
}

NATIVE(o_remove) {
    UNUSED;
    ObjString* p;
    if (!argString(args[0], "remove", 1, &p)) return false;
    if (!platform_remove(p->chars)) return vm_raise(vm.ioError, "cannot remove '%s'", p->chars);
    RETURN(NIL_VAL);
}

NATIVE(o_join) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < argc; i++) {
        ObjString* p;
        if (!argString(args[i], "join", i + 1, &p)) { sb_free(&sb); return false; }
        /* an absolute part starts over, as in Python: join("a", "/b") is "/b" */
        bool absolute = p->length > 0 && (p->chars[0] == '/' || (PATH_SEP == '\\' && p->chars[0] == '\\'));
        if (PATH_SEP == '\\' && p->length >= 2 && p->chars[1] == ':') absolute = true;
        if (absolute) sb.length = 0;
        else if (i > 0 && sb.length > 0 && sb.data[sb.length - 1] != '/' && sb.data[sb.length - 1] != '\\') sb_putc(&sb, PATH_SEP);
        sb_append(&sb, p->chars, p->length);
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

static ObjModule* initOs(void) {
    ObjModule* m = makeModule("os");
    vm_push(OBJ_VAL(m));
    defineNative(&m->globals, "getenv", o_getenv, 1, 2);
    defineNative(&m->globals, "system", o_system, 1, 1);
    defineNative(&m->globals, "listdir", o_listdir, 0, 1);
    defineNative(&m->globals, "isdir", o_isdir, 1, 1);
    defineNative(&m->globals, "exists", o_exists, 1, 1);
    defineNative(&m->globals, "mkdir", o_mkdir, 1, 1);
    defineNative(&m->globals, "remove", o_remove, 1, 1);
    defineNative(&m->globals, "join", o_join, 1, -1);
    defineValue(&m->globals, "name", OBJ_VAL(cstr(COPPER_OS)));
    defineValue(&m->globals, "sep", OBJ_VAL(copyString(PATH_SEP == '/' ? "/" : "\\", 1)));
    defineValue(&m->globals, "args", OBJ_VAL(vm.argv));
    defineNative(&m->globals, "unlink", o_remove, 1, 1);
    systemExtendOs(m);
    vm_pop();
    return m;
}

/* ================================ json ================================ */

/* json.dumps options; the defaults are Python's, except ensure_ascii (off: text stays readable) */
typedef struct {
    bool pretty;            /* indent given: every item on its own line */
    const char* indent;
    int indentLen;
    const char* itemSep;
    int itemSepLen;
    const char* keySep;
    int keySepLen;
    bool sortKeys;
    bool ensureAscii;
    bool allowNan;
    bool skipKeys;
    Value defaultFn;        /* nil, or called with values json cannot encode */
} JsonOpts;

static void jsonNewline(StrBuf* sb, const JsonOpts* o, int level) {
    sb_putc(sb, '\n');
    for (int k = 0; k < level; k++) sb_append(sb, o->indent, o->indentLen);
}

static void jsonString(StrBuf* sb, ObjString* s, bool ensureAscii) {
    sb_putc(sb, '"');
    for (int i = 0; i < s->length;) {
        unsigned char c = (unsigned char)s->chars[i];
        const char* esc = NULL;
        switch (c) {
            case '"': esc = "\\\""; break;
            case '\\': esc = "\\\\"; break;
            case '\n': esc = "\\n"; break;
            case '\r': esc = "\\r"; break;
            case '\t': esc = "\\t"; break;
            case '\b': esc = "\\b"; break;
            case '\f': esc = "\\f"; break;
            default: break;
        }
        if (esc) {
            sb_puts(sb, esc);
            i++;
        } else if (c < 0x20) {
            sb_printf(sb, "\\u%04x", c);
            i++;
        } else if (c < 0x80 || !ensureAscii) {
            sb_putc(sb, (char)c);
            i++;
        } else {
            int cp;
            int n = utf8Decode(s->chars + i, s->length - i, &cp);
            if (cp >= 0x10000) {
                cp -= 0x10000;
                sb_printf(sb, "\\u%04x\\u%04x", 0xD800 + (cp >> 10), 0xDC00 + (cp & 0x3FF));
            } else {
                sb_printf(sb, "\\u%04x", cp);
            }
            i += n;
        }
    }
    sb_putc(sb, '"');
}

/* a dict key as JSON wants it; *out stays NULL for a key skipkeys drops */
static bool jsonKey(Value k, const JsonOpts* o, ObjString** out) {
    *out = NULL;
    if (IS_STRING(k)) *out = AS_STRING(k);
    else if (IS_BOOL(k)) *out = cstr(AS_BOOL(k) ? "true" : "false");
    else if (IS_NIL(k)) *out = cstr("null");
    else if (IS_INT(k) || IS_FLOAT(k)) {
        if (IS_FLOAT(k) && (isnan(AS_FLOAT(k)) || isinf(AS_FLOAT(k))))
            *out = cstr(isnan(AS_FLOAT(k)) ? "NaN" : AS_FLOAT(k) > 0 ? "Infinity" : "-Infinity");
        else if (!(*out = vm_toString(k))) return false;
    } else if (!o->skipKeys) {
        return vm_raise(vm.typeError, "keys must be str, int, float, bool or None, not %s", valueTypeName(k));
    }
    return true;
}

static ObjList* sortingKeys;   /* qsort has no context argument */
static int compareKeyIndex(const void* a, const void* b) {
    ObjString* x = AS_STRING(sortingKeys->items.values[*(const int*)a]);
    ObjString* y = AS_STRING(sortingKeys->items.values[*(const int*)b]);
    int n = x->length < y->length ? x->length : y->length;
    int c = memcmp(x->chars, y->chars, (size_t)n);
    return c != 0 ? c : x->length - y->length;
}

static bool jsonEncode(StrBuf* sb, Value v, const JsonOpts* o, int level) {
    if (level > 500) return vm_raise(vm.valueError, "json: nesting too deep (circular reference?)");
    if (IS_NIL(v)) { sb_puts(sb, "null"); return true; }
    if (IS_BOOL(v)) { sb_puts(sb, AS_BOOL(v) ? "true" : "false"); return true; }
    if (IS_INT(v)) { sb_printf(sb, "%lld", (long long)AS_INT(v)); return true; }
    if (IS_FLOAT(v)) {
        double d = AS_FLOAT(v);
        if (isnan(d) || isinf(d)) {
            if (!o->allowNan)
                return vm_raise(vm.valueError, "Out of range float values are not JSON compliant: %s",
                                isnan(d) ? "nan" : d > 0 ? "inf" : "-inf");
            sb_puts(sb, isnan(d) ? "NaN" : d > 0 ? "Infinity" : "-Infinity");
            return true;
        }
        ObjString* s = vm_toString(v);
        if (!s) return false;
        sb_append(sb, s->chars, s->length);
        return true;
    }
    if (IS_STRING(v)) {
        jsonString(sb, AS_STRING(v), o->ensureAscii);
        return true;
    }
    if (IS_SEQ(v)) {
        ObjList* l = AS_LIST(v);
        if (l->items.count == 0) { sb_puts(sb, "[]"); return true; }
        sb_putc(sb, '[');
        for (int i = 0; i < l->items.count; i++) {
            if (i) sb_append(sb, o->itemSep, o->itemSepLen);
            if (o->pretty) jsonNewline(sb, o, level + 1);
            if (!jsonEncode(sb, l->items.values[i], o, level + 1)) return false;
        }
        if (o->pretty) jsonNewline(sb, o, level);
        sb_putc(sb, ']');
        return true;
    }
    if (IS_DICT(v)) {
        Table* t = &AS_DICT(v)->table;
        if (t->count == 0) { sb_puts(sb, "{}"); return true; }
        /* key strings first, kept reachable in a list */
        ObjList* keys = newList();
        vm_pushRoot(OBJ_VAL(keys));
        ObjList* vals = newList();
        vm_pushRoot(OBJ_VAL(vals));
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            Value k = t->entries[i].key, val = t->entries[i].value;
            ObjString* ks;
            if (!jsonKey(k, o, &ks)) {
                vm_popRoot();
                vm_popRoot();
                return false;
            }
            if (!ks) continue;
            listAppend(keys, OBJ_VAL(ks));
            listAppend(vals, val);
        }
        int n = keys->items.count;
        int* order = (int*)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++) order[i] = i;
        if (o->sortKeys && n > 1) {
            sortingKeys = keys;
            qsort(order, (size_t)n, sizeof(int), compareKeyIndex);
            sortingKeys = NULL;
        }
        sb_putc(sb, '{');
        bool ok = true;
        for (int j = 0; j < n && ok; j++) {
            int i = order[j];
            if (j) sb_append(sb, o->itemSep, o->itemSepLen);
            if (o->pretty) jsonNewline(sb, o, level + 1);
            jsonString(sb, AS_STRING(keys->items.values[i]), o->ensureAscii);
            sb_append(sb, o->keySep, o->keySepLen);
            ok = jsonEncode(sb, vals->items.values[i], o, level + 1);
        }
        free(order);
        vm_popRoot();
        vm_popRoot();
        if (!ok) return false;
        if (o->pretty && n > 0) jsonNewline(sb, o, level);
        sb_putc(sb, '}');
        return true;
    }
    if (!IS_NIL(o->defaultFn)) {
        Value r;
        if (!vm_call(o->defaultFn, 1, &v, &r)) return false;
        vm_pushRoot(r);
        bool ok = jsonEncode(sb, r, o, level + 1);
        vm_popRoot();
        return ok;
    }
    return vm_raise(vm.typeError, "Object of type %s is not JSON serializable", valueTypeName(v));
}

/* dumps(obj, indent=nil, *, separators, sort_keys, ensure_ascii, allow_nan, skipkeys, default) */
NATIVE(j_dumps) {
    JsonOpts o;
    o.pretty = false;
    o.indent = "";
    o.indentLen = 0;
    o.sortKeys = false;
    o.ensureAscii = false;
    o.allowNan = true;
    o.skipKeys = false;
    o.defaultFn = NIL_VAL;
    char spaces[64];
    Value iv = argc > 1 ? args[1] : NIL_VAL;
    if (argc <= 1) getKwarg("indent", &iv);
    if (IS_INT(iv)) {
        int64_t n = AS_INT(iv);
        if (n < 0) n = 0;
        if (n > 63) n = 63;
        memset(spaces, ' ', (size_t)n);
        o.indent = spaces;
        o.indentLen = (int)n;
        o.pretty = true;
    } else if (IS_STRING(iv)) {
        o.indent = AS_CSTRING(iv);
        o.indentLen = AS_STRING(iv)->length;
        o.pretty = true;
    } else if (!IS_NIL(iv)) {
        return vm_raise(vm.typeError, "indent must be an int or a str, not %s", valueTypeName(iv));
    }
    o.itemSep = o.pretty ? "," : ", ";
    o.itemSepLen = (int)strlen(o.itemSep);
    o.keySep = ": ";
    o.keySepLen = 2;
    Value v;
    if (getKwarg("separators", &v) && !IS_NIL(v)) {
        if (!IS_SEQ(v) || AS_LIST(v)->items.count != 2 || !IS_STRING(AS_LIST(v)->items.values[0]) ||
            !IS_STRING(AS_LIST(v)->items.values[1]))
            return vm_raise(vm.typeError, "separators must be an (item_separator, key_separator) pair of strings");
        o.itemSep = AS_CSTRING(AS_LIST(v)->items.values[0]);
        o.itemSepLen = AS_STRING(AS_LIST(v)->items.values[0])->length;
        o.keySep = AS_CSTRING(AS_LIST(v)->items.values[1]);
        o.keySepLen = AS_STRING(AS_LIST(v)->items.values[1])->length;
    }
    if (getKwarg("sort_keys", &v)) o.sortKeys = !isFalsey(v);
    if (getKwarg("ensure_ascii", &v)) o.ensureAscii = !isFalsey(v);
    if (getKwarg("allow_nan", &v)) o.allowNan = !isFalsey(v);
    if (getKwarg("skipkeys", &v)) o.skipKeys = !isFalsey(v);
    if (getKwarg("default", &v)) o.defaultFn = v;
    StrBuf sb;
    sb_init(&sb);
    if (!jsonEncode(&sb, args[0], &o, 0)) { sb_free(&sb); return false; }
    ObjString* s = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(s));
}

typedef struct { const char* s; int pos; int len; } JsonP;

static void jsonWs(JsonP* p) {
    while (p->pos < p->len && (p->s[p->pos] == ' ' || p->s[p->pos] == '\n' || p->s[p->pos] == '\r' || p->s[p->pos] == '\t')) p->pos++;
}

static bool jsonParse(JsonP* p, Value* out, int depth) {
    if (depth > 200) return vm_raise(vm.valueError, "json: nesting too deep");
    jsonWs(p);
    if (p->pos >= p->len) return vm_raise(vm.valueError, "json: unexpected end of input");
    char c = p->s[p->pos];
    /* NaN, Infinity and -Infinity, which json.dumps writes (as Python's json does) */
    static const char* const specials[] = {"NaN", "Infinity", "-Infinity"};
    for (int k = 0; k < 3; k++) {
        int n = (int)strlen(specials[k]);
        if (p->len - p->pos >= n && memcmp(p->s + p->pos, specials[k], (size_t)n) == 0) {
            p->pos += n;
            *out = FLOAT_VAL(k == 0 ? NAN : k == 1 ? INFINITY : -INFINITY);
            return true;
        }
    }
    if (c == '{') {
        p->pos++;
        ObjDict* d = newDict();
        vm_pushRoot(OBJ_VAL(d));
        jsonWs(p);
        if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; vm_popRoot(); *out = OBJ_VAL(d); return true; }
        for (;;) {
            Value k, v;
            jsonWs(p);
            if (p->pos >= p->len || p->s[p->pos] != '"') { vm_popRoot(); return vm_raise(vm.valueError, "json: expected string key at %d", p->pos); }
            if (!jsonParse(p, &k, depth + 1)) { vm_popRoot(); return false; }
            vm_pushRoot(k);
            jsonWs(p);
            if (p->pos >= p->len || p->s[p->pos] != ':') { vm_popRoot(); vm_popRoot(); return vm_raise(vm.valueError, "json: expected ':' at %d", p->pos); }
            p->pos++;
            if (!jsonParse(p, &v, depth + 1)) { vm_popRoot(); vm_popRoot(); return false; }
            tableSet(&d->table, k, v);
            vm_popRoot();
            jsonWs(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; break; }
            vm_popRoot();
            return vm_raise(vm.valueError, "json: expected ',' or '}' at %d", p->pos);
        }
        vm_popRoot();
        *out = OBJ_VAL(d);
        return true;
    }
    if (c == '[') {
        p->pos++;
        ObjList* l = newList();
        vm_pushRoot(OBJ_VAL(l));
        jsonWs(p);
        if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; vm_popRoot(); *out = OBJ_VAL(l); return true; }
        for (;;) {
            Value v;
            if (!jsonParse(p, &v, depth + 1)) { vm_popRoot(); return false; }
            listAppend(l, v);
            jsonWs(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; break; }
            vm_popRoot();
            return vm_raise(vm.valueError, "json: expected ',' or ']' at %d", p->pos);
        }
        vm_popRoot();
        *out = OBJ_VAL(l);
        return true;
    }
    if (c == '"') {
        p->pos++;
        StrBuf sb;
        sb_init(&sb);
        while (p->pos < p->len && p->s[p->pos] != '"') {
            char ch = p->s[p->pos++];
            if (ch == '\\' && p->pos < p->len) {
                char e = p->s[p->pos++];
                switch (e) {
                    case 'n': sb_putc(&sb, '\n'); break;
                    case 't': sb_putc(&sb, '\t'); break;
                    case 'r': sb_putc(&sb, '\r'); break;
                    case 'b': sb_putc(&sb, '\b'); break;
                    case 'f': sb_putc(&sb, '\f'); break;
                    case 'u': {
                        int cp = 0;
                        for (int k = 0; k < 4 && p->pos < p->len; k++) {
                            char h = p->s[p->pos++];
                            cp = cp * 16 + (h >= '0' && h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF && p->pos + 6 <= p->len && p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                            int lo = 0;
                            p->pos += 2;
                            for (int k = 0; k < 4; k++) {
                                char h = p->s[p->pos++];
                                lo = lo * 16 + (h >= '0' && h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                            }
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                        char buf[4];
                        sb_append(&sb, buf, utf8Encode(cp, buf));
                        break;
                    }
                    default: sb_putc(&sb, e);
                }
            } else {
                sb_putc(&sb, ch);
            }
        }
        if (p->pos >= p->len) { sb_free(&sb); return vm_raise(vm.valueError, "json: unterminated string"); }
        p->pos++;
        *out = OBJ_VAL(copyString(sb.data ? sb.data : "", sb.length));
        sb_free(&sb);
        return true;
    }
    if (strncmp(p->s + p->pos, "true", 4) == 0) { p->pos += 4; *out = BOOL_VAL(true); return true; }
    if (strncmp(p->s + p->pos, "false", 5) == 0) { p->pos += 5; *out = BOOL_VAL(false); return true; }
    if (strncmp(p->s + p->pos, "null", 4) == 0) { p->pos += 4; *out = NIL_VAL; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char* end;
        const char* start = p->s + p->pos;
        bool isFloat = false;
        for (const char* q = start; *q && (strchr("+-0123456789.eE", *q)); q++)
            if (*q == '.' || *q == 'e' || *q == 'E') isFloat = true;
        if (isFloat) *out = FLOAT_VAL(strtod(start, &end));
        else *out = INT_VAL(strtoll(start, &end, 10));
        p->pos += (int)(end - start);
        return true;
    }
    return vm_raise(vm.valueError, "json: unexpected character '%c' at %d", c, p->pos);
}

NATIVE(j_loads) {
    UNUSED;
    ObjString* s;
    if (!argString(args[0], "loads", 1, &s)) return false;
    JsonP p = {s->chars, 0, s->length};
    Value v;
    if (!jsonParse(&p, &v, 0)) return false;
    jsonWs(&p);
    if (p.pos != p.len) return vm_raise(vm.valueError, "json: extra data at %d", p.pos);
    RETURN(v);
}

static ObjModule* initJson(void) {
    ObjModule* m = makeModule("json");
    vm_push(OBJ_VAL(m));
    defineNative(&m->globals, "dumps", j_dumps, 1, 2);
    defineNative(&m->globals, "loads", j_loads, 1, 1);
    vm_pop();
    return m;
}

void registerStdlib(void) {
    registerNativeModule("math", initMath);
    registerNativeModule("time", initTime);
    registerNativeModule("random", initRandom);
    registerNativeModule("os", initOs);
    registerNativeModule("json", initJson);
    registerRe();
    registerHashing();
    registerSystem();
#ifndef COPPER_EMBEDDED   /* boards have no shared libraries, Python, serial devices or sockets yet */
    registerFfi();
    registerPython();
    registerSerial();
    registerNet();
#endif
    registerBinary();
    registerTensor();
}
