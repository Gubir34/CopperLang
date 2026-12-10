/* tensor: n-dimensional float32 arrays with numpy-style broadcasting, the numeric core of the
   nn module. Tensors are always contiguous (row-major) and every operation returns a new
   tensor, except the in-place methods ending in _ (add_, mul_, fill_, copy_, zero_).
   The data is allocated through the VM, so the collector sees tensor memory. */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../table.h"
#include "../util.h"
#include "../vm.h"
#include "modules.h"

#define TMAXDIM 8

typedef struct {
    int ndim;
    int64_t shape[TMAXDIM];
    int64_t size;
    float* data;
} Tensor;

static ObjClass* tensorClass;

static void tensorFree(void* p) {
    Tensor* t = (Tensor*)p;
    reallocate(t->data, sizeof(float) * (size_t)(t->size > 0 ? t->size : 1), 0);
    reallocate(t, sizeof(Tensor), 0);
}

static Tensor* asTensor(Value v) {
    if (!IS_INSTANCE(v) || !AS_INSTANCE(v)->foreign) return NULL;
    for (ObjClass* k = AS_INSTANCE(v)->klass; k; k = k->superclass)
        if (k == tensorClass) return (Tensor*)AS_INSTANCE(v)->foreign;
    return NULL;
}

static bool newTensor(int ndim, const int64_t* shape, Value* outv, Tensor** out) {
    int64_t size = 1;
    for (int i = 0; i < ndim; i++) {
        if (shape[i] < 0) return vm_raise(vm.valueError, "negative dimension %lld", (long long)shape[i]);
        if (shape[i] > 0 && size > ((int64_t)1 << 40) / shape[i]) return vm_raise(vm.valueError, "tensor too large");
        size *= shape[i];
    }
    float* data = (float*)reallocate(NULL, 0, sizeof(float) * (size_t)(size > 0 ? size : 1));
    Tensor* t = (Tensor*)reallocate(NULL, 0, sizeof(Tensor));
    t->ndim = ndim;
    for (int i = 0; i < ndim; i++) t->shape[i] = shape[i];
    t->size = size;
    t->data = data;
    ObjInstance* in = newInstance(tensorClass);
    in->foreign = t;
    in->foreignFree = tensorFree;
    *outv = OBJ_VAL(in);
    *out = t;
    return true;
}

static bool newLike(const Tensor* like, Value* outv, Tensor** out) {
    return newTensor(like->ndim, like->shape, outv, out);
}

static void shapeText(const Tensor* t, char* buf, size_t n) {
    size_t w = (size_t)snprintf(buf, n, "(");
    for (int i = 0; i < t->ndim && w < n; i++)
        w += (size_t)snprintf(buf + w, n - w, i ? ", %lld" : "%lld", (long long)t->shape[i]);
    if (t->ndim == 1 && w < n) w += (size_t)snprintf(buf + w, n - w, ",");
    if (w < n) snprintf(buf + w, n - w, ")");
}

/* ------------------------------------------------------------------ */
/* converting values                                                   */
/* ------------------------------------------------------------------ */

static bool isNumber(Value v) { return IS_INT(v) || IS_FLOAT(v) || IS_BOOL(v); }

static double numberOf(Value v) {
    if (IS_INT(v)) return (double)AS_INT(v);
    if (IS_FLOAT(v)) return AS_FLOAT(v);
    return AS_BOOL(v) ? 1.0 : 0.0;
}

static ValueArray* seqItems(Value v) {
    if (IS_LIST(v)) return &AS_LIST(v)->items;
    if (IS_TUPLE(v)) return &AS_TUPLE(v)->items;
    return NULL;
}

static bool nestedShape(Value v, int* ndim, int64_t* shape) {
    *ndim = 0;
    for (;;) {
        Tensor* t = asTensor(v);
        if (t) {
            if (*ndim + t->ndim > TMAXDIM) return vm_raise(vm.valueError, "too many dimensions");
            for (int i = 0; i < t->ndim; i++) shape[(*ndim)++] = t->shape[i];
            return true;
        }
        ValueArray* items = seqItems(v);
        if (!items) {
            if (isNumber(v)) return true;
            return vm_raise(vm.typeError, "a tensor holds numbers, not %s", valueTypeName(v));
        }
        if (*ndim == TMAXDIM) return vm_raise(vm.valueError, "too many dimensions");
        shape[(*ndim)++] = items->count;
        if (items->count == 0) return true;
        v = items->values[0];
    }
}

static bool fillNested(Value v, int depth, int ndim, const int64_t* shape, float** cursor) {
    Tensor* t = asTensor(v);
    if (t) {
        if (t->ndim != ndim - depth) return vm_raise(vm.valueError, "the nested lists are ragged");
        for (int i = 0; i < t->ndim; i++)
            if (t->shape[i] != shape[depth + i]) return vm_raise(vm.valueError, "the nested lists are ragged");
        if (t->size) memcpy(*cursor, t->data, sizeof(float) * (size_t)t->size);
        *cursor += t->size;
        return true;
    }
    if (depth == ndim) {
        if (!isNumber(v)) return vm_raise(vm.valueError, "the nested lists are ragged");
        *(*cursor)++ = (float)numberOf(v);
        return true;
    }
    ValueArray* items = seqItems(v);
    if (!items || items->count != shape[depth]) return vm_raise(vm.valueError, "the nested lists are ragged");
    for (int i = 0; i < items->count; i++)
        if (!fillNested(items->values[i], depth + 1, ndim, shape, cursor)) return false;
    return true;
}

/* a tensor for a tensor, number or nested list; a new one is not rooted */
static bool toTensor(Value v, Value* outv, Tensor** out) {
    Tensor* t = asTensor(v);
    if (t) {
        *outv = v;
        *out = t;
        return true;
    }
    int nd;
    int64_t shape[TMAXDIM];
    if (!nestedShape(v, &nd, shape)) return false;
    if (!newTensor(nd, shape, outv, out)) return false;
    float* cursor = (*out)->data;
    return fillNested(v, 0, nd, shape, &cursor);
}

static bool argTensor(Value v, const char* what, Tensor** out) {
    *out = asTensor(v);
    if (!*out) return vm_raise(vm.typeError, "%s needs a tensor, not %s", what, valueTypeName(v));
    return true;
}

/* positional argument pos, else keyword name, else dflt */
static Value argOr(int argc, Value* args, int pos, const char* name, Value dflt) {
    if (pos < argc) return args[pos];
    Value v;
    if (name && getKwarg(name, &v)) return v;
    return dflt;
}

/* a shape from f(2, 3), f((2, 3)) or f([2, 3]): args[first..argc) */
static bool parseShape(int argc, Value* args, int first, int* ndim, int64_t* shape) {
    Value* items = args + first;
    int n = argc - first;
    if (n == 1 && seqItems(args[first])) {
        ValueArray* a = seqItems(args[first]);
        items = a->values;
        n = a->count;
    }
    if (n > TMAXDIM) return vm_raise(vm.valueError, "too many dimensions");
    for (int i = 0; i < n; i++) {
        if (!IS_INT(items[i])) return vm_raise(vm.typeError, "a shape holds ints, not %s", valueTypeName(items[i]));
        shape[i] = AS_INT(items[i]);
    }
    *ndim = n;
    return true;
}

static bool normAxis(Value v, int ndim, int* out) {
    if (!IS_INT(v)) return vm_raise(vm.typeError, "an axis is an int, not %s", valueTypeName(v));
    int64_t a = AS_INT(v);
    if (a < 0) a += ndim;
    if (a < 0 || a >= (ndim > 0 ? ndim : 1)) return vm_raise(vm.indexError, "axis %lld is out of range", (long long)AS_INT(v));
    *out = (int)a;
    return true;
}

/* ------------------------------------------------------------------ */
/* element-wise kernels                                                */
/* ------------------------------------------------------------------ */

typedef void (*BinKernel)(const float* a, int64_t sa, const float* b, int64_t sb, float* o, int64_t n);

#define DEFINE_BINOP(NAME, EXPR)                                                                   \
    static void NAME(const float* a, int64_t sa, const float* b, int64_t sb, float* o, int64_t n) { \
        if (sa == 1 && sb == 1) {                                                                  \
            for (int64_t i = 0; i < n; i++) { float x = a[i], y = b[i]; o[i] = (EXPR); }           \
        } else if (sa == 1 && sb == 0) {                                                           \
            float y = b[0];                                                                        \
            for (int64_t i = 0; i < n; i++) { float x = a[i]; o[i] = (EXPR); }                     \
        } else if (sa == 0 && sb == 1) {                                                           \
            float x = a[0];                                                                        \
            for (int64_t i = 0; i < n; i++) { float y = b[i]; o[i] = (EXPR); }                     \
        } else {                                                                                   \
            for (int64_t i = 0; i < n; i++) { float x = a[i * sa], y = b[i * sb]; o[i] = (EXPR); } \
        }                                                                                          \
    }

DEFINE_BINOP(k_add, x + y)
DEFINE_BINOP(k_sub, x - y)
DEFINE_BINOP(k_mul, x * y)
DEFINE_BINOP(k_div, x / y)
DEFINE_BINOP(k_pow, powf(x, y))
DEFINE_BINOP(k_max, (x > y || isnan(x)) ? x : y)
DEFINE_BINOP(k_min, (x < y || isnan(x)) ? x : y)
DEFINE_BINOP(k_eq, x == y ? 1.0f : 0.0f)
DEFINE_BINOP(k_ne, x != y ? 1.0f : 0.0f)
DEFINE_BINOP(k_lt, x < y ? 1.0f : 0.0f)
DEFINE_BINOP(k_le, x <= y ? 1.0f : 0.0f)
DEFINE_BINOP(k_gt, x > y ? 1.0f : 0.0f)
DEFINE_BINOP(k_ge, x >= y ? 1.0f : 0.0f)
DEFINE_BINOP(k_rsub, y - x)
DEFINE_BINOP(k_rdiv, y / x)
DEFINE_BINOP(k_rpow, powf(y, x))
DEFINE_BINOP(k_mod, x - floorf(x / y) * y)
DEFINE_BINOP(k_atan2, atan2f(x, y))

static bool broadcastShape(const Tensor* a, const Tensor* b, int* ndim, int64_t* shape) {
    int n = a->ndim > b->ndim ? a->ndim : b->ndim;
    for (int i = 0; i < n; i++) {
        int ia = i - (n - a->ndim), ib = i - (n - b->ndim);
        int64_t da = ia < 0 ? 1 : a->shape[ia];
        int64_t db = ib < 0 ? 1 : b->shape[ib];
        if (da != db && da != 1 && db != 1) {
            char sa[96], sb[96];
            shapeText(a, sa, sizeof sa);
            shapeText(b, sb, sizeof sb);
            return vm_raise(vm.valueError, "shapes %s and %s cannot be broadcast together", sa, sb);
        }
        shape[i] = da == 1 ? db : da;
    }
    *ndim = n;
    return true;
}

/* strides of t inside an output of shape oshape (0 along broadcast dimensions) */
static void stridesIn(const Tensor* t, int nd, const int64_t* oshape, int64_t* s) {
    int64_t st = 1;
    for (int d = nd - 1; d >= 0; d--) {
        int td = d - (nd - t->ndim);
        if (td < 0) {
            s[d] = 0;
            continue;
        }
        int64_t dim = t->shape[td];
        s[d] = (dim == 1 && oshape[d] != 1) ? 0 : st;
        st *= dim;
    }
}

static void applyBinary(const Tensor* a, const Tensor* b, Tensor* o, BinKernel k) {
    if (o->size == 0) return;
    if (a->size == o->size && b->size == o->size && a->ndim == b->ndim) {
        k(a->data, 1, b->data, 1, o->data, o->size);
        return;
    }
    if (b->size == 1 && a->size == o->size) {
        k(a->data, 1, b->data, 0, o->data, o->size);
        return;
    }
    if (a->size == 1 && b->size == o->size) {
        k(a->data, 0, b->data, 1, o->data, o->size);
        return;
    }
    int nd = o->ndim;
    int64_t sa[TMAXDIM], sb[TMAXDIM], idx[TMAXDIM];
    stridesIn(a, nd, o->shape, sa);
    stridesIn(b, nd, o->shape, sb);
    int64_t inner = o->shape[nd - 1];
    int64_t rows = o->size / inner;
    int64_t offa = 0, offb = 0;
    for (int d = 0; d < nd; d++) idx[d] = 0;
    for (int64_t r = 0; r < rows; r++) {
        k(a->data + offa, sa[nd - 1], b->data + offb, sb[nd - 1], o->data + r * inner, inner);
        for (int d = nd - 2; d >= 0; d--) {
            idx[d]++;
            offa += sa[d];
            offb += sb[d];
            if (idx[d] < o->shape[d]) break;
            offa -= sa[d] * o->shape[d];
            offb -= sb[d] * o->shape[d];
            idx[d] = 0;
        }
    }
}

static bool binary(Value av, Value bv, BinKernel k, Value* result) {
    Value at, bt;
    Tensor *a, *b;
    if (!toTensor(av, &at, &a)) return false;
    vm_pushRoot(at);
    if (!toTensor(bv, &bt, &b)) {
        vm_popRoot();
        return false;
    }
    vm_pushRoot(bt);
    int nd;
    int64_t shape[TMAXDIM];
    Value ov;
    Tensor* o;
    bool ok = broadcastShape(a, b, &nd, shape) && newTensor(nd, shape, &ov, &o);
    if (ok) {
        applyBinary(a, b, o, k);
        *result = ov;
    }
    vm_popRoot();
    vm_popRoot();
    return ok;
}

#define BINARY_METHOD(NAME, KERNEL) \
    NATIVE(NAME) {                  \
        UNUSED;                     \
        return binary(args[0], args[1], KERNEL, result); \
    }

BINARY_METHOD(t_add, k_add)
BINARY_METHOD(t_sub, k_sub)
BINARY_METHOD(t_rsub, k_rsub)
BINARY_METHOD(t_mul, k_mul)
BINARY_METHOD(t_div, k_div)
BINARY_METHOD(t_rdiv, k_rdiv)
BINARY_METHOD(t_pow, k_pow)
BINARY_METHOD(t_rpow, k_rpow)
BINARY_METHOD(t_mod, k_mod)
BINARY_METHOD(t_eq, k_eq)
BINARY_METHOD(t_ne, k_ne)
BINARY_METHOD(t_lt, k_lt)
BINARY_METHOD(t_le, k_le)
BINARY_METHOD(t_gt, k_gt)
BINARY_METHOD(t_ge, k_ge)
BINARY_METHOD(n_maximum, k_max)
BINARY_METHOD(n_minimum, k_min)
BINARY_METHOD(n_atan2, k_atan2)

/* in place: self op= other, other broadcast to self's shape */
static bool inplace(Value self, Value other, BinKernel k, Value* result) {
    Tensor* a;
    if (!argTensor(self, "an in-place operation", &a)) return false;
    Value bt;
    Tensor* b;
    if (!toTensor(other, &bt, &b)) return false;
    vm_pushRoot(bt);
    int nd;
    int64_t shape[TMAXDIM];
    bool ok = broadcastShape(a, b, &nd, shape);
    if (ok && (nd != a->ndim || memcmp(shape, a->shape, sizeof(int64_t) * (size_t)nd) != 0))
        ok = vm_raise(vm.valueError, "the result does not have the shape of the tensor changed in place");
    if (ok) applyBinary(a, b, a, k);
    vm_popRoot();
    if (ok) *result = self;
    return ok;
}

/* add_(other, alpha=1): self += alpha * other */
NATIVE(t_add_) {
    Value alphaV = argOr(argc, args, 2, "alpha", INT_VAL(1));
    if (!isNumber(alphaV)) return vm_raise(vm.typeError, "alpha must be a number");
    double alpha = numberOf(alphaV);
    if (alpha == 1.0) return inplace(args[0], args[1], k_add, result);
    Tensor* b = asTensor(args[1]);
    Tensor* a;
    if (!argTensor(args[0], "add_", &a)) return false;
    if (b && b->size == a->size && b->ndim == a->ndim) {
        float al = (float)alpha;
        for (int64_t i = 0; i < a->size; i++) a->data[i] += al * b->data[i];
        RETURN(args[0]);
    }
    Value scaled;
    if (!binary(args[1], FLOAT_VAL(alpha), k_mul, &scaled)) return false;
    vm_pushRoot(scaled);
    bool ok = inplace(args[0], scaled, k_add, result);
    vm_popRoot();
    return ok;
}

NATIVE(t_mul_) {
    UNUSED;
    return inplace(args[0], args[1], k_mul, result);
}

NATIVE(t_div_) {
    UNUSED;
    return inplace(args[0], args[1], k_div, result);
}

NATIVE(t_sub_) {
    UNUSED;
    return inplace(args[0], args[1], k_sub, result);
}

NATIVE(t_copy_) {
    UNUSED;
    Tensor* a;
    if (!argTensor(args[0], "copy_", &a)) return false;
    Value bt;
    Tensor* b;
    if (!toTensor(args[1], &bt, &b)) return false;
    vm_pushRoot(bt);
    bool ok;
    if (b->size == a->size) {
        memcpy(a->data, b->data, sizeof(float) * (size_t)a->size);
        ok = true;
    } else {
        ok = vm_raise(vm.valueError, "copy_ needs a tensor of the same size");
    }
    vm_popRoot();
    if (ok) *result = args[0];
    return ok;
}

NATIVE(t_fill_) {
    UNUSED;
    Tensor* a;
    if (!argTensor(args[0], "fill_", &a)) return false;
    if (!isNumber(args[1])) return vm_raise(vm.typeError, "fill_ needs a number");
    float v = (float)numberOf(args[1]);
    for (int64_t i = 0; i < a->size; i++) a->data[i] = v;
    RETURN(args[0]);
}

NATIVE(t_zero_) {
    UNUSED;
    Tensor* a;
    if (!argTensor(args[0], "zero_", &a)) return false;
    if (a->size) memset(a->data, 0, sizeof(float) * (size_t)a->size);
    RETURN(args[0]);
}

typedef void (*UnKernel)(const float* a, float* o, int64_t n);

#define DEFINE_UNOP(NAME, EXPR)                                \
    static void NAME(const float* a, float* o, int64_t n) {     \
        for (int64_t i = 0; i < n; i++) { float x = a[i]; o[i] = (EXPR); } \
    }

DEFINE_UNOP(k_neg, -x)
DEFINE_UNOP(k_abs, fabsf(x))
DEFINE_UNOP(k_exp, expf(x))
DEFINE_UNOP(k_log, logf(x))
DEFINE_UNOP(k_sqrt, sqrtf(x))
DEFINE_UNOP(k_sin, sinf(x))
DEFINE_UNOP(k_cos, cosf(x))
DEFINE_UNOP(k_tan, tanf(x))
DEFINE_UNOP(k_tanh, tanhf(x))
DEFINE_UNOP(k_sigmoid, x >= 0 ? 1.0f / (1.0f + expf(-x)) : expf(x) / (1.0f + expf(x)))
DEFINE_UNOP(k_relu, x > 0 ? x : 0.0f)
DEFINE_UNOP(k_sign, (float)((x > 0) - (x < 0)))
DEFINE_UNOP(k_floor, floorf(x))
DEFINE_UNOP(k_ceil, ceilf(x))
DEFINE_UNOP(k_round, nearbyintf(x))
DEFINE_UNOP(k_square, x * x)
DEFINE_UNOP(k_log1p, log1pf(x))
DEFINE_UNOP(k_gelu, 0.5f * x * (1.0f + tanhf(0.7978845608f * (x + 0.044715f * x * x * x))))

static bool unary(Value v, UnKernel k, Value* result) {
    Value tv;
    Tensor* t;
    if (!toTensor(v, &tv, &t)) return false;
    vm_pushRoot(tv);
    Value ov;
    Tensor* o;
    bool ok = newLike(t, &ov, &o);
    if (ok) {
        k(t->data, o->data, t->size);
        *result = ov;
    }
    vm_popRoot();
    return ok;
}

#define UNARY_METHOD(NAME, KERNEL) \
    NATIVE(NAME) {                 \
        UNUSED;                    \
        return unary(args[0], KERNEL, result); \
    }

UNARY_METHOD(t_neg, k_neg)
UNARY_METHOD(t_abs, k_abs)
UNARY_METHOD(t_exp, k_exp)
UNARY_METHOD(t_log, k_log)
UNARY_METHOD(t_sqrt, k_sqrt)
UNARY_METHOD(t_sin, k_sin)
UNARY_METHOD(t_cos, k_cos)
UNARY_METHOD(t_tan, k_tan)
UNARY_METHOD(t_tanh, k_tanh)
UNARY_METHOD(t_sigmoid, k_sigmoid)
UNARY_METHOD(t_relu, k_relu)
UNARY_METHOD(t_sign, k_sign)
UNARY_METHOD(t_floor, k_floor)
UNARY_METHOD(t_ceil, k_ceil)
UNARY_METHOD(t_round, k_round)
UNARY_METHOD(t_square, k_square)
UNARY_METHOD(t_log1p, k_log1p)
UNARY_METHOD(t_gelu, k_gelu)

/* clip(lo=nil, hi=nil) */
NATIVE(t_clip) {
    Tensor* t;
    if (!argTensor(args[0], "clip", &t)) return false;
    Value lov = argOr(argc, args, 1, "min", NIL_VAL), hiv = argOr(argc, args, 2, "max", NIL_VAL);
    float lo = IS_NIL(lov) ? -INFINITY : (float)numberOf(lov);
    float hi = IS_NIL(hiv) ? INFINITY : (float)numberOf(hiv);
    if ((!IS_NIL(lov) && !isNumber(lov)) || (!IS_NIL(hiv) && !isNumber(hiv)))
        return vm_raise(vm.typeError, "clip bounds are numbers");
    Value ov;
    Tensor* o;
    if (!newLike(t, &ov, &o)) return false;
    for (int64_t i = 0; i < t->size; i++) {
        float x = t->data[i];
        o->data[i] = x < lo ? lo : x > hi ? hi : x;
    }
    RETURN(ov);
}

/* leaky_relu(slope=0.01) */
NATIVE(t_leaky_relu) {
    Tensor* t;
    if (!argTensor(args[0], "leaky_relu", &t)) return false;
    Value sv = argOr(argc, args, 1, "slope", FLOAT_VAL(0.01));
    if (!isNumber(sv)) return vm_raise(vm.typeError, "slope must be a number");
    float s = (float)numberOf(sv);
    Value ov;
    Tensor* o;
    if (!newLike(t, &ov, &o)) return false;
    for (int64_t i = 0; i < t->size; i++) o->data[i] = t->data[i] > 0 ? t->data[i] : s * t->data[i];
    RETURN(ov);
}

/* where(cond, a, b): a where cond is non-zero, else b (all broadcast together) */
NATIVE(n_where) {
    UNUSED;
    Value cv, av, bv;
    Tensor *c, *a, *b;
    if (!toTensor(args[0], &cv, &c)) return false;
    vm_pushRoot(cv);
    if (!toTensor(args[1], &av, &a)) { vm_popRoot(); return false; }
    vm_pushRoot(av);
    if (!toTensor(args[2], &bv, &b)) { vm_popRoot(); vm_popRoot(); return false; }
    vm_pushRoot(bv);
    int nd1, nd;
    int64_t s1[TMAXDIM], shape[TMAXDIM];
    Tensor tmp;
    memset(&tmp, 0, sizeof tmp);
    bool ok = broadcastShape(c, a, &nd1, s1);
    if (ok) {
        tmp.ndim = nd1;
        memcpy(tmp.shape, s1, sizeof s1);
        ok = broadcastShape(&tmp, b, &nd, shape);
    }
    Value ov;
    Tensor* o = NULL;
    if (ok) ok = newTensor(nd, shape, &ov, &o);
    if (ok) {
        int64_t sc[TMAXDIM], sa[TMAXDIM], sb[TMAXDIM], idx[TMAXDIM];
        stridesIn(c, nd, shape, sc);
        stridesIn(a, nd, shape, sa);
        stridesIn(b, nd, shape, sb);
        for (int d = 0; d < nd; d++) idx[d] = 0;
        int64_t oc = 0, oa = 0, ob = 0;
        for (int64_t i = 0; i < o->size; i++) {
            o->data[i] = c->data[oc] != 0.0f ? a->data[oa] : b->data[ob];
            for (int d = nd - 1; d >= 0; d--) {
                idx[d]++;
                oc += sc[d];
                oa += sa[d];
                ob += sb[d];
                if (idx[d] < shape[d]) break;
                oc -= sc[d] * shape[d];
                oa -= sa[d] * shape[d];
                ob -= sb[d] * shape[d];
                idx[d] = 0;
            }
        }
        *result = ov;
    }
    vm_popRoot();
    vm_popRoot();
    vm_popRoot();
    return ok;
}

/* ------------------------------------------------------------------ */
/* creation                                                            */
/* ------------------------------------------------------------------ */

NATIVE(n_tensor) {
    UNUSED;
    Value tv;
    Tensor* t;
    if (asTensor(args[0])) {
        Tensor* src = asTensor(args[0]);
        Value ov;
        Tensor* o;
        if (!newLike(src, &ov, &o)) return false;
        if (src->size) memcpy(o->data, src->data, sizeof(float) * (size_t)src->size);
        RETURN(ov);
    }
    if (!toTensor(args[0], &tv, &t)) return false;
    RETURN(tv);
}

static bool filled(int argc, Value* args, int first, float value, Value* result) {
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, first, &nd, shape)) return false;
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    for (int64_t i = 0; i < o->size; i++) o->data[i] = value;
    RETURN(ov);
}

NATIVE(n_zeros) { return filled(argc, args, 0, 0.0f, result); }
NATIVE(n_ones) { return filled(argc, args, 0, 1.0f, result); }

NATIVE(n_full) {
    if (argc < 2 || !isNumber(args[argc - 1])) return vm_raise(vm.typeError, "full(shape, value)");
    return filled(argc - 1, args, 0, (float)numberOf(args[argc - 1]), result);
}

static bool likeFilled(Value v, float value, Value* result) {
    Tensor* t;
    if (!argTensor(v, "zeros_like", &t)) return false;
    Value ov;
    Tensor* o;
    if (!newLike(t, &ov, &o)) return false;
    for (int64_t i = 0; i < o->size; i++) o->data[i] = value;
    RETURN(ov);
}

NATIVE(n_zeros_like) { UNUSED; return likeFilled(args[0], 0.0f, result); }
NATIVE(n_ones_like) { UNUSED; return likeFilled(args[0], 1.0f, result); }

NATIVE(n_arange) {
    double start = 0, stop, step = 1;
    for (int i = 0; i < argc; i++)
        if (!isNumber(args[i])) return vm_raise(vm.typeError, "arange takes numbers");
    if (argc == 1) {
        stop = numberOf(args[0]);
    } else {
        start = numberOf(args[0]);
        stop = numberOf(args[1]);
        if (argc > 2) step = numberOf(args[2]);
    }
    if (step == 0) return vm_raise(vm.valueError, "arange step must not be zero");
    double n = ceil((stop - start) / step);
    int64_t count = n > 0 ? (int64_t)n : 0;
    Value ov;
    Tensor* o;
    if (!newTensor(1, &count, &ov, &o)) return false;
    for (int64_t i = 0; i < count; i++) o->data[i] = (float)(start + (double)i * step);
    RETURN(ov);
}

NATIVE(n_linspace) {
    UNUSED;
    double a, b;
    int64_t n;
    if (!argNumber(args[0], "linspace", 1, &a) || !argNumber(args[1], "linspace", 2, &b) ||
        !argInt(args[2], "linspace", 3, &n))
        return false;
    if (n < 0) return vm_raise(vm.valueError, "linspace needs a count >= 0");
    Value ov;
    Tensor* o;
    if (!newTensor(1, &n, &ov, &o)) return false;
    for (int64_t i = 0; i < n; i++) o->data[i] = (float)(n == 1 ? a : a + (b - a) * (double)i / (double)(n - 1));
    RETURN(ov);
}

NATIVE(n_eye) {
    UNUSED;
    int64_t n;
    if (!argInt(args[0], "eye", 1, &n)) return false;
    int64_t shape[2] = {n, n};
    Value ov;
    Tensor* o;
    if (!newTensor(2, shape, &ov, &o)) return false;
    for (int64_t i = 0; i < n * n; i++) o->data[i] = (i % (n + 1) == 0) ? 1.0f : 0.0f;
    RETURN(ov);
}

/* ------------------------------------------------------------------ */
/* random numbers (xoshiro128**)                                       */
/* ------------------------------------------------------------------ */

static uint32_t rng[4] = {0x9E3779B9u, 0x243F6A88u, 0xB7E15162u, 0x6A09E667u};

static inline uint32_t rotl(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }

static uint32_t nextRandom(void) {
    uint32_t result = rotl(rng[1] * 5, 7) * 9;
    uint32_t t = rng[1] << 9;
    rng[2] ^= rng[0];
    rng[3] ^= rng[1];
    rng[1] ^= rng[2];
    rng[0] ^= rng[3];
    rng[2] ^= t;
    rng[3] = rotl(rng[3], 11);
    return result;
}

static void seedRandom(uint64_t s) {
    for (int i = 0; i < 4; i++) {   /* splitmix64 */
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        rng[i] = (uint32_t)(z ^ (z >> 31));
    }
    if (!(rng[0] | rng[1] | rng[2] | rng[3])) rng[0] = 1;
}

static inline double uniform01(void) { return (double)(nextRandom() >> 8) / 16777216.0; }

static double gaussian(void) {
    double u = uniform01(), v = uniform01();
    if (u < 1e-12) u = 1e-12;
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

NATIVE(n_seed) {
    UNUSED;
    int64_t s;
    if (!argInt(args[0], "seed", 1, &s)) return false;
    seedRandom((uint64_t)s);
    RETURN(NIL_VAL);
}

NATIVE(n_rand) {
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 0, &nd, shape)) return false;
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    for (int64_t i = 0; i < o->size; i++) o->data[i] = (float)uniform01();
    RETURN(ov);
}

NATIVE(n_randn) {
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 0, &nd, shape)) return false;
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    for (int64_t i = 0; i < o->size; i++) o->data[i] = (float)gaussian();
    RETURN(ov);
}

/* randint(low, high, *shape): integers low <= x < high (as floats) */
NATIVE(n_randint) {
    int64_t lo, hi;
    if (!argInt(args[0], "randint", 1, &lo) || !argInt(args[1], "randint", 2, &hi)) return false;
    if (hi <= lo) return vm_raise(vm.valueError, "randint needs low < high");
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 2, &nd, shape)) return false;
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    uint64_t span = (uint64_t)(hi - lo);
    for (int64_t i = 0; i < o->size; i++) {
        uint64_t r = ((uint64_t)nextRandom() << 32) | nextRandom();
        o->data[i] = (float)(lo + (int64_t)(r % span));
    }
    RETURN(ov);
}

/* permutation(n): the ints 0..n-1 shuffled, as a list (for mini-batches) */
NATIVE(n_permutation) {
    UNUSED;
    int64_t n;
    if (!argInt(args[0], "permutation", 1, &n)) return false;
    if (n < 0) return vm_raise(vm.valueError, "permutation needs n >= 0");
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int64_t i = 0; i < n; i++) writeValueArray(&l->items, INT_VAL(i));
    for (int64_t i = n - 1; i > 0; i--) {
        int64_t j = (int64_t)((((uint64_t)nextRandom() << 32) | nextRandom()) % (uint64_t)(i + 1));
        Value tmp = l->items.values[i];
        l->items.values[i] = l->items.values[j];
        l->items.values[j] = tmp;
    }
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

/* ------------------------------------------------------------------ */
/* reductions                                                          */
/* ------------------------------------------------------------------ */

enum { R_SUM, R_MEAN, R_MAX, R_MIN, R_PROD, R_ARGMAX, R_ARGMIN };

static void reduceKernel(const float* in, float* out, int64_t outer, int64_t n, int64_t inner, int op) {
    double* acc = (double*)malloc(sizeof(double) * (size_t)(inner > 0 ? inner : 1));
    for (int64_t o = 0; o < outer; o++) {
        const float* base = in + o * n * inner;
        float* dst = out + o * inner;
        if (op == R_SUM || op == R_MEAN || op == R_PROD) {
            double init = op == R_PROD ? 1.0 : 0.0;
            for (int64_t i = 0; i < inner; i++) acc[i] = init;
            for (int64_t k = 0; k < n; k++) {
                const float* row = base + k * inner;
                if (op == R_PROD) for (int64_t i = 0; i < inner; i++) acc[i] *= row[i];
                else for (int64_t i = 0; i < inner; i++) acc[i] += row[i];
            }
            for (int64_t i = 0; i < inner; i++) dst[i] = (float)(op == R_MEAN ? acc[i] / (double)n : acc[i]);
        } else {
            bool isMax = op == R_MAX || op == R_ARGMAX;
            bool isArg = op == R_ARGMAX || op == R_ARGMIN;
            for (int64_t i = 0; i < inner; i++) {
                float best = base[i];
                int64_t at = 0;
                for (int64_t k = 1; k < n; k++) {
                    float x = base[k * inner + i];
                    if (isMax ? (x > best || (isnan(x) && !isnan(best))) : (x < best || (isnan(x) && !isnan(best)))) {
                        best = x;
                        at = k;
                    }
                }
                dst[i] = isArg ? (float)at : best;
            }
        }
    }
    free(acc);
}

/* reduce one axis (keepdims) into a new tensor */
static bool reduceAxis(const Tensor* t, int axis, int op, Value* outv, Tensor** out) {
    int64_t shape[TMAXDIM];
    int64_t outer = 1, inner = 1, n = t->shape[axis];
    for (int i = 0; i < t->ndim; i++) {
        shape[i] = i == axis ? 1 : t->shape[i];
        if (i < axis) outer *= t->shape[i];
        if (i > axis) inner *= t->shape[i];
    }
    if (n == 0 && op != R_SUM && op != R_PROD)
        return vm_raise(vm.valueError, "a zero-size axis has no %s", op == R_MEAN ? "mean" : "maximum or minimum");
    if (!newTensor(t->ndim, shape, outv, out)) return false;
    reduceKernel(t->data, (*out)->data, outer, n, inner, op);
    return true;
}

/* t.sum(axis=nil, keepdims=false) and friends; axis may be an int or a tuple of ints */
static bool reduce(int argc, Value* args, int op, Value* result) {
    Tensor* t;
    if (!argTensor(args[0], "a reduction", &t)) return false;
    Value axisV = argOr(argc, args, 1, "axis", NIL_VAL);
    Value keepV = argOr(argc, args, 2, "keepdims", BOOL_VAL(false));
    bool keep = !IS_NIL(keepV) && !(IS_BOOL(keepV) && !AS_BOOL(keepV));
    if (IS_NIL(axisV)) {
        if (t->size == 0 && op != R_SUM && op != R_PROD)
            return vm_raise(vm.valueError, "an empty tensor has no maximum, minimum or mean");
        if (op == R_ARGMAX || op == R_ARGMIN) {
            float r;
            reduceKernel(t->data, &r, 1, t->size, 1, op);
            RETURN(INT_VAL((int64_t)r));
        }
        int64_t shape[TMAXDIM];
        for (int i = 0; i < t->ndim; i++) shape[i] = 1;
        Value ov;
        Tensor* o;
        if (!newTensor(keep ? t->ndim : 0, shape, &ov, &o)) return false;
        reduceKernel(t->data, o->data, 1, t->size, 1, op);
        RETURN(ov);
    }
    bool axes[TMAXDIM] = {false};
    ValueArray* list = seqItems(axisV);
    if (list) {
        for (int i = 0; i < list->count; i++) {
            int a;
            if (!normAxis(list->values[i], t->ndim, &a)) return false;
            axes[a] = true;
        }
    } else {
        int a;
        if (!normAxis(axisV, t->ndim, &a)) return false;
        axes[a] = true;
    }
    if (t->ndim == 0) return vm_raise(vm.indexError, "a 0-d tensor has no axis");
    int count = 0;
    for (int i = 0; i < t->ndim; i++) count += axes[i];
    if ((op == R_ARGMAX || op == R_ARGMIN) && count > 1) return vm_raise(vm.valueError, "argmax takes one axis");
    Value cur = args[0];
    Tensor* ct = t;
    int64_t total = 1;
    int pushed = 0;
    for (int a = t->ndim - 1; a >= 0; a--) {
        if (!axes[a]) continue;
        total *= t->shape[a];
        Value nv;
        Tensor* nt;
        int rop = op == R_MEAN ? R_SUM : op;
        if (!reduceAxis(ct, a, rop, &nv, &nt)) {
            while (pushed--) vm_popRoot();
            return false;
        }
        vm_pushRoot(nv);
        pushed++;
        cur = nv;
        ct = nt;
    }
    if (op == R_MEAN && total > 0) {
        float inv = (float)(1.0 / (double)total);
        for (int64_t i = 0; i < ct->size; i++) ct->data[i] *= inv;
    } else if (op == R_MEAN) {
        for (int64_t i = 0; i < ct->size; i++) ct->data[i] = NAN;
    }
    if (!keep) {
        int nd = 0;
        for (int i = 0; i < t->ndim; i++)
            if (!axes[i]) ct->shape[nd++] = t->shape[i];
        ct->ndim = nd;
    }
    while (pushed--) vm_popRoot();
    RETURN(cur);
}

NATIVE(t_sum) { return reduce(argc, args, R_SUM, result); }
NATIVE(t_mean) { return reduce(argc, args, R_MEAN, result); }
NATIVE(t_max) { return reduce(argc, args, R_MAX, result); }
NATIVE(t_min) { return reduce(argc, args, R_MIN, result); }
NATIVE(t_prod) { return reduce(argc, args, R_PROD, result); }
NATIVE(t_argmax) { return reduce(argc, args, R_ARGMAX, result); }
NATIVE(t_argmin) { return reduce(argc, args, R_ARGMIN, result); }

/* sum_to(t, shape): sums a broadcast result back to shape (the gradient of broadcasting) */
NATIVE(n_sum_to) {
    Tensor* t;
    if (!argTensor(args[0], "sum_to", &t)) return false;
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 1, &nd, shape)) return false;
    if (nd > t->ndim) return vm_raise(vm.valueError, "sum_to cannot add dimensions");
    int lead = t->ndim - nd;
    for (int i = 0; i < nd; i++)
        if (shape[i] != t->shape[lead + i] && shape[i] != 1)
            return vm_raise(vm.valueError, "sum_to: the shapes do not match");
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    if (o->size) memset(o->data, 0, sizeof(float) * (size_t)o->size);
    if (o->size == t->size) {
        memcpy(o->data, t->data, sizeof(float) * (size_t)t->size);
        RETURN(ov);
    }
    /* strides of o in t's index space */
    int64_t so[TMAXDIM], idx[TMAXDIM];
    int64_t st = 1;
    for (int d = t->ndim - 1; d >= 0; d--) {
        int od = d - lead;
        if (od < 0) {
            so[d] = 0;
            continue;
        }
        so[d] = shape[od] == 1 && t->shape[d] != 1 ? 0 : st;
        st *= shape[od];
    }
    for (int d = 0; d < t->ndim; d++) idx[d] = 0;
    int64_t off = 0;
    for (int64_t i = 0; i < t->size; i++) {
        o->data[off] += t->data[i];
        for (int d = t->ndim - 1; d >= 0; d--) {
            idx[d]++;
            off += so[d];
            if (idx[d] < t->shape[d]) break;
            off -= so[d] * t->shape[d];
            idx[d] = 0;
        }
    }
    RETURN(ov);
}

/* softmax / log_softmax along an axis (default the last), numerically stable */
static bool softmaxImpl(int argc, Value* args, bool logOut, Value* result) {
    Tensor* t;
    if (!argTensor(args[0], "softmax", &t)) return false;
    if (t->ndim == 0) return vm_raise(vm.valueError, "softmax needs at least one dimension");
    int axis;
    if (!normAxis(argOr(argc, args, 1, "axis", INT_VAL(-1)), t->ndim, &axis)) return false;
    int64_t outer = 1, inner = 1, n = t->shape[axis];
    for (int i = 0; i < t->ndim; i++) {
        if (i < axis) outer *= t->shape[i];
        if (i > axis) inner *= t->shape[i];
    }
    Value ov;
    Tensor* o;
    if (!newLike(t, &ov, &o)) return false;
    for (int64_t a = 0; a < outer; a++) {
        for (int64_t i = 0; i < inner; i++) {
            const float* in = t->data + a * n * inner + i;
            float* out = o->data + a * n * inner + i;
            float m = -INFINITY;
            for (int64_t k = 0; k < n; k++) m = in[k * inner] > m ? in[k * inner] : m;
            double s = 0;
            for (int64_t k = 0; k < n; k++) s += exp((double)(in[k * inner] - m));
            if (logOut) {
                float ls = (float)log(s);
                for (int64_t k = 0; k < n; k++) out[k * inner] = in[k * inner] - m - ls;
            } else {
                for (int64_t k = 0; k < n; k++) out[k * inner] = (float)(exp((double)(in[k * inner] - m)) / s);
            }
        }
    }
    RETURN(ov);
}

NATIVE(n_softmax) { return softmaxImpl(argc, args, false, result); }
NATIVE(n_log_softmax) { return softmaxImpl(argc, args, true, result); }

/* ------------------------------------------------------------------ */
/* matrix products                                                     */
/* ------------------------------------------------------------------ */

/* c (n x m) = a (n x k) @ b (k x m), row-major, blocked for the cache */
static void gemm(const float* a, const float* b, float* c, int64_t n, int64_t k, int64_t m) {
    if (n > 0 && m > 0) memset(c, 0, sizeof(float) * (size_t)(n * m));
    const int64_t JB = 512, PB = 128;
    for (int64_t jj = 0; jj < m; jj += JB) {
        int64_t je = jj + JB < m ? jj + JB : m;
        for (int64_t pp = 0; pp < k; pp += PB) {
            int64_t pe = pp + PB < k ? pp + PB : k;
            for (int64_t i = 0; i < n; i++) {
                float* ci = c + i * m;
                const float* ai = a + i * k;
                for (int64_t p = pp; p < pe; p++) {
                    float av = ai[p];
                    if (av == 0.0f) continue;
                    const float* bp = b + p * m;
                    for (int64_t j = jj; j < je; j++) ci[j] += av * bp[j];
                }
            }
        }
    }
}

static bool matmulValues(Value av, Value bv, Value* result) {
    Value at, bt;
    Tensor *a, *b;
    if (!toTensor(av, &at, &a)) return false;
    vm_pushRoot(at);
    if (!toTensor(bv, &bt, &b)) {
        vm_popRoot();
        return false;
    }
    vm_pushRoot(bt);
    bool ok = true;
    if (a->ndim == 0 || b->ndim == 0) ok = vm_raise(vm.valueError, "matmul needs tensors with at least one dimension");
    /* 1-D operands become (1, k) and (k, 1), and those dimensions leave the result */
    int64_t ashape[TMAXDIM], bshape[TMAXDIM];
    int and_ = a->ndim, bnd = b->ndim;
    if (ok) {
        memcpy(ashape, a->shape, sizeof(int64_t) * (size_t)and_);
        memcpy(bshape, b->shape, sizeof(int64_t) * (size_t)bnd);
        if (and_ == 1) { ashape[1] = ashape[0]; ashape[0] = 1; and_ = 2; }
        if (bnd == 1) { bshape[1] = 1; bnd = 2; }
    }
    int64_t n = 0, k = 0, m = 0;
    if (ok) {
        n = ashape[and_ - 2];
        k = ashape[and_ - 1];
        m = bshape[bnd - 1];
        if (bshape[bnd - 2] != k) {
            char sa[96], sb[96];
            shapeText(a, sa, sizeof sa);
            shapeText(b, sb, sizeof sb);
            ok = vm_raise(vm.valueError, "matmul: shapes %s and %s do not line up", sa, sb);
        }
    }
    /* batch dimensions broadcast */
    Tensor ba, bb;
    int64_t bshapeOut[TMAXDIM];
    int bndOut = 0;
    if (ok) {
        ba.ndim = and_ - 2;
        memcpy(ba.shape, ashape, sizeof(int64_t) * (size_t)ba.ndim);
        bb.ndim = bnd - 2;
        memcpy(bb.shape, bshape, sizeof(int64_t) * (size_t)bb.ndim);
        ok = broadcastShape(&ba, &bb, &bndOut, bshapeOut);
    }
    Value ov;
    Tensor* o = NULL;
    if (ok) {
        int64_t oshape[TMAXDIM];
        int ond = 0;
        for (int i = 0; i < bndOut; i++) oshape[ond++] = bshapeOut[i];
        if (a->ndim > 1) oshape[ond++] = n;
        if (b->ndim > 1) oshape[ond++] = m;
        if (ond > TMAXDIM) ok = vm_raise(vm.valueError, "too many dimensions");
        else ok = newTensor(ond, oshape, &ov, &o);
    }
    if (ok) {
        int64_t batches = 1;
        for (int i = 0; i < bndOut; i++) batches *= bshapeOut[i];
        int64_t sa[TMAXDIM], sb[TMAXDIM], idx[TMAXDIM];
        stridesIn(&ba, bndOut, bshapeOut, sa);
        stridesIn(&bb, bndOut, bshapeOut, sb);
        for (int d = 0; d < bndOut; d++) idx[d] = 0;
        int64_t offa = 0, offb = 0;
        for (int64_t bi = 0; bi < batches; bi++) {
            gemm(a->data + offa * n * k, b->data + offb * k * m, o->data + bi * n * m, n, k, m);
            for (int d = bndOut - 1; d >= 0; d--) {
                idx[d]++;
                offa += sa[d];
                offb += sb[d];
                if (idx[d] < bshapeOut[d]) break;
                offa -= sa[d] * bshapeOut[d];
                offb -= sb[d] * bshapeOut[d];
                idx[d] = 0;
            }
        }
        *result = ov;
    }
    vm_popRoot();
    vm_popRoot();
    return ok;
}

NATIVE(t_matmul) {
    UNUSED;
    return matmulValues(args[0], args[1], result);
}

NATIVE(t_rmatmul) {
    UNUSED;
    return matmulValues(args[1], args[0], result);
}

/* ------------------------------------------------------------------ */
/* shapes                                                              */
/* ------------------------------------------------------------------ */

static bool copyWithShape(Value v, int nd, const int64_t* shape, Value* result) {
    Tensor* t = asTensor(v);
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    if (o->size != t->size) return vm_raise(vm.valueError, "cannot reshape a tensor of %lld elements", (long long)t->size);
    if (t->size) memcpy(o->data, t->data, sizeof(float) * (size_t)t->size);
    RETURN(ov);
}

NATIVE(t_reshape) {
    Tensor* t;
    if (!argTensor(args[0], "reshape", &t)) return false;
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 1, &nd, shape)) return false;
    int unknown = -1;
    int64_t known = 1;
    for (int i = 0; i < nd; i++) {
        if (shape[i] == -1) {
            if (unknown >= 0) return vm_raise(vm.valueError, "only one dimension can be -1");
            unknown = i;
        } else {
            known *= shape[i];
        }
    }
    if (unknown >= 0) {
        if (known == 0 || t->size % known != 0)
            return vm_raise(vm.valueError, "cannot reshape a tensor of %lld elements", (long long)t->size);
        shape[unknown] = t->size / known;
    }
    return copyWithShape(args[0], nd, shape, result);
}

NATIVE(t_flatten) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "flatten", &t)) return false;
    int64_t n = t->size;
    return copyWithShape(args[0], 1, &n, result);
}

static bool permuted(Value v, const int* perm, Value* result) {
    Tensor* t = asTensor(v);
    int nd = t->ndim;
    int64_t shape[TMAXDIM], istr[TMAXDIM], ps[TMAXDIM], idx[TMAXDIM];
    for (int i = 0; i < nd; i++) shape[i] = t->shape[perm[i]];
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) return false;
    if (o->size == 0) RETURN(ov);
    if (nd == 0) {
        o->data[0] = t->data[0];
        RETURN(ov);
    }
    int64_t st = 1;
    for (int d = nd - 1; d >= 0; d--) {
        istr[d] = st;
        st *= t->shape[d];
    }
    for (int i = 0; i < nd; i++) {
        ps[i] = istr[perm[i]];
        idx[i] = 0;
    }
    int64_t inner = shape[nd - 1], sInner = ps[nd - 1], rows = o->size / inner, off = 0;
    for (int64_t r = 0; r < rows; r++) {
        float* dst = o->data + r * inner;
        const float* src = t->data + off;
        for (int64_t j = 0; j < inner; j++) dst[j] = src[j * sInner];
        for (int d = nd - 2; d >= 0; d--) {
            idx[d]++;
            off += ps[d];
            if (idx[d] < shape[d]) break;
            off -= ps[d] * shape[d];
            idx[d] = 0;
        }
    }
    RETURN(ov);
}

/* transpose() reverses the axes; transpose(1, 0, 2) permutes them */
NATIVE(t_transpose) {
    Tensor* t;
    if (!argTensor(args[0], "transpose", &t)) return false;
    int perm[TMAXDIM];
    if (argc == 1) {
        for (int i = 0; i < t->ndim; i++) perm[i] = t->ndim - 1 - i;
    } else {
        int nd;
        int64_t p[TMAXDIM];
        if (!parseShape(argc, args, 1, &nd, p)) return false;
        if (nd != t->ndim) return vm_raise(vm.valueError, "transpose needs %d axes", t->ndim);
        bool seen[TMAXDIM] = {false};
        for (int i = 0; i < nd; i++) {
            int64_t a = p[i] < 0 ? p[i] + nd : p[i];
            if (a < 0 || a >= nd || seen[a]) return vm_raise(vm.valueError, "transpose: the axes are not a permutation");
            seen[a] = true;
            perm[i] = (int)a;
        }
    }
    return permuted(args[0], perm, result);
}

NATIVE(t_swapaxes) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "swapaxes", &t)) return false;
    int a, b;
    if (!normAxis(args[1], t->ndim, &a) || !normAxis(args[2], t->ndim, &b)) return false;
    int perm[TMAXDIM];
    for (int i = 0; i < t->ndim; i++) perm[i] = i;
    perm[a] = b;
    perm[b] = a;
    return permuted(args[0], perm, result);
}

NATIVE(t_squeeze) {
    Tensor* t;
    if (!argTensor(args[0], "squeeze", &t)) return false;
    Value axisV = argOr(argc, args, 1, "axis", NIL_VAL);
    int64_t shape[TMAXDIM];
    int nd = 0;
    int only = -1;
    if (!IS_NIL(axisV)) {
        if (!normAxis(axisV, t->ndim, &only)) return false;
        if (t->shape[only] != 1) return vm_raise(vm.valueError, "cannot squeeze an axis of size %lld", (long long)t->shape[only]);
    }
    for (int i = 0; i < t->ndim; i++)
        if (!(t->shape[i] == 1 && (only < 0 || only == i))) shape[nd++] = t->shape[i];
    return copyWithShape(args[0], nd, shape, result);
}

NATIVE(t_unsqueeze) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "unsqueeze", &t)) return false;
    if (!IS_INT(args[1])) return vm_raise(vm.typeError, "an axis is an int");
    int64_t a = AS_INT(args[1]);
    if (a < 0) a += t->ndim + 1;
    if (a < 0 || a > t->ndim || t->ndim == TMAXDIM) return vm_raise(vm.indexError, "axis out of range");
    int64_t shape[TMAXDIM];
    int nd = 0;
    for (int i = 0; i <= t->ndim; i++) {
        if (i == a) shape[nd++] = 1;
        if (i < t->ndim) shape[nd++] = t->shape[i];
    }
    return copyWithShape(args[0], nd, shape, result);
}

/* broadcast_to(shape) / expand(*shape): a copy repeated along the broadcast dimensions */
NATIVE(t_broadcast_to) {
    Tensor* t;
    if (!argTensor(args[0], "broadcast_to", &t)) return false;
    int nd;
    int64_t shape[TMAXDIM];
    if (!parseShape(argc, args, 1, &nd, shape)) return false;
    Tensor target;
    memset(&target, 0, sizeof target);
    target.ndim = nd;
    memcpy(target.shape, shape, sizeof shape);
    int bnd;
    int64_t bshape[TMAXDIM];
    if (!broadcastShape(t, &target, &bnd, bshape)) return false;
    if (bnd != nd || memcmp(bshape, shape, sizeof(int64_t) * (size_t)nd) != 0)
        return vm_raise(vm.valueError, "cannot broadcast to that shape");
    Value zero;
    Tensor* z;
    if (!newTensor(0, shape, &zero, &z)) return false;
    z->data[0] = 0.0f;
    vm_pushRoot(zero);
    Value ov;
    Tensor* o;
    bool ok = newTensor(nd, shape, &ov, &o);
    if (ok) {
        applyBinary(t, z, o, k_add);
        *result = ov;
    }
    vm_popRoot();
    return ok;
}

/* concatenate(tensors, axis=0) and stack(tensors, axis=0) */
static bool joinTensors(int argc, Value* args, bool stack, Value* result) {
    ValueArray* items = seqItems(args[0]);
    if (!items || items->count == 0) return vm_raise(vm.valueError, "needs a non-empty list of tensors");
    int n = items->count;
    Value* vals = (Value*)malloc(sizeof(Value) * (size_t)n);
    Tensor** ts = (Tensor**)malloc(sizeof(Tensor*) * (size_t)n);
    int pushed = 0;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        ok = toTensor(items->values[i], &vals[i], &ts[i]);
        if (ok) {
            vm_pushRoot(vals[i]);
            pushed++;
        }
    }
    int axis = 0;
    Tensor* f = ok ? ts[0] : NULL;
    if (ok) ok = normAxis(argOr(argc, args, 1, "axis", INT_VAL(0)), f->ndim + (stack ? 1 : 0), &axis);
    if (ok && !stack && f->ndim == 0) ok = vm_raise(vm.valueError, "cannot concatenate 0-d tensors");
    for (int i = 1; i < n && ok; i++) {
        if (ts[i]->ndim != f->ndim) {
            ok = vm_raise(vm.valueError, "the tensors need the same number of dimensions");
            break;
        }
        for (int d = 0; d < f->ndim; d++)
            if (ts[i]->shape[d] != f->shape[d] && (stack || d != axis)) {
                ok = vm_raise(vm.valueError, "the tensors need matching shapes");
                break;
            }
    }
    Value ov;
    Tensor* o = NULL;
    if (ok) {
        int64_t shape[TMAXDIM];
        int nd = 0;
        if (stack) {
            if (f->ndim + 1 > TMAXDIM) ok = vm_raise(vm.valueError, "too many dimensions");
            for (int d = 0; d <= f->ndim && ok; d++) {
                if (d == axis) shape[nd++] = n;
                if (d < f->ndim) shape[nd++] = f->shape[d];
            }
        } else {
            for (int d = 0; d < f->ndim; d++) shape[nd++] = f->shape[d];
            shape[axis] = 0;
            for (int i = 0; i < n; i++) shape[axis] += ts[i]->shape[axis];
        }
        if (ok) ok = newTensor(nd, shape, &ov, &o);
        if (ok) {
            int64_t outer = 1;
            for (int d = 0; d < axis; d++) outer *= shape[d];
            float* dst = o->data;
            for (int64_t a = 0; a < outer; a++) {
                for (int i = 0; i < n; i++) {
                    int64_t block = ts[i]->size / (outer ? outer : 1);
                    if (block) memcpy(dst, ts[i]->data + a * block, sizeof(float) * (size_t)block);
                    dst += block;
                }
            }
            *result = ov;
        }
    }
    while (pushed--) vm_popRoot();
    free(vals);
    free(ts);
    return ok;
}

NATIVE(n_concatenate) { return joinTensors(argc, args, false, result); }
NATIVE(n_stack) { return joinTensors(argc, args, true, result); }

/* ------------------------------------------------------------------ */
/* indexing                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int kind;          /* 0 an int (the axis goes away), 1 a range, 2 a list of indices */
    int64_t start, step, count;
    int64_t* list;
} AxisSel;

static void freeSels(AxisSel* sels, int n) {
    for (int i = 0; i < n; i++) free(sels[i].list);
}

static bool indexInt(Value v, int64_t len, int64_t* out) {
    int64_t i;
    if (IS_INT(v)) i = AS_INT(v);
    else if (IS_FLOAT(v) && AS_FLOAT(v) == floor(AS_FLOAT(v))) i = (int64_t)AS_FLOAT(v);
    else return vm_raise(vm.typeError, "tensor indices are ints or slices, not %s", valueTypeName(v));
    if (i < 0) i += len;
    if (i < 0 || i >= len) return vm_raise(vm.indexError, "index %lld is out of range for size %lld", (long long)(IS_INT(v) ? AS_INT(v) : i), (long long)len);
    *out = i;
    return true;
}

static bool parseIndex(const Tensor* t, Value index, AxisSel* sels) {
    Value parts[TMAXDIM];
    int n;
    if (IS_TUPLE(index)) {
        ValueArray* items = &AS_TUPLE(index)->items;
        n = items->count;
        if (n > t->ndim) return vm_raise(vm.indexError, "too many indices for a tensor with %d dimensions", t->ndim);
        for (int i = 0; i < n; i++) parts[i] = items->values[i];
    } else {
        if (t->ndim == 0) return vm_raise(vm.indexError, "a 0-d tensor cannot be indexed");
        parts[0] = index;
        n = 1;
    }
    for (int d = 0; d < t->ndim; d++) {
        AxisSel* s = &sels[d];
        s->list = NULL;
        int64_t len = t->shape[d];
        if (d >= n) {
            s->kind = 1;
            s->start = 0;
            s->step = 1;
            s->count = len;
            continue;
        }
        Value p = parts[d];
        if (vm_isSlice(p)) {
            Value a, b, c;
            vm_sliceParts(p, &a, &b, &c);
            int64_t start, stop, step;
            if (!vm_sliceIndices(a, b, c, len, &start, &stop, &step)) return false;
            s->kind = 1;
            s->start = start;
            s->step = step;
            int64_t count = step > 0 ? (stop - start + step - 1) / step : (start - stop - step - 1) / (-step);
            s->count = count > 0 ? count : 0;
        } else if (seqItems(p) || asTensor(p)) {
            Tensor* it = asTensor(p);
            ValueArray* items = seqItems(p);
            int64_t cnt = it ? it->size : items->count;
            s->kind = 2;
            s->count = cnt;
            s->list = (int64_t*)malloc(sizeof(int64_t) * (size_t)(cnt > 0 ? cnt : 1));
            for (int64_t k = 0; k < cnt; k++) {
                Value iv = it ? FLOAT_VAL(it->data[k]) : items->values[k];
                if (!indexInt(iv, len, &s->list[k])) return false;
            }
        } else {
            s->kind = 0;
            if (!indexInt(p, len, &s->start)) return false;
            s->count = 1;
        }
    }
    return true;
}

static inline int64_t selAt(const AxisSel* s, int64_t i) {
    return s->kind == 2 ? s->list[i] : s->start + i * s->step;
}

/* calls visit(offset in t, position in the selection) for every selected element, in order */
static void walkSelection(const Tensor* t, const AxisSel* sels, float* out, const float* in, int64_t inStride) {
    int nd = t->ndim;
    int64_t str[TMAXDIM], idx[TMAXDIM];
    int64_t st = 1;
    for (int d = nd - 1; d >= 0; d--) {
        str[d] = st;
        st *= t->shape[d];
        idx[d] = 0;
    }
    int64_t total = 1;
    for (int d = 0; d < nd; d++) total *= sels[d].count;
    if (total == 0) return;
    for (int64_t pos = 0; pos < total; pos++) {
        int64_t off = 0;
        for (int d = 0; d < nd; d++) off += selAt(&sels[d], idx[d]) * str[d];
        if (out) out[pos] = t->data[off];
        else t->data[off] = in[inStride ? pos : 0];
        for (int d = nd - 1; d >= 0; d--) {
            if (++idx[d] < sels[d].count) break;
            idx[d] = 0;
        }
    }
}

NATIVE(t_getitem) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "indexing", &t)) return false;
    AxisSel sels[TMAXDIM];
    for (int d = 0; d < TMAXDIM; d++) sels[d].list = NULL;
    if (!parseIndex(t, args[1], sels)) {
        freeSels(sels, t->ndim);
        return false;
    }
    int64_t shape[TMAXDIM];
    int nd = 0;
    for (int d = 0; d < t->ndim; d++)
        if (sels[d].kind != 0) shape[nd++] = sels[d].count;
    if (nd == 0) {
        int64_t off = 0, st = 1;
        for (int d = t->ndim - 1; d >= 0; d--) {
            off += sels[d].start * st;
            st *= t->shape[d];
        }
        freeSels(sels, t->ndim);
        RETURN(FLOAT_VAL((double)t->data[off]));
    }
    Value ov;
    Tensor* o;
    if (!newTensor(nd, shape, &ov, &o)) {
        freeSels(sels, t->ndim);
        return false;
    }
    walkSelection(t, sels, o->data, NULL, 0);
    freeSels(sels, t->ndim);
    RETURN(ov);
}

NATIVE(t_setitem) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "indexing", &t)) return false;
    AxisSel sels[TMAXDIM];
    for (int d = 0; d < TMAXDIM; d++) sels[d].list = NULL;
    if (!parseIndex(t, args[1], sels)) {
        freeSels(sels, t->ndim);
        return false;
    }
    Value vt;
    Tensor* v;
    if (!toTensor(args[2], &vt, &v)) {
        freeSels(sels, t->ndim);
        return false;
    }
    vm_pushRoot(vt);
    int64_t shape[TMAXDIM];
    int nd = 0;
    for (int d = 0; d < t->ndim; d++)
        if (sels[d].kind != 0) shape[nd++] = sels[d].count;
    bool ok = true;
    Value src = vt;
    Tensor* s = v;
    if (v->size != 1) {
        /* broadcast the value to the selection's shape */
        Tensor target;                 /* every field set: the size below is read */
        memset(&target, 0, sizeof target);
        target.ndim = nd;
        target.size = 1;
        for (int d = 0; d < nd; d++) {
            target.shape[d] = shape[d];
            target.size *= shape[d];
        }
        int bnd;
        int64_t bshape[TMAXDIM];
        ok = broadcastShape(v, &target, &bnd, bshape);
        if (ok && (bnd != nd || memcmp(bshape, shape, sizeof(int64_t) * (size_t)nd) != 0))
            ok = vm_raise(vm.valueError, "the value does not fit the selection");
        if (ok && v->size != target.size) {
            Value zero;
            Tensor* z;
            ok = newTensor(0, shape, &zero, &z);
            if (ok) {
                z->data[0] = 0.0f;
                vm_pushRoot(zero);
                Tensor* full;
                ok = newTensor(nd, shape, &src, &full);
                if (ok) {
                    applyBinary(v, z, full, k_add);
                    s = full;
                }
                vm_popRoot();
            }
        }
    }
    if (ok) {
        vm_pushRoot(src);
        walkSelection(t, sels, NULL, s->data, s->size == 1 ? 0 : 1);
        vm_popRoot();
    }
    vm_popRoot();
    freeSels(sels, t->ndim);
    if (ok) *result = NIL_VAL;
    return ok;
}

/* ------------------------------------------------------------------ */
/* conversions, printing                                               */
/* ------------------------------------------------------------------ */

static Value listOf(const Tensor* t, int depth, int64_t* pos) {
    if (depth == t->ndim) return FLOAT_VAL((double)t->data[(*pos)++]);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int64_t i = 0; i < t->shape[depth]; i++) {
        Value item = listOf(t, depth + 1, pos);
        vm_pushRoot(item);   /* growing the list can collect */
        writeValueArray(&l->items, item);
        vm_popRoot();
    }
    vm_popRoot();
    return OBJ_VAL(l);
}

NATIVE(t_tolist) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "tolist", &t)) return false;
    int64_t pos = 0;
    RETURN(listOf(t, 0, &pos));
}

static bool single(Value v, const char* what, float* out) {
    Tensor* t;
    if (!argTensor(v, what, &t)) return false;
    if (t->size != 1) return vm_raise(vm.valueError, "%s needs a tensor with one element, not %lld", what, (long long)t->size);
    *out = t->data[0];
    return true;
}

NATIVE(t_item) {
    UNUSED;
    float f;
    if (!single(args[0], "item()", &f)) return false;
    RETURN(FLOAT_VAL((double)f));
}

NATIVE(t_int) {
    UNUSED;
    float f;
    if (!single(args[0], "int()", &f)) return false;
    RETURN(INT_VAL((int64_t)f));
}

NATIVE(t_bool) {
    UNUSED;
    float f;
    if (!single(args[0], "the truth value of a tensor", &f)) return false;
    RETURN(BOOL_VAL(f != 0.0f));
}

NATIVE(t_len) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "len()", &t)) return false;
    if (t->ndim == 0) return vm_raise(vm.typeError, "len() of a 0-d tensor");
    RETURN(INT_VAL(t->shape[0]));
}

/* iterating goes over the first axis: rows (numbers for a 1-D tensor) */
NATIVE(t_iter) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "iteration", &t)) return false;
    if (t->ndim == 0) return vm_raise(vm.typeError, "cannot iterate over a 0-d tensor");
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    int64_t rowSize = t->shape[0] ? t->size / t->shape[0] : 0;
    for (int64_t i = 0; i < t->shape[0]; i++) {
        if (t->ndim == 1) {
            writeValueArray(&l->items, FLOAT_VAL((double)t->data[i]));
            continue;
        }
        Value rv;
        Tensor* r;
        if (!newTensor(t->ndim - 1, t->shape + 1, &rv, &r)) {
            vm_popRoot();
            return false;
        }
        if (rowSize) memcpy(r->data, t->data + i * rowSize, sizeof(float) * (size_t)rowSize);
        vm_pushRoot(rv);
        writeValueArray(&l->items, rv);
        vm_popRoot();
    }
    Value it;
    bool ok = vm_getIter(OBJ_VAL(l), &it);
    vm_popRoot();
    if (ok) *result = it;
    return ok;
}

NATIVE(t_copy) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "copy", &t)) return false;
    Value ov;
    Tensor* o;
    if (!newLike(t, &ov, &o)) return false;
    if (t->size) memcpy(o->data, t->data, sizeof(float) * (size_t)t->size);
    RETURN(ov);
}

typedef struct {
    bool integral;
    bool sci;
} Fmt;

static void fmtNumber(StrBuf* sb, float x, Fmt f) {
    char buf[48];
    if (isnan(x)) snprintf(buf, sizeof buf, "nan");
    else if (isinf(x)) snprintf(buf, sizeof buf, x > 0 ? "inf" : "-inf");
    else if (f.integral) snprintf(buf, sizeof buf, "%.0f.", (double)x);
    else if (f.sci) snprintf(buf, sizeof buf, "%.4e", (double)x);
    else snprintf(buf, sizeof buf, "%.4f", (double)x);
    sb_puts(sb, buf);
}

static void fmtLevel(StrBuf* sb, const Tensor* t, int depth, int64_t base, int indent, Fmt f) {
    if (depth == t->ndim) {
        fmtNumber(sb, t->data[base], f);
        return;
    }
    int64_t n = t->shape[depth];
    int64_t stride = 1;
    for (int d = depth + 1; d < t->ndim; d++) stride *= t->shape[d];
    bool summarize = t->size > 1000 && n > 6;
    sb_puts(sb, "[");
    for (int64_t i = 0; i < n; i++) {
        if (summarize && i == 3) {
            sb_puts(sb, depth == t->ndim - 1 ? "..., " : "...,\n");
            if (depth != t->ndim - 1) for (int s = 0; s < indent + 1; s++) sb_puts(sb, " ");
            i = n - 3;
        }
        fmtLevel(sb, t, depth + 1, base + i * stride, indent + 1, f);
        if (i < n - 1) {
            if (depth == t->ndim - 1) {
                sb_puts(sb, ", ");
            } else {
                sb_puts(sb, ",");
                for (int k = depth; k < t->ndim - 1; k++) sb_puts(sb, "\n");
                for (int s = 0; s < indent + 1; s++) sb_puts(sb, " ");
            }
        }
    }
    sb_puts(sb, "]");
}

NATIVE(t_repr) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "repr", &t)) return false;
    Fmt f = {true, false};
    float maxAbs = 0, minAbs = INFINITY;
    for (int64_t i = 0; i < t->size; i++) {
        float x = t->data[i];
        if (!isfinite(x)) continue;
        if (x != floorf(x) || fabsf(x) >= 1e8f) f.integral = false;
        float a = fabsf(x);
        if (a > maxAbs) maxAbs = a;
        if (a > 0 && a < minAbs) minAbs = a;
    }
    if (!f.integral && (maxAbs >= 1e6f || (minAbs < 1e-4f && minAbs > 0))) f.sci = true;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "tensor(");
    if (t->size == 0) {
        char s[96];
        shapeText(t, s, sizeof s);
        sb_puts(&sb, "[], shape=");
        sb_puts(&sb, s);
    } else {
        fmtLevel(&sb, t, 0, 0, 7, f);
    }
    sb_puts(&sb, ")");
    ObjString* s = copyString(sb.data, sb.length);
    free(sb.data);
    RETURN(OBJ_VAL(s));
}

/* properties */
NATIVE(t_shape) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "shape", &t)) return false;
    Value items[TMAXDIM];
    for (int i = 0; i < t->ndim; i++) items[i] = INT_VAL(t->shape[i]);
    RETURN(OBJ_VAL(newTuple(t->ndim, items)));
}

NATIVE(t_ndim) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "ndim", &t)) return false;
    RETURN(INT_VAL(t->ndim));
}

NATIVE(t_size) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "size", &t)) return false;
    RETURN(INT_VAL(t->size));
}

NATIVE(t_T) {
    UNUSED;
    Tensor* t;
    if (!argTensor(args[0], "T", &t)) return false;
    int perm[TMAXDIM];
    for (int i = 0; i < t->ndim; i++) perm[i] = t->ndim - 1 - i;
    return permuted(args[0], perm, result);
}

/* ------------------------------------------------------------------ */
/* convolution and pooling (NCHW)                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t n, c, h, w, o, kh, kw, oh, ow, stride, pad;
} ConvDims;

static bool convDims(const Tensor* x, const Tensor* w, int64_t stride, int64_t pad, ConvDims* d) {
    if (x->ndim != 4 || w->ndim != 4) return vm_raise(vm.valueError, "conv2d needs x (N, C, H, W) and w (O, C, KH, KW)");
    if (x->shape[1] != w->shape[1]) return vm_raise(vm.valueError, "conv2d: x has %lld channels, w expects %lld",
                                                    (long long)x->shape[1], (long long)w->shape[1]);
    if (stride < 1 || pad < 0) return vm_raise(vm.valueError, "conv2d needs stride >= 1 and padding >= 0");
    d->n = x->shape[0]; d->c = x->shape[1]; d->h = x->shape[2]; d->w = x->shape[3];
    d->o = w->shape[0]; d->kh = w->shape[2]; d->kw = w->shape[3];
    d->stride = stride; d->pad = pad;
    d->oh = (d->h + 2 * pad - d->kh) / stride + 1;
    d->ow = (d->w + 2 * pad - d->kw) / stride + 1;
    if (d->oh <= 0 || d->ow <= 0) return vm_raise(vm.valueError, "conv2d: the kernel is larger than the padded input");
    return true;
}

/* cols (C*KH*KW, OH*OW) from one image (C, H, W) */
static void im2col(const float* img, const ConvDims* d, float* cols) {
    int64_t L = d->oh * d->ow;
    for (int64_t c = 0; c < d->c; c++)
        for (int64_t ki = 0; ki < d->kh; ki++)
            for (int64_t kj = 0; kj < d->kw; kj++) {
                float* row = cols + ((c * d->kh + ki) * d->kw + kj) * L;
                for (int64_t y = 0; y < d->oh; y++) {
                    int64_t iy = y * d->stride - d->pad + ki;
                    for (int64_t x = 0; x < d->ow; x++) {
                        int64_t ix = x * d->stride - d->pad + kj;
                        row[y * d->ow + x] = (iy >= 0 && iy < d->h && ix >= 0 && ix < d->w)
                                                 ? img[(c * d->h + iy) * d->w + ix] : 0.0f;
                    }
                }
            }
}

/* adds cols back into an image (the gradient of im2col) */
static void col2im(const float* cols, const ConvDims* d, float* img) {
    int64_t L = d->oh * d->ow;
    for (int64_t c = 0; c < d->c; c++)
        for (int64_t ki = 0; ki < d->kh; ki++)
            for (int64_t kj = 0; kj < d->kw; kj++) {
                const float* row = cols + ((c * d->kh + ki) * d->kw + kj) * L;
                for (int64_t y = 0; y < d->oh; y++) {
                    int64_t iy = y * d->stride - d->pad + ki;
                    if (iy < 0 || iy >= d->h) continue;
                    for (int64_t x = 0; x < d->ow; x++) {
                        int64_t ix = x * d->stride - d->pad + kj;
                        if (ix >= 0 && ix < d->w) img[(c * d->h + iy) * d->w + ix] += row[y * d->ow + x];
                    }
                }
            }
}

static bool convArgs(int argc, Value* args, int first, int64_t* stride, int64_t* pad) {
    Value sv = argOr(argc, args, first, "stride", INT_VAL(1)), pv = argOr(argc, args, first + 1, "padding", INT_VAL(0));
    if (!IS_INT(sv) || !IS_INT(pv)) return vm_raise(vm.typeError, "stride and padding are ints");
    *stride = AS_INT(sv);
    *pad = AS_INT(pv);
    return true;
}

/* conv2d(x, w, b=nil, stride=1, padding=0) */
NATIVE(n_conv2d) {
    Tensor *x, *w, *b = NULL;
    if (!argTensor(args[0], "conv2d", &x) || !argTensor(args[1], "conv2d", &w)) return false;
    Value bv = argOr(argc, args, 2, "bias", NIL_VAL);
    if (!IS_NIL(bv) && !argTensor(bv, "conv2d bias", &b)) return false;
    int64_t stride, pad;
    if (!convArgs(argc, args, 3, &stride, &pad)) return false;
    ConvDims d;
    if (!convDims(x, w, stride, pad, &d)) return false;
    if (b && b->size != d.o) return vm_raise(vm.valueError, "conv2d: the bias needs %lld values", (long long)d.o);
    int64_t shape[4] = {d.n, d.o, d.oh, d.ow};
    Value ov;
    Tensor* o;
    if (!newTensor(4, shape, &ov, &o)) return false;
    int64_t K = d.c * d.kh * d.kw, L = d.oh * d.ow;
    float* cols = (float*)malloc(sizeof(float) * (size_t)(K * L));
    for (int64_t i = 0; i < d.n; i++) {
        im2col(x->data + i * d.c * d.h * d.w, &d, cols);
        float* out = o->data + i * d.o * L;
        gemm(w->data, cols, out, d.o, K, L);
        if (b)
            for (int64_t oc = 0; oc < d.o; oc++)
                for (int64_t j = 0; j < L; j++) out[oc * L + j] += b->data[oc];
    }
    free(cols);
    RETURN(ov);
}

/* conv2d_backward(x, w, grad, stride=1, padding=0) -> (dx, dw, db) */
NATIVE(n_conv2d_backward) {
    Tensor *x, *w, *g;
    if (!argTensor(args[0], "conv2d_backward", &x) || !argTensor(args[1], "conv2d_backward", &w) ||
        !argTensor(args[2], "conv2d_backward", &g))
        return false;
    int64_t stride, pad;
    if (!convArgs(argc, args, 3, &stride, &pad)) return false;
    ConvDims d;
    if (!convDims(x, w, stride, pad, &d)) return false;
    if (g->ndim != 4 || g->shape[0] != d.n || g->shape[1] != d.o || g->shape[2] != d.oh || g->shape[3] != d.ow)
        return vm_raise(vm.valueError, "conv2d_backward: the gradient has the wrong shape");
    Value dxv, dwv, dbv;
    Tensor *dx, *dw, *db;
    if (!newLike(x, &dxv, &dx)) return false;
    vm_pushRoot(dxv);
    if (!newLike(w, &dwv, &dw)) { vm_popRoot(); return false; }
    vm_pushRoot(dwv);
    if (!newTensor(1, &d.o, &dbv, &db)) { vm_popRoot(); vm_popRoot(); return false; }
    vm_pushRoot(dbv);
    int64_t K = d.c * d.kh * d.kw, L = d.oh * d.ow;
    memset(dx->data, 0, sizeof(float) * (size_t)dx->size);
    memset(dw->data, 0, sizeof(float) * (size_t)dw->size);
    memset(db->data, 0, sizeof(float) * (size_t)db->size);
    float* cols = (float*)malloc(sizeof(float) * (size_t)(K * L));
    float* colsT = (float*)malloc(sizeof(float) * (size_t)(K * L));
    float* dcols = (float*)malloc(sizeof(float) * (size_t)(K * L));
    float* wT = (float*)malloc(sizeof(float) * (size_t)(K * d.o));
    float* tmp = (float*)malloc(sizeof(float) * (size_t)(d.o * K));
    for (int64_t oc = 0; oc < d.o; oc++)
        for (int64_t k = 0; k < K; k++) wT[k * d.o + oc] = w->data[oc * K + k];
    for (int64_t i = 0; i < d.n; i++) {
        const float* gi = g->data + i * d.o * L;
        for (int64_t oc = 0; oc < d.o; oc++)
            for (int64_t j = 0; j < L; j++) db->data[oc] += gi[oc * L + j];
        im2col(x->data + i * d.c * d.h * d.w, &d, cols);
        for (int64_t k = 0; k < K; k++)
            for (int64_t j = 0; j < L; j++) colsT[j * K + k] = cols[k * L + j];
        gemm(gi, colsT, tmp, d.o, L, K);   /* dW += g (O, L) @ cols^T (L, K) */
        for (int64_t k = 0; k < d.o * K; k++) dw->data[k] += tmp[k];
        gemm(wT, gi, dcols, K, d.o, L);    /* dcols = W^T (K, O) @ g (O, L) */
        col2im(dcols, &d, dx->data + i * d.c * d.h * d.w);
    }
    free(cols);
    free(colsT);
    free(dcols);
    free(wT);
    free(tmp);
    Value items[3] = {dxv, dwv, dbv};
    ObjTuple* tup = newTuple(3, items);
    vm_popRoot();
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(tup));
}

static bool poolArgs(int argc, Value* args, const Tensor* x, int64_t* k, int64_t* s, int64_t* oh, int64_t* ow) {
    if (x->ndim != 4) return vm_raise(vm.valueError, "max_pool2d needs x (N, C, H, W)");
    Value kv = argOr(argc, args, 1, "kernel", INT_VAL(2));
    if (!IS_INT(kv)) return vm_raise(vm.typeError, "the kernel size is an int");
    *k = AS_INT(kv);
    Value sv = argOr(argc, args, 2, "stride", kv);
    if (IS_NIL(sv)) sv = kv;
    if (!IS_INT(sv)) return vm_raise(vm.typeError, "the stride is an int");
    *s = AS_INT(sv);
    if (*k < 1 || *s < 1) return vm_raise(vm.valueError, "max_pool2d needs kernel and stride >= 1");
    *oh = (x->shape[2] - *k) / *s + 1;
    *ow = (x->shape[3] - *k) / *s + 1;
    if (*oh <= 0 || *ow <= 0) return vm_raise(vm.valueError, "max_pool2d: the kernel is larger than the input");
    return true;
}

/* max_pool2d(x, kernel=2, stride=kernel) */
NATIVE(n_max_pool2d) {
    Tensor* x;
    if (!argTensor(args[0], "max_pool2d", &x)) return false;
    int64_t k, s, oh, ow;
    if (!poolArgs(argc, args, x, &k, &s, &oh, &ow)) return false;
    int64_t n = x->shape[0], c = x->shape[1], h = x->shape[2], w = x->shape[3];
    int64_t shape[4] = {n, c, oh, ow};
    Value ov;
    Tensor* o;
    if (!newTensor(4, shape, &ov, &o)) return false;
    for (int64_t p = 0; p < n * c; p++) {
        const float* img = x->data + p * h * w;
        float* out = o->data + p * oh * ow;
        for (int64_t y = 0; y < oh; y++)
            for (int64_t xx = 0; xx < ow; xx++) {
                float m = -INFINITY;
                for (int64_t i = 0; i < k; i++)
                    for (int64_t j = 0; j < k; j++) {
                        float v = img[(y * s + i) * w + xx * s + j];
                        if (v > m) m = v;
                    }
                out[y * ow + xx] = m;
            }
    }
    RETURN(ov);
}

/* max_pool2d_backward(x, grad, kernel=2, stride=kernel): the gradient goes to each window's maximum */
NATIVE(n_max_pool2d_backward) {
    Tensor *x, *g;
    if (!argTensor(args[0], "max_pool2d_backward", &x) || !argTensor(args[1], "max_pool2d_backward", &g)) return false;
    Value rest[3] = {args[0], argOr(argc, args, 2, "kernel", INT_VAL(2)), argOr(argc, args, 3, "stride", NIL_VAL)};
    int64_t k, s, oh, ow;
    if (!poolArgs(3, rest, x, &k, &s, &oh, &ow)) return false;
    int64_t n = x->shape[0], c = x->shape[1], h = x->shape[2], w = x->shape[3];
    if (g->size != n * c * oh * ow) return vm_raise(vm.valueError, "max_pool2d_backward: the gradient has the wrong shape");
    Value ov;
    Tensor* o;
    if (!newLike(x, &ov, &o)) return false;
    memset(o->data, 0, sizeof(float) * (size_t)o->size);
    for (int64_t p = 0; p < n * c; p++) {
        const float* img = x->data + p * h * w;
        const float* gp = g->data + p * oh * ow;
        float* dp = o->data + p * h * w;
        for (int64_t y = 0; y < oh; y++)
            for (int64_t xx = 0; xx < ow; xx++) {
                float m = -INFINITY;
                int64_t at = (y * s) * w + xx * s;
                for (int64_t i = 0; i < k; i++)
                    for (int64_t j = 0; j < k; j++) {
                        int64_t q = (y * s + i) * w + xx * s + j;
                        if (img[q] > m) {
                            m = img[q];
                            at = q;
                        }
                    }
                dp[at] += gp[y * ow + xx];
            }
    }
    RETURN(ov);
}

/* ------------------------------------------------------------------ */
/* save / load                                                         */
/* ------------------------------------------------------------------ */

#define TENSOR_MAGIC "CPTENSR1"

static bool writeAll(FILE* f, const void* p, size_t n) { return fwrite(p, 1, n, f) == n; }

static void putU32(unsigned char* b, uint32_t v) {
    for (int i = 0; i < 4; i++) b[i] = (unsigned char)(v >> (8 * i));
}

static uint32_t getU32(const unsigned char* b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* save(path, tensors): a tensor, or a dict of name -> tensor */
NATIVE(n_save) {
    UNUSED;
    ObjString* path;
    if (!argString(args[0], "save", 1, &path)) return false;
    Value obj = args[1];
    int count = 0;
    if (asTensor(obj)) count = 1;
    else if (IS_DICT(obj)) count = AS_DICT(obj)->table.count;
    else return vm_raise(vm.typeError, "save() takes a tensor or a dict of tensors");
    Table* tb = IS_DICT(obj) ? &AS_DICT(obj)->table : NULL;
    for (int i = 0; tb && i < tb->entryCount; i++) {
        Entry* e = &tb->entries[i];
        if (!e->live) continue;
        if (!IS_STRING(e->key) || !asTensor(e->value)) return vm_raise(vm.typeError, "save() takes a dict of str -> tensor");
    }
    FILE* f = fopen(path->chars, "wb");
    if (!f) return vm_raise(vm.ioError, "cannot write %s", path->chars);
    unsigned char b[4];
    bool ok = writeAll(f, TENSOR_MAGIC, 8);
    putU32(b, (uint32_t)count);
    ok = ok && writeAll(f, b, 4);
    for (int i = 0; ok && i < (tb ? tb->entryCount : 1); i++) {
        ObjString* name = NULL;
        Tensor* t;
        if (tb) {
            Entry* e = &tb->entries[i];
            if (!e->live) continue;
            name = AS_STRING(e->key);
            t = asTensor(e->value);
        } else {
            t = asTensor(obj);
        }
        putU32(b, name ? (uint32_t)name->length : 0);
        ok = ok && writeAll(f, b, 4);
        if (name) ok = ok && writeAll(f, name->chars, (size_t)name->length);
        putU32(b, (uint32_t)t->ndim);
        ok = ok && writeAll(f, b, 4);
        for (int d = 0; d < t->ndim && ok; d++) {
            putU32(b, (uint32_t)(t->shape[d] & 0xFFFFFFFF));
            ok = writeAll(f, b, 4);
            putU32(b, (uint32_t)((uint64_t)t->shape[d] >> 32));
            ok = ok && writeAll(f, b, 4);
        }
        for (int64_t k = 0; k < t->size && ok; k++) {
            uint32_t bits;
            memcpy(&bits, &t->data[k], 4);
            putU32(b, bits);
            ok = writeAll(f, b, 4);
        }
    }
    ok = (fclose(f) == 0) && ok;
    if (!ok) return vm_raise(vm.ioError, "could not write %s", path->chars);
    RETURN(NIL_VAL);
}

static bool readAll(FILE* f, void* p, size_t n) { return fread(p, 1, n, f) == n; }

/* load(path): what save() wrote (a tensor, or a dict) */
NATIVE(n_load) {
    UNUSED;
    ObjString* path;
    if (!argString(args[0], "load", 1, &path)) return false;
    FILE* f = fopen(path->chars, "rb");
    if (!f) return vm_raise(vm.ioError, "cannot read %s", path->chars);
    char magic[8];
    unsigned char b[8];
    if (!readAll(f, magic, 8) || memcmp(magic, TENSOR_MAGIC, 8) != 0 || !readAll(f, b, 4)) {
        fclose(f);
        return vm_raise(vm.valueError, "%s is not a tensor file", path->chars);
    }
    uint32_t count = getU32(b);
    ObjDict* d = newDict();
    vm_pushRoot(OBJ_VAL(d));
    Value single = NIL_VAL;
    bool ok = true;
    for (uint32_t i = 0; i < count && ok; i++) {
        ok = readAll(f, b, 4);
        uint32_t nameLen = ok ? getU32(b) : 0;
        if (nameLen > 1 << 20) ok = false;
        char* name = ok ? (char*)malloc(nameLen + 1) : NULL;
        if (ok && nameLen) ok = readAll(f, name, nameLen);
        if (name) name[nameLen] = '\0';
        uint32_t nd = 0;
        if (ok) ok = readAll(f, b, 4);
        if (ok) nd = getU32(b);
        if (nd > TMAXDIM) ok = false;
        int64_t shape[TMAXDIM];
        for (uint32_t k = 0; k < nd && ok; k++) {
            ok = readAll(f, b, 8);
            shape[k] = (int64_t)((uint64_t)getU32(b) | ((uint64_t)getU32(b + 4) << 32));
        }
        Value tv;
        Tensor* t;
        if (ok) ok = newTensor((int)nd, shape, &tv, &t);
        if (ok) {
            vm_pushRoot(tv);
            for (int64_t k = 0; k < t->size && ok; k++) {
                ok = readAll(f, b, 4);
                uint32_t bits = getU32(b);
                memcpy(&t->data[k], &bits, 4);
            }
            if (ok) {
                if (nameLen) {
                    ObjString* key = copyString(name, (int)nameLen);
                    vm_pushRoot(OBJ_VAL(key));
                    tableSet(&d->table, OBJ_VAL(key), tv);
                    vm_popRoot();
                } else {
                    single = tv;
                }
            }
            vm_popRoot();
        }
        free(name);
    }
    fclose(f);
    vm_popRoot();
    if (!ok) return vm_raise(vm.valueError, "%s is damaged or truncated", path->chars);
    if (count == 1 && !IS_NIL(single)) RETURN(single);
    RETURN(OBJ_VAL(d));
}

/* ------------------------------------------------------------------ */
/* module                                                              */
/* ------------------------------------------------------------------ */

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static ObjModule* initTensor(void) {
    seedRandom((uint64_t)time(NULL) ^ (uint64_t)clock());
    ObjModule* m = makeModule("tensor");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    tensorClass = defineNativeClass(g, "Tensor", NULL);
    vm_addObjRoot((Obj**)&tensorClass);
    Table* tm = &tensorClass->methods;
    static const struct { const char* name; NativeFn fn; int min, max; } methods[] = {
        {"__add__", t_add, 2, 2}, {"__radd__", t_add, 2, 2}, {"__sub__", t_sub, 2, 2}, {"__rsub__", t_rsub, 2, 2},
        {"__mul__", t_mul, 2, 2}, {"__rmul__", t_mul, 2, 2}, {"__truediv__", t_div, 2, 2},
        {"__rtruediv__", t_rdiv, 2, 2}, {"__pow__", t_pow, 2, 2}, {"__rpow__", t_rpow, 2, 2},
        {"__mod__", t_mod, 2, 2}, {"__matmul__", t_matmul, 2, 2}, {"__rmatmul__", t_rmatmul, 2, 2},
        {"__neg__", t_neg, 1, 1}, {"__abs__", t_abs, 1, 1}, {"__eq__", t_eq, 2, 2}, {"__ne__", t_ne, 2, 2},
        {"__lt__", t_lt, 2, 2}, {"__le__", t_le, 2, 2}, {"__gt__", t_gt, 2, 2}, {"__ge__", t_ge, 2, 2},
        {"__getitem__", t_getitem, 2, 2}, {"__setitem__", t_setitem, 3, 3}, {"__len__", t_len, 1, 1},
        {"__iter__", t_iter, 1, 1}, {"__repr__", t_repr, 1, 1}, {"__float__", t_item, 1, 1},
        {"__int__", t_int, 1, 1}, {"__bool__", t_bool, 1, 1},
        {"sum", t_sum, 1, 3}, {"mean", t_mean, 1, 3}, {"max", t_max, 1, 3}, {"min", t_min, 1, 3},
        {"prod", t_prod, 1, 3}, {"argmax", t_argmax, 1, 3}, {"argmin", t_argmin, 1, 3},
        {"exp", t_exp, 1, 1}, {"log", t_log, 1, 1}, {"sqrt", t_sqrt, 1, 1}, {"abs", t_abs, 1, 1},
        {"sin", t_sin, 1, 1}, {"cos", t_cos, 1, 1}, {"tan", t_tan, 1, 1}, {"tanh", t_tanh, 1, 1},
        {"sigmoid", t_sigmoid, 1, 1}, {"relu", t_relu, 1, 1}, {"sign", t_sign, 1, 1},
        {"floor", t_floor, 1, 1}, {"ceil", t_ceil, 1, 1}, {"round", t_round, 1, 1}, {"square", t_square, 1, 1},
        {"log1p", t_log1p, 1, 1}, {"gelu", t_gelu, 1, 1}, {"leaky_relu", t_leaky_relu, 1, 2},
        {"clip", t_clip, 1, 3}, {"reshape", t_reshape, 1, 1 + TMAXDIM}, {"view", t_reshape, 1, 1 + TMAXDIM},
        {"flatten", t_flatten, 1, 1}, {"transpose", t_transpose, 1, 1 + TMAXDIM},
        {"permute", t_transpose, 1, 1 + TMAXDIM}, {"swapaxes", t_swapaxes, 3, 3}, {"squeeze", t_squeeze, 1, 2},
        {"unsqueeze", t_unsqueeze, 2, 2}, {"broadcast_to", t_broadcast_to, 2, 1 + TMAXDIM},
        {"expand", t_broadcast_to, 2, 1 + TMAXDIM}, {"matmul", t_matmul, 2, 2}, {"dot", t_matmul, 2, 2},
        {"tolist", t_tolist, 1, 1}, {"item", t_item, 1, 1}, {"copy", t_copy, 1, 1}, {"clone", t_copy, 1, 1},
        {"add_", t_add_, 2, 3}, {"sub_", t_sub_, 2, 2}, {"mul_", t_mul_, 2, 2}, {"div_", t_div_, 2, 2},
        {"copy_", t_copy_, 2, 2}, {"fill_", t_fill_, 2, 2}, {"zero_", t_zero_, 1, 1},
        {NULL, NULL, 0, 0}};
    for (int i = 0; methods[i].name; i++) defineNative(tm, methods[i].name, methods[i].fn, methods[i].min, methods[i].max);
    tensorClass->hasTruth = true;
    defineProperty(tensorClass, "shape", t_shape, NULL);
    defineProperty(tensorClass, "ndim", t_ndim, NULL);
    defineProperty(tensorClass, "size", t_size, NULL);
    defineProperty(tensorClass, "T", t_T, NULL);
    static const struct { const char* name; NativeFn fn; int min, max; } funcs[] = {
        {"tensor", n_tensor, 1, 1}, {"array", n_tensor, 1, 1}, {"zeros", n_zeros, 0, TMAXDIM},
        {"ones", n_ones, 0, TMAXDIM}, {"full", n_full, 2, TMAXDIM + 1}, {"zeros_like", n_zeros_like, 1, 1},
        {"ones_like", n_ones_like, 1, 1}, {"arange", n_arange, 1, 3}, {"linspace", n_linspace, 3, 3},
        {"eye", n_eye, 1, 1}, {"seed", n_seed, 1, 1}, {"rand", n_rand, 0, TMAXDIM}, {"randn", n_randn, 0, TMAXDIM},
        {"randint", n_randint, 2, 2 + TMAXDIM}, {"permutation", n_permutation, 1, 1},
        {"maximum", n_maximum, 2, 2}, {"minimum", n_minimum, 2, 2}, {"atan2", n_atan2, 2, 2},
        {"where", n_where, 3, 3}, {"matmul", t_matmul, 2, 2}, {"concatenate", n_concatenate, 1, 2},
        {"cat", n_concatenate, 1, 2}, {"stack", n_stack, 1, 2}, {"sum_to", n_sum_to, 1, 1 + TMAXDIM},
        {"softmax", n_softmax, 1, 2}, {"log_softmax", n_log_softmax, 1, 2}, {"conv2d", n_conv2d, 2, 5},
        {"conv2d_backward", n_conv2d_backward, 3, 5}, {"max_pool2d", n_max_pool2d, 1, 3},
        {"max_pool2d_backward", n_max_pool2d_backward, 2, 4}, {"save", n_save, 2, 2}, {"load", n_load, 1, 1},
        {NULL, NULL, 0, 0}};
    for (int i = 0; funcs[i].name; i++) defineNative(g, funcs[i].name, funcs[i].fn, funcs[i].min, funcs[i].max);
    vm_pop();
    return m;
}

void registerTensor(void) {
    registerNativeModule("tensor", initTensor);
}
