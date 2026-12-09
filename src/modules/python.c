/* python: the system's Python inside copper, for its packages (numpy, requests, ...).
 *
 * Nothing is needed at build time: the _python prelude asks a python executable where its
 * shared library, home and sys.path are, and _init() loads that library (RTLD_GLOBAL, so
 * extension modules find its symbols), points it at its home and starts it. The C API is
 * reached through dlsym, and objects are only touched through functions, never through
 * struct fields, so any Python 3.8+ works.
 *
 * Python's None, bool, int, float, str and tuple become CopperLang values; every other
 * object is a PyObject proxy that forwards attributes, calls, indexing, iteration,
 * operators and comparisons. CopperLang values passed to Python convert the other way:
 * lists, dicts and sets are copied, functions become Python callables. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../builtins.h"
#include "../dynlib.h"
#include "../memory.h"
#include "../object.h"
#include "../vm.h"
#include "modules.h"

typedef struct PyObj PyObj;   /* opaque: only ever handled through API functions */
typedef intptr_t PySsize;

#define PY_LT 0
#define PY_LE 1
#define PY_EQ 2
#define PY_NE 3
#define PY_GT 4
#define PY_GE 5
#define PY_FILE_INPUT 257
#define PY_EVAL_INPUT 258
#define PY_METH_VARARGS 0x0001
#define PY_METH_KEYWORDS 0x0002

typedef PyObj* (*BinaryFn)(PyObj*, PyObj*);
typedef PyObj* (*UnaryFn)(PyObj*);

static struct {
    void (*Py_InitializeEx)(int);
    int (*Py_IsInitialized)(void);
    void* (*PyEval_SaveThread)(void);
    int (*PyGILState_Ensure)(void);
    void (*PyGILState_Release)(int);
    unsigned long (*PyThread_get_thread_ident)(void);
    void (*Py_IncRef)(PyObj*);
    void (*Py_DecRef)(PyObj*);
    PyObj* (*PyImport_ImportModule)(const char*);
    PyObj* (*PyImport_AddModule)(const char*);
    PyObj* (*PyModule_GetDict)(PyObj*);
    PyObj* (*PyObject_GetAttrString)(PyObj*, const char*);
    int (*PyObject_SetAttrString)(PyObj*, const char*, PyObj*);
    PyObj* (*PyObject_Call)(PyObj*, PyObj*, PyObj*);
    PyObj* (*PyObject_Str)(PyObj*);
    PyObj* (*PyObject_Repr)(PyObj*);
    PyObj* (*PyObject_Format)(PyObj*, PyObj*);
    PyObj* (*PyObject_GetItem)(PyObj*, PyObj*);
    int (*PyObject_SetItem)(PyObj*, PyObj*, PyObj*);
    int (*PyObject_DelItem)(PyObj*, PyObj*);
    PySsize (*PyObject_Size)(PyObj*);
    PyObj* (*PyObject_GetIter)(PyObj*);
    PyObj* (*PyIter_Next)(PyObj*);
    int (*PyObject_IsTrue)(PyObj*);
    PyObj* (*PyObject_RichCompare)(PyObj*, PyObj*, int);
    PySsize (*PyObject_Hash)(PyObj*);
    PyObj* (*PyObject_Type)(PyObj*);
    int (*PyObject_IsInstance)(PyObj*, PyObj*);
    int (*PySequence_Contains)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Add)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Subtract)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Multiply)(PyObj*, PyObj*);
    PyObj* (*PyNumber_TrueDivide)(PyObj*, PyObj*);
    PyObj* (*PyNumber_FloorDivide)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Remainder)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Power)(PyObj*, PyObj*, PyObj*);
    PyObj* (*PyNumber_And)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Or)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Xor)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Lshift)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Rshift)(PyObj*, PyObj*);
    PyObj* (*PyNumber_MatrixMultiply)(PyObj*, PyObj*);
    PyObj* (*PyNumber_Negative)(PyObj*);
    PyObj* (*PyNumber_Invert)(PyObj*);
    PyObj* (*PyNumber_Absolute)(PyObj*);
    PyObj* (*PyNumber_Long)(PyObj*);
    PyObj* (*PyNumber_Float)(PyObj*);
    PyObj* (*PyNumber_Index)(PyObj*);
    PyObj* (*PyLong_FromLongLong)(long long);
    long long (*PyLong_AsLongLong)(PyObj*);
    PyObj* (*PyFloat_FromDouble)(double);
    double (*PyFloat_AsDouble)(PyObj*);
    PyObj* (*PyBool_FromLong)(long);
    PyObj* (*PyUnicode_FromStringAndSize)(const char*, PySsize);
    const char* (*PyUnicode_AsUTF8AndSize)(PyObj*, PySsize*);
    PyObj* (*PyBytes_FromStringAndSize)(const char*, PySsize);
    PyObj* (*PyList_New)(PySsize);
    int (*PyList_SetItem)(PyObj*, PySsize, PyObj*);
    PyObj* (*PyTuple_New)(PySsize);
    int (*PyTuple_SetItem)(PyObj*, PySsize, PyObj*);
    PySsize (*PyTuple_Size)(PyObj*);
    PyObj* (*PyTuple_GetItem)(PyObj*, PySsize);
    PyObj* (*PyDict_New)(void);
    int (*PyDict_SetItem)(PyObj*, PyObj*, PyObj*);
    int (*PyDict_SetItemString)(PyObj*, const char*, PyObj*);
    int (*PyDict_Next)(PyObj*, PySsize*, PyObj**, PyObj**);
    PyObj* (*PySet_New)(PyObj*);
    PyObj* (*PySlice_New)(PyObj*, PyObj*, PyObj*);
    int (*PySet_Add)(PyObj*, PyObj*);
    PyObj* (*PyErr_Occurred)(void);
    void (*PyErr_Fetch)(PyObj**, PyObj**, PyObj**);
    void (*PyErr_NormalizeException)(PyObj**, PyObj**, PyObj**);
    void (*PyErr_Clear)(void);
    void (*PyErr_SetString)(PyObj*, const char*);
    int (*PyErr_GivenExceptionMatches)(PyObj*, PyObj*);
    PyObj* (*PyRun_String)(const char*, int, PyObj*, PyObj*);
    PyObj* (*PyCFunction_NewEx)(void*, PyObj*, PyObj*);
    PyObj* (*PyCapsule_New)(void*, const char*, void (*)(PyObj*));
    void* (*PyCapsule_GetPointer)(PyObj*, const char*);
} py;

#define SYM(name) {#name, (void**)&py.name}
static const struct { const char* name; void** slot; } pySymbols[] = {
    SYM(Py_InitializeEx), SYM(Py_IsInitialized), SYM(PyEval_SaveThread), SYM(PyGILState_Ensure),
    SYM(PyGILState_Release), SYM(PyThread_get_thread_ident), SYM(Py_IncRef), SYM(Py_DecRef),
    SYM(PyImport_ImportModule), SYM(PyImport_AddModule), SYM(PyModule_GetDict), SYM(PyObject_GetAttrString),
    SYM(PyObject_SetAttrString), SYM(PyObject_Call), SYM(PyObject_Str), SYM(PyObject_Repr), SYM(PyObject_Format),
    SYM(PyObject_GetItem), SYM(PyObject_SetItem), SYM(PyObject_DelItem), SYM(PyObject_Size), SYM(PyObject_GetIter),
    SYM(PyIter_Next), SYM(PyObject_IsTrue), SYM(PyObject_RichCompare), SYM(PyObject_Hash), SYM(PyObject_Type),
    SYM(PyObject_IsInstance), SYM(PySequence_Contains), SYM(PyNumber_Add), SYM(PyNumber_Subtract),
    SYM(PyNumber_Multiply), SYM(PyNumber_TrueDivide), SYM(PyNumber_FloorDivide), SYM(PyNumber_Remainder),
    SYM(PyNumber_Power), SYM(PyNumber_And), SYM(PyNumber_Or), SYM(PyNumber_Xor), SYM(PyNumber_Lshift),
    SYM(PyNumber_Rshift), SYM(PyNumber_MatrixMultiply), SYM(PyNumber_Negative), SYM(PyNumber_Invert),
    SYM(PyNumber_Absolute), SYM(PyNumber_Long), SYM(PyNumber_Float), SYM(PyNumber_Index), SYM(PyLong_FromLongLong),
    SYM(PyLong_AsLongLong), SYM(PyFloat_FromDouble), SYM(PyFloat_AsDouble), SYM(PyBool_FromLong),
    SYM(PyUnicode_FromStringAndSize), SYM(PyUnicode_AsUTF8AndSize), SYM(PyBytes_FromStringAndSize), SYM(PyList_New),
    SYM(PyList_SetItem), SYM(PyTuple_New), SYM(PyTuple_SetItem), SYM(PyTuple_Size), SYM(PyTuple_GetItem),
    SYM(PyDict_New), SYM(PyDict_SetItem), SYM(PyDict_SetItemString), SYM(PyDict_Next), SYM(PySet_New), SYM(PySet_Add), SYM(PySlice_New),
    SYM(PyErr_Occurred), SYM(PyErr_Fetch), SYM(PyErr_NormalizeException), SYM(PyErr_Clear), SYM(PyErr_SetString),
    SYM(PyErr_GivenExceptionMatches), SYM(PyRun_String), SYM(PyCFunction_NewEx), SYM(PyCapsule_New),
    SYM(PyCapsule_GetPointer), {NULL, NULL}};

static bool pyReady = false;
static unsigned long pyMainThread;

/* references kept for the whole run */
static PyObj *pyNone, *pyTrue, *pyMain;
static PyObj *tInt, *tFloat, *tStr, *tBool, *tTuple, *tList, *tDict, *tSet, *tFrozenSet, *tBytes, *tByteArray;
static PyObj *eKeyError, *eIndexError, *eTypeError, *eValueError, *eAttributeError, *eZeroDivision, *eImportError,
             *eOSError, *eStopIteration, *eRuntimeError, *eCopperError, *formatException;

static ObjClass* proxyClass;
static ObjClass* pythonErrorClass;
static ObjList* callables;       /* CopperLang functions given to Python, by handle (a GC root) */
static Value pendingCopperError; /* an exception a CopperLang callback raised inside Python */

/* proxies the CopperLang GC frees are released later, with the GIL and outside the sweep */
static PyObj** pendingDecrefs;
static int pendingCount, pendingCapacity;

static void proxyFree(void* p) {
    if (!p) return;
    if (pendingCount == pendingCapacity) {
        pendingCapacity = pendingCapacity ? pendingCapacity * 2 : 64;
        pendingDecrefs = (PyObj**)realloc(pendingDecrefs, sizeof(PyObj*) * (size_t)pendingCapacity);
    }
    pendingDecrefs[pendingCount++] = (PyObj*)p;
}

static void drainDecrefs(void) {
    while (pendingCount > 0) py.Py_DecRef(pendingDecrefs[--pendingCount]);
}

/* every entry point: C's buffered output first (Python writes straight to the fd), then the GIL */
static int gilEnter(void) {
    fflush(stdout);
    int g = py.PyGILState_Ensure();
    drainDecrefs();
    return g;
}
#define GIL_BEGIN int gil_ = gilEnter()
#define GIL_RETURN(x) do { bool r_ = (x); py.PyGILState_Release(gil_); return r_; } while (0)

static bool notStarted(void) { return vm_raise(vm.importError, "Python is not running (use the python module's functions)"); }

static bool isProxy(Value v) { return IS_INSTANCE(v) && AS_INSTANCE(v)->klass == proxyClass && AS_INSTANCE(v)->foreign; }
static PyObj* proxyObject(Value v) { return (PyObj*)AS_INSTANCE(v)->foreign; }

static Value makeProxy(PyObj* o) {
    py.Py_IncRef(o);
    ObjInstance* in = newInstance(proxyClass);
    in->foreign = o;
    in->foreignFree = proxyFree;
    return OBJ_VAL(in);
}

/* Python's str(o) as a C string copy (or "?") */
static char* pyText(PyObj* o, bool repr) {
    PyObj* s = repr ? py.PyObject_Repr(o) : py.PyObject_Str(o);
    char* out = NULL;
    if (s) {
        PySsize n;
        const char* c = py.PyUnicode_AsUTF8AndSize(s, &n);
        if (c) {
            out = (char*)malloc((size_t)n + 1);
            memcpy(out, c, (size_t)n);
            out[n] = '\0';
        }
        py.Py_DecRef(s);
    }
    if (!out) {
        py.PyErr_Clear();
        out = (char*)malloc(2);
        strcpy(out, "?");
    }
    return out;
}

/* the pending Python exception as a CopperLang exception (mapped onto the builtin classes
   where one fits, PythonError otherwise) */
static bool raisePyError(void) {
    PyObj *type = NULL, *value = NULL, *tb = NULL;
    py.PyErr_Fetch(&type, &value, &tb);
    if (!type) return vm_raise(pythonErrorClass, "unknown Python error");
    py.PyErr_NormalizeException(&type, &value, &tb);
    if (!IS_NIL(pendingCopperError) && py.PyErr_GivenExceptionMatches(type, eCopperError)) {
        /* a CopperLang exception that crossed Python comes back as itself */
        Value e = pendingCopperError;
        pendingCopperError = NIL_VAL;
        py.Py_DecRef(type);
        if (value) py.Py_DecRef(value);
        if (tb) py.Py_DecRef(tb);
        return vm_raiseValue(e);
    }
    pendingCopperError = NIL_VAL;
    PyObj* nameObj = py.PyObject_GetAttrString(type, "__name__");
    char* name = nameObj ? pyText(nameObj, false) : pyText(type, false);
    if (nameObj) py.Py_DecRef(nameObj);
    py.PyErr_Clear();
    char* msg = value ? pyText(value, false) : pyText(type, false);
    char* trace = NULL;
    if (formatException) {
        PyObj* args = py.PyTuple_New(3);
        PyObj* parts[3] = {type, value ? value : pyNone, tb ? tb : pyNone};
        for (int i = 0; i < 3; i++) {
            py.Py_IncRef(parts[i]);
            py.PyTuple_SetItem(args, i, parts[i]);
        }
        PyObj* lines = py.PyObject_Call(formatException, args, NULL);
        py.Py_DecRef(args);
        if (lines) {
            PyObj* empty = py.PyUnicode_FromStringAndSize("", 0);
            PyObj* join = py.PyObject_GetAttrString(empty, "join");
            PyObj* jargs = py.PyTuple_New(1);
            py.PyTuple_SetItem(jargs, 0, lines);
            PyObj* text = join ? py.PyObject_Call(join, jargs, NULL) : NULL;
            if (text) {
                trace = pyText(text, false);
                py.Py_DecRef(text);
            }
            py.Py_DecRef(jargs);
            if (join) py.Py_DecRef(join);
            py.Py_DecRef(empty);
        }
        py.PyErr_Clear();
    }
    static const struct { PyObj** py; ObjClass** cp; } map[] = {
        {&eKeyError, &vm.keyError}, {&eIndexError, &vm.indexError}, {&eTypeError, &vm.typeError},
        {&eValueError, &vm.valueError}, {&eAttributeError, &vm.attrError}, {&eZeroDivision, &vm.zeroDivError},
        {&eImportError, &vm.importError}, {&eOSError, &vm.ioError}, {&eStopIteration, &vm.stopIteration}};
    ObjClass* cls = pythonErrorClass;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (*map[i].py && py.PyErr_GivenExceptionMatches(type, *map[i].py)) {
            cls = *map[i].cp;
            break;
        }
    if (cls == pythonErrorClass) vm_raise(cls, "%s: %s", name, msg);
    else vm_raise(cls, "%s", msg);
    Value exc = vm.exception;
    if (IS_INSTANCE(exc)) {
        Table* f = &AS_INSTANCE(exc)->fields;
        defineValue(f, "python_type", OBJ_VAL(cstr(name)));
        defineValue(f, "python_traceback", trace ? OBJ_VAL(cstr(trace)) : NIL_VAL);
        if (value) defineValue(f, "python_exception", makeProxy(value));
    }
    free(name);
    free(msg);
    free(trace);
    py.Py_DecRef(type);
    if (value) py.Py_DecRef(value);
    if (tb) py.Py_DecRef(tb);
    return false;
}


/* ------------------------------------------------------------------ */
/* CopperLang functions called from Python                             */
/* ------------------------------------------------------------------ */

#define CAPSULE_NAME "copper.function"
static int* freeHandles;
static int freeCount, freeCapacity;

static bool fromPy(PyObj* o, Value* out);
static PyObj* toPy(Value v, int depth);

static void capsuleFree(PyObj* capsule) {
    int h = (int)(intptr_t)py.PyCapsule_GetPointer(capsule, CAPSULE_NAME) - 1;
    if (h < 0 || !callables || h >= callables->items.count) {
        py.PyErr_Clear();
        return;
    }
    callables->items.values[h] = NIL_VAL;
    if (freeCount == freeCapacity) {
        freeCapacity = freeCapacity ? freeCapacity * 2 : 32;
        freeHandles = (int*)realloc(freeHandles, sizeof(int) * (size_t)freeCapacity);
    }
    freeHandles[freeCount++] = h;
}

/* the CopperLang exception as a Python CopperError; the original is kept for the way back */
static void copperErrorToPython(void) {
    Value e = vm.exception;
    if (IS_NIL(pendingCopperError)) pendingCopperError = e;
    char text[1024] = "CopperLang error";
    if (IS_INSTANCE(e)) {
        ObjString* s = vm_toString(e);
        if (s) snprintf(text, sizeof text, "%s: %s", AS_INSTANCE(e)->klass->name->chars, s->chars);
    }
    vm.exception = NIL_VAL;
    py.PyErr_SetString(eCopperError, text);
}

static PyObj* copperTrampoline(PyObj* capsule, PyObj* args, PyObj* kwargs) {
    if (py.PyThread_get_thread_ident() != pyMainThread) {
        py.PyErr_SetString(eRuntimeError, "CopperLang functions can only be called on the main thread");
        return NULL;
    }
    int h = (int)(intptr_t)py.PyCapsule_GetPointer(capsule, CAPSULE_NAME) - 1;
    if (h < 0) return NULL;
    if (kwargs && py.PyObject_Size(kwargs) > 0) {
        py.PyErr_SetString(eTypeError, "CopperLang functions called from Python take positional arguments only");
        return NULL;
    }
    PySsize n = py.PyTuple_Size(args);
    if (n > 32) {
        py.PyErr_SetString(eTypeError, "too many arguments for a CopperLang function");
        return NULL;
    }
    Value argv[32];
    int pushed = 0;
    PyObj* result = NULL;
    for (PySsize i = 0; i < n; i++) {
        if (!fromPy(py.PyTuple_GetItem(args, i), &argv[i])) {
            copperErrorToPython();
            goto done;
        }
        vm_pushRoot(argv[i]);
        pushed++;
    }
    Value r;
    if (!vm_call(callables->items.values[h], (int)n, argv, &r)) {
        copperErrorToPython();
        goto done;
    }
    vm_pushRoot(r);
    pushed++;
    result = toPy(r, 0);
    if (!result) copperErrorToPython();
done:
    while (pushed-- > 0) vm_popRoot();
    return result;
}

static struct {
    const char* name;
    void* meth;
    int flags;
    const char* doc;
} copperMethod = {"copper_function", (void*)copperTrampoline, PY_METH_VARARGS | PY_METH_KEYWORDS, NULL};

static PyObj* wrapCallable(Value fn) {
    int h;
    if (freeCount > 0) {
        h = freeHandles[--freeCount];
        callables->items.values[h] = fn;
    } else {
        h = callables->items.count;
        listAppend(callables, fn);
    }
    PyObj* capsule = py.PyCapsule_New((void*)(intptr_t)(h + 1), CAPSULE_NAME, capsuleFree);
    if (!capsule) {
        callables->items.values[h] = NIL_VAL;
        return NULL;
    }
    PyObj* f = py.PyCFunction_NewEx(&copperMethod, capsule, NULL);
    py.Py_DecRef(capsule);
    return f;
}

/* ------------------------------------------------------------------ */
/* conversions                                                         */
/* ------------------------------------------------------------------ */

static bool isCallable(Value v) {
    if (IS_CLOSURE(v) || IS_NATIVE(v) || IS_BOUND_METHOD(v) || IS_CLASS(v)) return true;
    if (!IS_INSTANCE(v)) return false;
    bool found;
    classFindMethod(AS_INSTANCE(v)->klass, cstr("__call__"), &found);
    return found;
}

/* a new reference, or NULL with a CopperLang exception */
static PyObj* toPy(Value v, int depth) {
    if (depth > 200) {
        vm_raise(vm.valueError, "value nested too deeply to pass to Python");
        return NULL;
    }
    PyObj* r = NULL;
    if (IS_NIL(v)) {
        py.Py_IncRef(pyNone);
        return pyNone;
    }
    if (IS_BOOL(v)) r = py.PyBool_FromLong(AS_BOOL(v) ? 1 : 0);
    else if (IS_INT(v)) r = py.PyLong_FromLongLong(AS_INT(v));
    else if (IS_FLOAT(v)) r = py.PyFloat_FromDouble(AS_FLOAT(v));
    else if (IS_STRING(v)) r = py.PyUnicode_FromStringAndSize(AS_CSTRING(v), AS_STRING(v)->length);
    else if (isProxy(v)) {
        r = proxyObject(v);
        py.Py_IncRef(r);
        return r;
    } else if (IS_LIST(v) || IS_TUPLE(v)) {
        ObjList* l = AS_LIST(v);
        int n = l->items.count;
        bool tuple = IS_TUPLE(v);
        r = tuple ? py.PyTuple_New(n) : py.PyList_New(n);
        if (!r) { raisePyError(); return NULL; }
        for (int i = 0; i < n && i < l->items.count; i++) {
            PyObj* item = toPy(l->items.values[i], depth + 1);
            if (!item) {
                py.Py_DecRef(r);
                return NULL;
            }
            if (tuple) py.PyTuple_SetItem(r, i, item);
            else py.PyList_SetItem(r, i, item);
        }
        return r;
    } else if (IS_DICT(v) || IS_SET(v)) {
        Table* t = IS_DICT(v) ? &AS_DICT(v)->table : &AS_SET(v)->table;
        bool dict = IS_DICT(v);
        r = dict ? py.PyDict_New() : py.PySet_New(NULL);
        if (!r) { raisePyError(); return NULL; }
        for (int i = 0; i < t->entryCount; i++) {
            if (!t->entries[i].live) continue;
            Value key = t->entries[i].key, val = t->entries[i].value;
            PyObj* k = toPy(key, depth + 1);
            if (!k) { py.Py_DecRef(r); return NULL; }
            int rc;
            if (dict) {
                PyObj* x = toPy(val, depth + 1);
                if (!x) { py.Py_DecRef(k); py.Py_DecRef(r); return NULL; }
                rc = py.PyDict_SetItem(r, k, x);
                py.Py_DecRef(x);
            } else {
                rc = py.PySet_Add(r, k);
            }
            py.Py_DecRef(k);
            if (rc < 0) { py.Py_DecRef(r); raisePyError(); return NULL; }
        }
        return r;
    } else if (vm_isSlice(v)) {   /* a[1:2, ::3] on a Python object */
        Value parts[3];
        vm_sliceParts(v, &parts[0], &parts[1], &parts[2]);
        PyObj* p[3] = {NULL, NULL, NULL};
        for (int i = 0; i < 3; i++) {
            p[i] = toPy(parts[i], depth + 1);
            if (!p[i]) {
                for (int k = 0; k < i; k++) py.Py_DecRef(p[k]);
                return NULL;
            }
        }
        r = py.PySlice_New(p[0], p[1], p[2]);
        for (int i = 0; i < 3; i++) py.Py_DecRef(p[i]);
    } else if (isCallable(v)) {
        r = wrapCallable(v);
    } else {
        vm_raise(vm.typeError, "cannot pass a %s to Python", valueTypeName(v));
        return NULL;
    }
    if (!r) raisePyError();
    return r;
}

/* Python -> CopperLang: o is borrowed */
static bool fromPy(PyObj* o, Value* out) {
    if (o == pyNone) {
        *out = NIL_VAL;
        return true;
    }
    PyObj* ty = py.PyObject_Type(o);
    bool ok = true;
    if (ty == tBool) {
        *out = BOOL_VAL(o == pyTrue);
    } else if (ty == tInt) {
        long long x = py.PyLong_AsLongLong(o);
        if (x == -1 && py.PyErr_Occurred()) {   /* past 64 bits: stays a Python int */
            py.PyErr_Clear();
            *out = makeProxy(o);
        } else {
            *out = INT_VAL((int64_t)x);
        }
    } else if (ty == tFloat || (ty != tStr && py.PyObject_IsInstance(o, tFloat) == 1)) {
        *out = FLOAT_VAL(py.PyFloat_AsDouble(o));   /* numpy.float64 included */
    } else if (ty == tStr) {
        PySsize n;
        const char* s = py.PyUnicode_AsUTF8AndSize(o, &n);
        if (s) *out = OBJ_VAL(copyString(s, (int)n));
        else ok = raisePyError();
    } else if (ty == tTuple) {
        PySsize n = py.PyTuple_Size(o);
        ObjList* items = newList();
        vm_pushRoot(OBJ_VAL(items));
        for (PySsize i = 0; i < n && ok; i++) {
            Value v;
            ok = fromPy(py.PyTuple_GetItem(o, i), &v);
            if (ok) listAppend(items, v);
        }
        if (ok) *out = OBJ_VAL(newTuple(items->items.count, items->items.values));
        vm_popRoot();
    } else {
        *out = makeProxy(o);
    }
    py.Py_DecRef(ty);
    return ok;
}

/* converts a new reference (or a failure) and drops it */
static bool fromPyNew(PyObj* r, Value* out) {
    if (!r) return raisePyError();
    bool ok = fromPy(r, out);
    py.Py_DecRef(r);
    return ok;
}

/* lists, dicts, sets and tuples all the way down (python.to_copper) */
static bool deepFromPy(PyObj* o, Value* out, int depth) {
    if (depth > 200) return vm_raise(vm.valueError, "Python value nested too deeply");
    /* bytes become a list of ints, as byte data is everywhere in CopperLang */
    bool isList = py.PyObject_IsInstance(o, tList) == 1 || py.PyObject_IsInstance(o, tBytes) == 1 ||
                  py.PyObject_IsInstance(o, tByteArray) == 1;
    bool isTuple = py.PyObject_IsInstance(o, tTuple) == 1;
    bool isDict = !isList && !isTuple && py.PyObject_IsInstance(o, tDict) == 1;
    bool isSet = !isList && !isTuple && !isDict &&
                 (py.PyObject_IsInstance(o, tSet) == 1 || py.PyObject_IsInstance(o, tFrozenSet) == 1);
    if (!isList && !isTuple && !isDict && !isSet) return fromPy(o, out);
    if (isDict) {
        ObjDict* d = newDict();
        vm_pushRoot(OBJ_VAL(d));
        PySsize pos = 0;
        PyObj *k, *v;
        while (py.PyDict_Next(o, &pos, &k, &v)) {
            Value ck, cv;
            if (!deepFromPy(k, &ck, depth + 1)) { vm_popRoot(); return false; }
            vm_pushRoot(ck);
            bool ok = deepFromPy(v, &cv, depth + 1);
            if (ok) tableSet(&d->table, ck, cv);
            vm_popRoot();
            if (!ok) { vm_popRoot(); return false; }
        }
        vm_popRoot();
        *out = OBJ_VAL(d);
        return true;
    }
    ObjList* items = newList();
    vm_pushRoot(OBJ_VAL(items));
    PyObj* it = py.PyObject_GetIter(o);
    if (!it) { vm_popRoot(); return raisePyError(); }
    PyObj* x;
    while ((x = py.PyIter_Next(it))) {
        Value v;
        bool ok = deepFromPy(x, &v, depth + 1);
        py.Py_DecRef(x);
        if (!ok) { py.Py_DecRef(it); vm_popRoot(); return false; }
        listAppend(items, v);
    }
    py.Py_DecRef(it);
    if (py.PyErr_Occurred()) { vm_popRoot(); return raisePyError(); }
    if (isList) {
        *out = OBJ_VAL(items);
    } else if (isTuple) {
        *out = OBJ_VAL(newTuple(items->items.count, items->items.values));
    } else {
        ObjSet* s = newSet();
        vm_pushRoot(OBJ_VAL(s));
        for (int i = 0; i < items->items.count; i++) tableSet(&s->table, items->items.values[i], BOOL_VAL(true));
        vm_popRoot();
        *out = OBJ_VAL(s);
    }
    vm_popRoot();
    return true;
}

/* ------------------------------------------------------------------ */
/* PyObject: the proxy                                                 */
/* ------------------------------------------------------------------ */

static bool selfObj(Value self, PyObj** out) {
    if (!pyReady) return notStarted();
    if (!isProxy(self)) return vm_raise(vm.typeError, "expected a Python object");
    *out = proxyObject(self);
    return true;
}

#define PROXY_BEGIN                     \
    PyObj* o;                           \
    if (!selfObj(args[0], &o)) return false; \
    GIL_BEGIN

NATIVE(px_getattr) {
    PROXY_BEGIN;
    if (!IS_STRING(args[1])) GIL_RETURN(vm_raise(vm.typeError, "attribute name must be a str"));
    GIL_RETURN(fromPyNew(py.PyObject_GetAttrString(o, AS_CSTRING(args[1])), result));
}

NATIVE(px_setattr) {
    PROXY_BEGIN;
    if (!IS_STRING(args[1])) GIL_RETURN(vm_raise(vm.typeError, "attribute name must be a str"));
    PyObj* v = toPy(args[2], 0);
    if (!v) GIL_RETURN(false);
    int rc = py.PyObject_SetAttrString(o, AS_CSTRING(args[1]), v);
    py.Py_DecRef(v);
    *result = NIL_VAL;
    GIL_RETURN(rc < 0 ? raisePyError() : true);
}

NATIVE(px_call) {
    PROXY_BEGIN;
    int n = argc - 1;
    PyObj* tuple = py.PyTuple_New(n);
    if (!tuple) GIL_RETURN(raisePyError());
    for (int i = 0; i < n; i++) {
        PyObj* a = toPy(args[1 + i], 0);
        if (!a) {
            py.Py_DecRef(tuple);
            GIL_RETURN(false);
        }
        py.PyTuple_SetItem(tuple, i, a);
    }
    PyObj* kw = NULL;
    if (vm.kwargs && vm.kwargs->table.count > 0) {
        kw = toPy(OBJ_VAL(vm.kwargs), 0);
        if (!kw) {
            py.Py_DecRef(tuple);
            GIL_RETURN(false);
        }
    }
    PyObj* r = py.PyObject_Call(o, tuple, kw);
    py.Py_DecRef(tuple);
    if (kw) py.Py_DecRef(kw);
    GIL_RETURN(fromPyNew(r, result));
}

NATIVE(px_getitem) {
    PROXY_BEGIN;
    PyObj* k = toPy(args[1], 0);
    if (!k) GIL_RETURN(false);
    PyObj* r = py.PyObject_GetItem(o, k);
    py.Py_DecRef(k);
    GIL_RETURN(fromPyNew(r, result));
}

NATIVE(px_setitem) {
    PROXY_BEGIN;
    PyObj* k = toPy(args[1], 0);
    if (!k) GIL_RETURN(false);
    PyObj* v = toPy(args[2], 0);
    if (!v) {
        py.Py_DecRef(k);
        GIL_RETURN(false);
    }
    int rc = py.PyObject_SetItem(o, k, v);
    py.Py_DecRef(k);
    py.Py_DecRef(v);
    *result = NIL_VAL;
    GIL_RETURN(rc < 0 ? raisePyError() : true);
}

NATIVE(px_delitem) {
    PROXY_BEGIN;
    PyObj* k = toPy(args[1], 0);
    if (!k) GIL_RETURN(false);
    int rc = py.PyObject_DelItem(o, k);
    py.Py_DecRef(k);
    *result = NIL_VAL;
    GIL_RETURN(rc < 0 ? raisePyError() : true);
}

NATIVE(px_len) {
    UNUSED;
    PROXY_BEGIN;
    PySsize n = py.PyObject_Size(o);
    if (n < 0) GIL_RETURN(raisePyError());
    *result = INT_VAL((int64_t)n);
    GIL_RETURN(true);
}

NATIVE(px_contains) {
    PROXY_BEGIN;
    PyObj* x = toPy(args[1], 0);
    if (!x) GIL_RETURN(false);
    int rc = py.PySequence_Contains(o, x);
    py.Py_DecRef(x);
    if (rc < 0) GIL_RETURN(raisePyError());
    *result = BOOL_VAL(rc == 1);
    GIL_RETURN(true);
}

NATIVE(px_iter) {
    UNUSED;
    PROXY_BEGIN;
    PyObj* it = py.PyObject_GetIter(o);
    if (!it) GIL_RETURN(raisePyError());
    *result = makeProxy(it);
    py.Py_DecRef(it);
    GIL_RETURN(true);
}

NATIVE(px_next) {
    UNUSED;
    PROXY_BEGIN;
    PyObj* x = py.PyIter_Next(o);
    if (!x) {
        if (py.PyErr_Occurred()) GIL_RETURN(raisePyError());
        GIL_RETURN(vm_raise(vm.stopIteration, ""));
    }
    GIL_RETURN(fromPyNew(x, result));
}

NATIVE(px_bool) {
    UNUSED;
    PROXY_BEGIN;
    int t = py.PyObject_IsTrue(o);
    if (t < 0) GIL_RETURN(raisePyError());
    *result = BOOL_VAL(t == 1);
    GIL_RETURN(true);
}

static bool textOf(int argc, Value* args, Value* result, bool repr) {
    (void)argc;
    PROXY_BEGIN;
    PyObj* s = repr ? py.PyObject_Repr(o) : py.PyObject_Str(o);
    GIL_RETURN(fromPyNew(s, result));
}
NATIVE(px_str) { return textOf(argc, args, result, false); }
NATIVE(px_repr) { return textOf(argc, args, result, true); }

NATIVE(px_format) {
    PROXY_BEGIN;
    PyObj* spec = toPy(argc > 1 ? args[1] : OBJ_VAL(cstr("")), 0);
    if (!spec) GIL_RETURN(false);
    PyObj* r = py.PyObject_Format(o, spec);
    py.Py_DecRef(spec);
    GIL_RETURN(fromPyNew(r, result));
}

NATIVE(px_hash) {
    UNUSED;
    PROXY_BEGIN;
    PySsize h = py.PyObject_Hash(o);
    if (h == -1 && py.PyErr_Occurred()) GIL_RETURN(raisePyError());
    *result = INT_VAL((int64_t)h);
    GIL_RETURN(true);
}

static bool richCompare(int argc, Value* args, Value* result, int op) {
    (void)argc;
    PROXY_BEGIN;
    PyObj* other = toPy(args[1], 0);
    if (!other) GIL_RETURN(false);
    PyObj* r = py.PyObject_RichCompare(o, other, op);
    py.Py_DecRef(other);
    GIL_RETURN(fromPyNew(r, result));
}
NATIVE(px_eq) { return richCompare(argc, args, result, PY_EQ); }
NATIVE(px_ne) { return richCompare(argc, args, result, PY_NE); }
NATIVE(px_lt) { return richCompare(argc, args, result, PY_LT); }
NATIVE(px_le) { return richCompare(argc, args, result, PY_LE); }
NATIVE(px_gt) { return richCompare(argc, args, result, PY_GT); }
NATIVE(px_ge) { return richCompare(argc, args, result, PY_GE); }

static PyObj* powerOf(PyObj* a, PyObj* b) { return py.PyNumber_Power(a, b, pyNone); }

static bool binaryOp(int argc, Value* args, Value* result, BinaryFn fn, bool reflected) {
    (void)argc;
    PROXY_BEGIN;
    PyObj* other = toPy(args[1], 0);
    if (!other) GIL_RETURN(false);
    PyObj* r = reflected ? fn(other, o) : fn(o, other);
    py.Py_DecRef(other);
    GIL_RETURN(fromPyNew(r, result));
}

#define BINOP(name, expr)                                                                  \
    NATIVE(px_##name) { return binaryOp(argc, args, result, expr, false); }                \
    NATIVE(px_r##name) { return binaryOp(argc, args, result, expr, true); }
BINOP(add, py.PyNumber_Add)
BINOP(sub, py.PyNumber_Subtract)
BINOP(mul, py.PyNumber_Multiply)
BINOP(truediv, py.PyNumber_TrueDivide)
BINOP(floordiv, py.PyNumber_FloorDivide)
BINOP(mod, py.PyNumber_Remainder)
BINOP(pow, powerOf)
BINOP(and, py.PyNumber_And)
BINOP(or, py.PyNumber_Or)
BINOP(xor, py.PyNumber_Xor)
BINOP(lshift, py.PyNumber_Lshift)
BINOP(rshift, py.PyNumber_Rshift)
BINOP(matmul, py.PyNumber_MatrixMultiply)

static bool unaryOp(int argc, Value* args, Value* result, UnaryFn fn) {
    (void)argc;
    PROXY_BEGIN;
    GIL_RETURN(fromPyNew(fn(o), result));
}
NATIVE(px_neg) { return unaryOp(argc, args, result, py.PyNumber_Negative); }
NATIVE(px_invert) { return unaryOp(argc, args, result, py.PyNumber_Invert); }
NATIVE(px_abs) { return unaryOp(argc, args, result, py.PyNumber_Absolute); }
NATIVE(px_int) { return unaryOp(argc, args, result, py.PyNumber_Long); }
NATIVE(px_float) { return unaryOp(argc, args, result, py.PyNumber_Float); }
NATIVE(px_index) { return unaryOp(argc, args, result, py.PyNumber_Index); }

/* with python_object as x: */
NATIVE(px_enter) {
    UNUSED;
    PROXY_BEGIN;
    PyObj* m = py.PyObject_GetAttrString(o, "__enter__");
    if (!m) GIL_RETURN(raisePyError());
    PyObj* empty = py.PyTuple_New(0);
    PyObj* r = py.PyObject_Call(m, empty, NULL);
    py.Py_DecRef(empty);
    py.Py_DecRef(m);
    GIL_RETURN(fromPyNew(r, result));
}

NATIVE(px_exit) {
    PROXY_BEGIN;
    PyObj* m = py.PyObject_GetAttrString(o, "__exit__");
    if (!m) GIL_RETURN(raisePyError());
    PyObj* exitArgs = py.PyTuple_New(3);
    bool failing = argc > 2 && !IS_NIL(args[2]);
    if (failing) {   /* a CopperLang exception: Python sees a CopperError with its message */
        char text[1024] = "CopperLang error";
        ObjString* s = vm_toString(args[2]);
        if (s) snprintf(text, sizeof text, "%s", s->chars);
        PyObj* msg = py.PyUnicode_FromStringAndSize(text, (PySsize)strlen(text));
        PyObj* one = py.PyTuple_New(1);
        py.PyTuple_SetItem(one, 0, msg);
        PyObj* exc = py.PyObject_Call(eCopperError, one, NULL);
        py.Py_DecRef(one);
        py.Py_IncRef(eCopperError);
        py.PyTuple_SetItem(exitArgs, 0, eCopperError);
        py.PyTuple_SetItem(exitArgs, 1, exc ? exc : (py.Py_IncRef(pyNone), pyNone));
        py.Py_IncRef(pyNone);
        py.PyTuple_SetItem(exitArgs, 2, pyNone);
    } else {
        for (int i = 0; i < 3; i++) {
            py.Py_IncRef(pyNone);
            py.PyTuple_SetItem(exitArgs, i, pyNone);
        }
    }
    PyObj* r = py.PyObject_Call(m, exitArgs, NULL);
    py.Py_DecRef(exitArgs);
    py.Py_DecRef(m);
    GIL_RETURN(fromPyNew(r, result));
}

/* ------------------------------------------------------------------ */
/* the module                                                          */
/* ------------------------------------------------------------------ */

static PyObj* evalIn(const char* code) {
    return py.PyRun_String(code, PY_EVAL_INPUT, pyMain, pyMain);
}

static void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static void* pyLibrary;

/* _init(library, home, sys_path, executable): loads and starts Python */
NATIVE(p_init) {
    if (pyReady) RETURN(BOOL_VAL(true));
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "_init(library, home, path, executable)");
    const char* lib = AS_CSTRING(args[0]);
    char err[700] = "";
    void* h = dynlib_openEx(lib, DYNLIB_GLOBAL, err, sizeof err);
    if (!h) return vm_raise(vm.importError, "%s", err[0] ? err : "cannot load the Python library");
    for (int i = 0; pySymbols[i].name; i++) {
        *pySymbols[i].slot = dynlib_symbol(h, pySymbols[i].name);
        if (!*pySymbols[i].slot) {
            dynlib_close(h);
            return vm_raise(vm.importError, "'%s' is not a Python 3 library (no %s)", lib, pySymbols[i].name);
        }
    }
    pyLibrary = h;
    if (!py.Py_IsInitialized()) {
        /* its home, so it finds its standard library wherever copper runs from; only
           for the start, so later subprocesses do not inherit it */
        const char* oldHome = getenv("PYTHONHOME");
        char* saved = oldHome ? strdup(oldHome) : NULL;
        if (argc > 1 && IS_STRING(args[1])) setEnv("PYTHONHOME", AS_CSTRING(args[1]));
        py.Py_InitializeEx(0);   /* 0: Ctrl-C stays copper's */
        setEnv("PYTHONHOME", saved);
        free(saved);
        if (!py.Py_IsInitialized()) return vm_raise(vm.importError, "Python did not start");
    }
    /* the GIL is ours here */
    pyMain = py.PyModule_GetDict(py.PyImport_AddModule("__main__"));
    py.Py_IncRef(pyMain);
    pyNone = evalIn("None");
    pyTrue = evalIn("True");
    struct { PyObj** slot; const char* name; } names[] = {
        {&tInt, "int"}, {&tFloat, "float"}, {&tStr, "str"}, {&tBool, "bool"}, {&tTuple, "tuple"}, {&tList, "list"},
        {&tDict, "dict"}, {&tSet, "set"}, {&tFrozenSet, "frozenset"}, {&tBytes, "bytes"},
        {&tByteArray, "bytearray"}, {&eKeyError, "KeyError"},
        {&eIndexError, "IndexError"}, {&eTypeError, "TypeError"}, {&eValueError, "ValueError"},
        {&eAttributeError, "AttributeError"}, {&eZeroDivision, "ZeroDivisionError"}, {&eImportError, "ImportError"},
        {&eOSError, "OSError"}, {&eStopIteration, "StopIteration"}, {&eRuntimeError, "RuntimeError"}};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) *names[i].slot = evalIn(names[i].name);
    PyObj* r = py.PyRun_String(
        "class CopperError(Exception):\n"
        "    \"\"\"an exception raised by CopperLang code called from Python\"\"\"\n"
        "import sys as _copper_sys, io as _copper_io\n"
        "for _copper_name in ('stdout', 'stderr'):\n"
        "    try:\n"   /* unbuffered, so Python's output and copper's stay in order */
        "        _copper_old = getattr(_copper_sys, _copper_name)\n"
        "        _copper_old.flush()\n"
        "        setattr(_copper_sys, _copper_name, _copper_io.TextIOWrapper(_copper_io.FileIO(_copper_old.fileno(), 'w', closefd=False),\n"
        "                encoding='utf-8', errors='backslashreplace', write_through=True))\n"
        "    except Exception:\n"
        "        pass\n"
        "if not getattr(_copper_sys, 'argv', None):\n"
        "    _copper_sys.argv = ['copper']\n",
        PY_FILE_INPUT, pyMain, pyMain);
    if (r) py.Py_DecRef(r);
    else py.PyErr_Clear();
    eCopperError = evalIn("CopperError");
    PyObj* tb = py.PyImport_ImportModule("traceback");
    if (tb) {
        formatException = py.PyObject_GetAttrString(tb, "format_exception");
        py.Py_DecRef(tb);
    }
    py.PyErr_Clear();
    /* sys.path and sys.executable as the probed interpreter had them (venvs included) */
    if (argc > 2 && IS_SEQ(args[2])) {
        PyObj* path = toPy(args[2], 0);
        if (path) {
            py.PyDict_SetItemString(pyMain, "_copper_path", path);
            py.Py_DecRef(path);
            r = py.PyRun_String("_copper_sys.path[:] = _copper_path\ndel _copper_path\n", PY_FILE_INPUT, pyMain, pyMain);
            if (r) py.Py_DecRef(r);
        }
        py.PyErr_Clear();
    }
    if (argc > 3 && IS_STRING(args[3])) {
        PyObj* exe = toPy(args[3], 0);
        if (exe) {
            py.PyDict_SetItemString(pyMain, "_copper_exe", exe);
            py.Py_DecRef(exe);
            r = py.PyRun_String("_copper_sys.executable = _copper_exe\ndel _copper_exe\n", PY_FILE_INPUT, pyMain, pyMain);
            if (r) py.Py_DecRef(r);
        }
        py.PyErr_Clear();
    }
    bool missing = !pyNone || !pyTrue || !tInt || !tFloat || !tStr || !eCopperError;
    pyMainThread = py.PyThread_get_thread_ident();
    py.PyEval_SaveThread();   /* other Python threads may run between our calls */
    if (missing) return vm_raise(vm.importError, "Python started, but its builtins are not usable");
    pyReady = true;
    RETURN(BOOL_VAL(true));
}

NATIVE(p_ready) { UNUSED; RETURN(BOOL_VAL(pyReady)); }

NATIVE(p_import) {
    UNUSED;
    if (!pyReady) return notStarted();
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "import_module() needs a module name");
    GIL_BEGIN;
    GIL_RETURN(fromPyNew(py.PyImport_ImportModule(AS_CSTRING(args[0])), result));
}

/* eval(expression, namespace=nil) / exec(code, namespace=nil): namespace is a Python dict
   proxy; by default __main__'s */
static bool runCode(int argc, Value* args, Value* result, int mode) {
    if (!pyReady) return notStarted();
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "Python code must be a str");
    PyObj* ns = pyMain;
    if (argc > 1 && !IS_NIL(args[1])) {
        if (!isProxy(args[1])) return vm_raise(vm.typeError, "the namespace must be a Python dict");
        ns = proxyObject(args[1]);
    }
    GIL_BEGIN;
    PyObj* r = py.PyRun_String(AS_CSTRING(args[0]), mode, ns, ns);
    if (mode == PY_FILE_INPUT && r) {
        py.Py_DecRef(r);
        *result = NIL_VAL;
        GIL_RETURN(true);
    }
    GIL_RETURN(fromPyNew(r, result));
}
NATIVE(p_eval) { return runCode(argc, args, result, PY_EVAL_INPUT); }
NATIVE(p_exec) { return runCode(argc, args, result, PY_FILE_INPUT); }

NATIVE(p_to_copper) {
    UNUSED;
    if (!isProxy(args[0])) RETURN(args[0]);   /* already a CopperLang value */
    if (!pyReady) return notStarted();
    GIL_BEGIN;
    GIL_RETURN(deepFromPy(proxyObject(args[0]), result, 0));
}

/* to_python(value): the Python object a value converts to, as a proxy (a CopperLang list
   becomes a Python list you can hand around without copying it again) */
NATIVE(p_to_python) {
    UNUSED;
    if (!pyReady) return notStarted();
    GIL_BEGIN;
    PyObj* o = toPy(args[0], 0);
    if (!o) GIL_RETURN(false);
    *result = makeProxy(o);
    py.Py_DecRef(o);
    GIL_RETURN(true);
}

/* bytes(data): Python bytes from a str (UTF-8) or a list of ints 0..255 */
NATIVE(p_bytes) {
    UNUSED;
    if (!pyReady) return notStarted();
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "bytes()", &data, &len)) return false;
    GIL_BEGIN;
    PyObj* b = py.PyBytes_FromStringAndSize((const char*)data, len);
    free(data);
    if (!b) GIL_RETURN(raisePyError());
    *result = makeProxy(b);
    py.Py_DecRef(b);
    GIL_RETURN(true);
}

static ObjModule* initPython(void) {
    ObjString* name = cstr("python");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    proxyClass = defineNativeClass(g, "PyObject", NULL);
    pythonErrorClass = defineNativeClass(g, "PythonError", vm.errorClass);
    vm_addObjRoot((Obj**)&proxyClass);
    vm_addObjRoot((Obj**)&pythonErrorClass);
    callables = newList();
    vm_addObjRoot((Obj**)&callables);
    pendingCopperError = NIL_VAL;
    vm_addValueRoot(&pendingCopperError);

    Table* pm = &proxyClass->methods;
    defineNative(pm, "__getattr__", px_getattr, 2, 2);
    defineNative(pm, "__setattr__", px_setattr, 3, 3);
    defineNative(pm, "__call__", px_call, 1, -1);
    defineNative(pm, "__getitem__", px_getitem, 2, 2);
    defineNative(pm, "__setitem__", px_setitem, 3, 3);
    defineNative(pm, "__delitem__", px_delitem, 2, 2);
    defineNative(pm, "__len__", px_len, 1, 1);
    defineNative(pm, "__contains__", px_contains, 2, 2);
    defineNative(pm, "__iter__", px_iter, 1, 1);
    defineNative(pm, "__next__", px_next, 1, 1);
    defineNative(pm, "__bool__", px_bool, 1, 1);
    defineNative(pm, "__str__", px_str, 1, 1);
    defineNative(pm, "__repr__", px_repr, 1, 1);
    defineNative(pm, "__format__", px_format, 1, 2);
    defineNative(pm, "__hash__", px_hash, 1, 1);
    defineNative(pm, "__eq__", px_eq, 2, 2);
    defineNative(pm, "__ne__", px_ne, 2, 2);
    defineNative(pm, "__lt__", px_lt, 2, 2);
    defineNative(pm, "__le__", px_le, 2, 2);
    defineNative(pm, "__gt__", px_gt, 2, 2);
    defineNative(pm, "__ge__", px_ge, 2, 2);
    static const struct { const char* name; NativeFn fn; } ops[] = {
        {"__add__", px_add}, {"__radd__", px_radd}, {"__sub__", px_sub}, {"__rsub__", px_rsub},
        {"__mul__", px_mul}, {"__rmul__", px_rmul}, {"__truediv__", px_truediv}, {"__rtruediv__", px_rtruediv},
        {"__floordiv__", px_floordiv}, {"__rfloordiv__", px_rfloordiv}, {"__mod__", px_mod}, {"__rmod__", px_rmod},
        {"__pow__", px_pow}, {"__rpow__", px_rpow}, {"__and__", px_and}, {"__rand__", px_rand},
        {"__or__", px_or}, {"__ror__", px_ror}, {"__xor__", px_xor}, {"__rxor__", px_rxor},
        {"__lshift__", px_lshift}, {"__rlshift__", px_rlshift}, {"__rshift__", px_rshift},
        {"__rrshift__", px_rrshift}, {"__matmul__", px_matmul}, {"__rmatmul__", px_rmatmul}, {NULL, NULL}};
    for (int i = 0; ops[i].name; i++) defineNative(pm, ops[i].name, ops[i].fn, 2, 2);
    defineNative(pm, "__neg__", px_neg, 1, 1);
    defineNative(pm, "__invert__", px_invert, 1, 1);
    defineNative(pm, "__abs__", px_abs, 1, 1);
    defineNative(pm, "__int__", px_int, 1, 1);
    defineNative(pm, "__float__", px_float, 1, 1);
    defineNative(pm, "__index__", px_index, 1, 1);
    defineNative(pm, "__enter__", px_enter, 1, 1);
    defineNative(pm, "__exit__", px_exit, 1, 4);
    /* defineNative fills the table directly: the hooks these dunders stand for go on by hand */
    proxyClass->hasSetattr = true;
    proxyClass->hasTruth = true;
    proxyClass->hasHash = true;

    defineNative(g, "_init", p_init, 1, 4);
    defineNative(g, "_ready", p_ready, 0, 0);
    defineNative(g, "_import_module", p_import, 1, 1);
    defineNative(g, "_eval", p_eval, 1, 2);
    defineNative(g, "_exec", p_exec, 1, 2);
    defineNative(g, "_to_copper", p_to_copper, 1, 1);
    defineNative(g, "_to_python", p_to_python, 1, 1);
    defineNative(g, "_bytes", p_bytes, 1, 1);
    vm_pop();
    vm_pop();
    return m;
}

void registerPython(void) { registerNativeModule("python", initPython); }
