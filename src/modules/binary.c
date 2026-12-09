/* Binary data for protocols and devices: struct (pack/unpack, as in Python), binascii
 * (crc32, crc_hqx, hexlify) and crc (any CRC-8/16/32 by parameters, COBS framing).
 * Byte strings are lists of ints 0..255; str arguments count as their UTF-8 bytes. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../vm.h"
#include "modules.h"

static ObjClass* structError;

static Value byteList(const unsigned char* data, size_t n) {
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (size_t i = 0; i < n; i++) listAppend(l, INT_VAL(data[i]));
    vm_popRoot();
    return OBJ_VAL(l);
}

/* ------------------------------------------------------------------ */
/* struct                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char code;
    int64_t count;   /* repeat count; for s and p the byte length */
} FmtItem;

typedef struct {
    bool native;     /* '@': native sizes and alignment */
    bool big;        /* big-endian */
    FmtItem items[256];
    int n;
} Format;

static int itemSize(const Format* f, char c) {
    switch (c) {
        case 'x': case 'c': case 'b': case 'B': case '?': case 's': case 'p': return 1;
        case 'h': case 'H': return f->native ? (int)sizeof(short) : 2;
        case 'i': case 'I': return f->native ? (int)sizeof(int) : 4;
        case 'l': case 'L': return f->native ? (int)sizeof(long) : 4;
        case 'q': case 'Q': return 8;
        case 'n': case 'N': return (int)sizeof(size_t);
        case 'P': return (int)sizeof(void*);
        case 'e': return 2;
        case 'f': return 4;
        case 'd': return 8;
        default: return 0;
    }
}

static bool parseFormat(Value v, Format* f) {
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "struct format must be a str, not %s", valueTypeName(v));
    const char* p = AS_CSTRING(v);
    f->native = true;
    f->big = false;
    f->n = 0;
    if (*p == '@') p++;
    else if (*p == '=' || *p == '<') { f->native = false; p++; }
    else if (*p == '>' || *p == '!') { f->native = false; f->big = true; p++; }
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') { p++; continue; }
        int64_t count = 1;
        bool hasCount = false;
        if (*p >= '0' && *p <= '9') {
            count = 0;
            while (*p >= '0' && *p <= '9') {
                count = count * 10 + (*p - '0');
                if (count > (1 << 24)) return vm_raise(structError, "total struct size too long");
                p++;
            }
            hasCount = true;
        }
        char c = *p++;
        if (!c) return vm_raise(structError, "repeat count given without format specifier");
        if (!itemSize(f, c) || (!f->native && (c == 'n' || c == 'N' || c == 'P')))
            return vm_raise(structError, "bad char in struct format");
        (void)hasCount;
        if (f->n == (int)(sizeof f->items / sizeof f->items[0])) return vm_raise(structError, "struct format too long");
        f->items[f->n].code = c;
        f->items[f->n].count = count;
        f->n++;
    }
    return true;
}

static int64_t alignUp(int64_t off, int a) { return a > 1 ? (off + a - 1) / a * a : off; }

static int64_t formatSize(const Format* f) {
    int64_t off = 0;
    for (int i = 0; i < f->n; i++) {
        char c = f->items[i].code;
        int sz = itemSize(f, c);
        if (f->native && c != 's' && c != 'p' && c != 'x' && c != 'c') off = alignUp(off, sz);
        off += (c == 's' || c == 'p') ? f->items[i].count : sz * f->items[i].count;
    }
    return off;
}

/* how many values a format takes or gives */
static int64_t formatValues(const Format* f) {
    int64_t n = 0;
    for (int i = 0; i < f->n; i++) {
        char c = f->items[i].code;
        if (c == 'x') continue;
        n += (c == 's' || c == 'p') ? 1 : f->items[i].count;
    }
    return n;
}

static void putUnsigned(unsigned char* p, uint64_t v, int size, bool big) {
    for (int k = 0; k < size; k++) {
        int shift = 8 * (big ? size - 1 - k : k);
        p[k] = (unsigned char)(v >> shift);
    }
}

static uint64_t getUnsigned(const unsigned char* p, int size, bool big) {
    uint64_t v = 0;
    for (int k = 0; k < size; k++) {
        int shift = 8 * (big ? size - 1 - k : k);
        v |= (uint64_t)p[k] << shift;
    }
    return v;
}

/* IEEE 754 half precision, round to nearest even */
static uint16_t toHalf(double d, bool* overflow) {
    float f = (float)d;
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int32_t exp = (int32_t)((x >> 23) & 0xff) - 127 + 15;
    uint32_t mant = x & 0x7fffff;
    *overflow = false;
    if (((x >> 23) & 0xff) == 0xff) return (uint16_t)(sign | 0x7c00 | (mant ? 0x200 : 0));   /* inf, nan */
    if (exp >= 31) {
        *overflow = true;
        return (uint16_t)(sign | 0x7c00);
    }
    if (exp <= 0) {   /* subnormal or zero */
        if (exp < -10) return (uint16_t)sign;
        mant |= 0x800000;
        uint32_t shift = (uint32_t)(14 - exp);
        uint32_t half = mant >> shift;
        uint32_t rem = mant & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rem > mid || (rem == mid && (half & 1))) half++;
        return (uint16_t)(sign | half);
    }
    uint32_t half = (uint32_t)(exp << 10) | (mant >> 13);
    uint32_t rem = mant & 0x1fff;
    if (rem > 0x1000 || (rem == 0x1000 && (half & 1))) half++;   /* may carry into the exponent: fine */
    if ((half & 0x7c00) == 0x7c00) *overflow = true;
    return (uint16_t)(sign | half);
}

static double fromHalf(uint16_t h) {
    int exp = (h >> 10) & 0x1f;
    int mant = h & 0x3ff;
    double v;
    if (exp == 0) v = ldexp(mant, -24);
    else if (exp == 31) v = mant ? NAN : INFINITY;
    else v = ldexp(mant + 1024, exp - 25);
    return (h & 0x8000) ? -v : v;
}

static bool packItem(const Format* f, char c, Value v, unsigned char* p) {
    int size = itemSize(f, c);
    bool big = f->big;
    switch (c) {
        case 'c': {
            unsigned char ch;
            if (IS_STRING(v) && AS_STRING(v)->length == 1) ch = (unsigned char)AS_CSTRING(v)[0];
            else if (IS_INT(v) && AS_INT(v) >= 0 && AS_INT(v) <= 255) ch = (unsigned char)AS_INT(v);
            else return vm_raise(structError, "char format requires a 1-character str or a byte");
            *p = ch;
            return true;
        }
        case '?':
            *p = isFalsey(v) ? 0 : 1;
            return true;
        case 'e': case 'f': case 'd': {
            double d;
            if (IS_FLOAT(v)) d = AS_FLOAT(v);
            else if (IS_INT(v)) d = (double)AS_INT(v);
            else if (IS_BOOL(v)) d = AS_BOOL(v);
            else return vm_raise(structError, "required argument is not a float");
            if (c == 'd') {
                uint64_t bits;
                memcpy(&bits, &d, 8);
                putUnsigned(p, bits, 8, big);
            } else if (c == 'f') {
                if (isfinite(d) && fabs(d) > 3.4028234663852886e38) return vm_raise(structError, "float too large to pack with f format");
                float fl = (float)d;
                uint32_t bits;
                memcpy(&bits, &fl, 4);
                putUnsigned(p, bits, 4, big);
            } else {
                bool overflow;
                uint16_t h = toHalf(d, &overflow);
                if (overflow && isfinite(d)) return vm_raise(structError, "float too large to pack with e format");
                putUnsigned(p, h, 2, big);
            }
            return true;
        }
        default: {
            int64_t x;
            if (IS_INT(v)) x = AS_INT(v);
            else if (IS_BOOL(v)) x = AS_BOOL(v);
            else return vm_raise(structError, "required argument is not an integer");
            bool isUnsigned = c == 'B' || c == 'H' || c == 'I' || c == 'L' || c == 'Q' || c == 'N' || c == 'P';
            if (size < 8) {
                int64_t lo = isUnsigned ? 0 : -((int64_t)1 << (8 * size - 1));
                int64_t hi = isUnsigned ? ((int64_t)1 << (8 * size)) - 1 : ((int64_t)1 << (8 * size - 1)) - 1;
                if (x < lo || x > hi)
                    return vm_raise(structError, "'%c' format requires %lld <= number <= %lld", c, (long long)lo, (long long)hi);
            } else if (isUnsigned && x < 0) {
                return vm_raise(structError, "'%c' format requires 0 <= number", c);
            }
            putUnsigned(p, (uint64_t)x, size, big);
            return true;
        }
    }
}

static Value unpackItem(const Format* f, char c, const unsigned char* p) {
    int size = itemSize(f, c);
    bool big = f->big;
    switch (c) {
        case 'c': {
            char s[2] = {(char)p[0], 0};
            if (p[0] < 0x80) return OBJ_VAL(copyString(s, 1));
            char u[4];
            int n = utf8Encode(p[0], u);   /* the byte as a code point (latin-1) */
            return OBJ_VAL(copyString(u, n));
        }
        case '?': return BOOL_VAL(p[0] != 0);
        case 'e': return FLOAT_VAL(fromHalf((uint16_t)getUnsigned(p, 2, big)));
        case 'f': {
            uint32_t bits = (uint32_t)getUnsigned(p, 4, big);
            float fl;
            memcpy(&fl, &bits, 4);
            return FLOAT_VAL((double)fl);
        }
        case 'd': {
            uint64_t bits = getUnsigned(p, 8, big);
            double d;
            memcpy(&d, &bits, 8);
            return FLOAT_VAL(d);
        }
        default: {
            uint64_t u = getUnsigned(p, size, big);
            bool isUnsigned = c == 'B' || c == 'H' || c == 'I' || c == 'L' || c == 'Q' || c == 'N' || c == 'P';
            if (isUnsigned) return (int64_t)u < 0 ? FLOAT_VAL((double)u) : INT_VAL((int64_t)u);
            if (size < 8 && (u >> (8 * size - 1)) & 1) u |= ~(uint64_t)0 << (8 * size);   /* sign extend */
            return INT_VAL((int64_t)u);
        }
    }
}

/* writes the values into buf (size bytes, zeroed) */
static bool packValues(const Format* f, Value* values, int64_t nvalues, unsigned char* buf) {
    int64_t need = formatValues(f);
    if (nvalues != need)
        return vm_raise(structError, "pack expected %lld items for packing (got %lld)", (long long)need, (long long)nvalues);
    int64_t off = 0, vi = 0;
    for (int i = 0; i < f->n; i++) {
        char c = f->items[i].code;
        int sz = itemSize(f, c);
        int64_t count = f->items[i].count;
        if (f->native && c != 's' && c != 'p' && c != 'x' && c != 'c') off = alignUp(off, sz);
        if (c == 'x') { off += count; continue; }
        if (c == 's' || c == 'p') {
            unsigned char* data;
            int len;
            if (!toByteBuffer(values[vi++], "pack()", &data, &len)) return false;
            if (c == 's') {
                memcpy(buf + off, data, (size_t)(len < count ? len : count));
            } else if (count > 0) {   /* pascal string: a length byte, then up to count-1 bytes */
                int64_t n = len < count - 1 ? len : count - 1;
                if (n > 255) n = 255;
                buf[off] = (unsigned char)n;
                memcpy(buf + off + 1, data, (size_t)n);
            }
            free(data);
            off += count;
            continue;
        }
        for (int64_t k = 0; k < count; k++) {
            if (!packItem(f, c, values[vi++], buf + off)) return false;
            off += sz;
        }
    }
    return true;
}

static bool unpackValues(const Format* f, const unsigned char* buf, Value* result) {
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    int64_t off = 0;
    for (int i = 0; i < f->n; i++) {
        char c = f->items[i].code;
        int sz = itemSize(f, c);
        int64_t count = f->items[i].count;
        if (f->native && c != 's' && c != 'p' && c != 'x' && c != 'c') off = alignUp(off, sz);
        if (c == 'x') { off += count; continue; }
        if (c == 's') {
            listAppend(out, byteList(buf + off, (size_t)count));
            off += count;
            continue;
        }
        if (c == 'p') {
            int64_t n = count > 0 ? buf[off] : 0;
            if (n > count - 1) n = count > 0 ? count - 1 : 0;
            listAppend(out, byteList(buf + off + 1, (size_t)n));
            off += count;
            continue;
        }
        for (int64_t k = 0; k < count; k++) {
            listAppend(out, unpackItem(f, c, buf + off));
            off += sz;
        }
    }
    *result = OBJ_VAL(newTuple(out->items.count, out->items.values));
    vm_popRoot();
    return true;
}

NATIVE(st_calcsize) {
    UNUSED;
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    RETURN(INT_VAL(formatSize(&f)));
}

/* pack(format, v1, v2, ...) -> list of byte ints */
NATIVE(st_pack) {
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    int64_t size = formatSize(&f);
    unsigned char* buf = (unsigned char*)calloc((size_t)(size > 0 ? size : 1), 1);
    if (!packValues(&f, args + 1, argc - 1, buf)) {
        free(buf);
        return false;
    }
    *result = byteList(buf, (size_t)size);
    free(buf);
    return true;
}

static bool bufferArg(Value v, unsigned char** data, int* len) { return toByteBuffer(v, "unpack()", data, len); }

/* unpack(format, data) -> tuple; data must be exactly calcsize(format) bytes */
NATIVE(st_unpack) {
    UNUSED;
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    unsigned char* data;
    int len;
    if (!bufferArg(args[1], &data, &len)) return false;
    int64_t size = formatSize(&f);
    if (len != size) {
        free(data);
        return vm_raise(structError, "unpack requires a buffer of %lld bytes", (long long)size);
    }
    bool ok = unpackValues(&f, data, result);
    free(data);
    return ok;
}

/* unpack_from(format, data, offset=0) */
NATIVE(st_unpack_from) {
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    int64_t offset = 0;
    if (argc > 2) {
        if (!IS_INT(args[2])) return vm_raise(vm.typeError, "offset must be an int");
        offset = AS_INT(args[2]);
    }
    unsigned char* data;
    int len;
    if (!bufferArg(args[1], &data, &len)) return false;
    if (offset < 0) offset += len;
    int64_t size = formatSize(&f);
    if (offset < 0 || offset + size > len) {
        free(data);
        return vm_raise(structError, "unpack_from requires a buffer of at least %lld bytes for unpacking %lld bytes at offset %lld (actual buffer size is %d)",
                        (long long)(offset + size), (long long)size, (long long)offset, len);
    }
    bool ok = unpackValues(&f, data + offset, result);
    free(data);
    return ok;
}

/* pack_into(format, buffer_list, offset, v1, ...): writes into a list of byte ints in place */
NATIVE(st_pack_into) {
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    if (!IS_LIST(args[1])) return vm_raise(vm.typeError, "pack_into() needs a list of byte ints to write into");
    if (!IS_INT(args[2])) return vm_raise(vm.typeError, "offset must be an int");
    ObjList* target = AS_LIST(args[1]);
    int64_t offset = AS_INT(args[2]);
    if (offset < 0) offset += target->items.count;
    int64_t size = formatSize(&f);
    if (offset < 0 || offset + size > target->items.count)
        return vm_raise(structError, "pack_into requires a buffer of at least %lld bytes for packing %lld bytes at offset %lld (actual buffer size is %d)",
                        (long long)(offset + size), (long long)size, (long long)offset, target->items.count);
    unsigned char* buf = (unsigned char*)calloc((size_t)(size > 0 ? size : 1), 1);
    if (!packValues(&f, args + 3, argc - 3, buf)) {
        free(buf);
        return false;
    }
    for (int64_t i = 0; i < size; i++) target->items.values[offset + i] = INT_VAL(buf[i]);
    free(buf);
    RETURN(NIL_VAL);
}

/* iter_unpack(format, data) -> list of tuples, one per record */
NATIVE(st_iter_unpack) {
    UNUSED;
    Format f;
    if (!parseFormat(args[0], &f)) return false;
    int64_t size = formatSize(&f);
    if (size == 0) return vm_raise(structError, "cannot iteratively unpack with a struct of length 0");
    unsigned char* data;
    int len;
    if (!bufferArg(args[1], &data, &len)) return false;
    if (len % size != 0) {
        free(data);
        return vm_raise(structError, "iterative unpacking requires a buffer of a multiple of %lld bytes", (long long)size);
    }
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    bool ok = true;
    for (int64_t off = 0; off < len && ok; off += size) {
        Value t;
        ok = unpackValues(&f, data + off, &t);
        if (ok) listAppend(out, t);
    }
    vm_popRoot();
    free(data);
    if (!ok) return false;
    RETURN(OBJ_VAL(out));
}

/* ------------------------------------------------------------------ */
/* CRCs                                                                */
/* ------------------------------------------------------------------ */

static uint64_t reflect(uint64_t v, int width) {
    uint64_t r = 0;
    for (int i = 0; i < width; i++)
        if (v & ((uint64_t)1 << i)) r |= (uint64_t)1 << (width - 1 - i);
    return r;
}

/* the textbook CRC: width, poly, init, refin, refout, xorout (as in the CRC catalogue) */
static uint64_t crcCompute(const unsigned char* data, int len, int width, uint64_t poly, uint64_t init, bool refin,
                           bool refout, uint64_t xorout) {
    uint64_t mask = width == 64 ? ~(uint64_t)0 : (((uint64_t)1 << width) - 1);
    uint64_t top = (uint64_t)1 << (width - 1);
    uint64_t crc = init & mask;
    for (int i = 0; i < len; i++) {
        uint64_t b = refin ? reflect(data[i], 8) : data[i];
        if (width >= 8) {
            crc ^= b << (width - 8);
            for (int k = 0; k < 8; k++) crc = (crc & top) ? ((crc << 1) ^ poly) & mask : (crc << 1) & mask;
        } else {
            for (int k = 7; k >= 0; k--) {
                uint64_t bit = ((b >> k) & 1) ^ ((crc >> (width - 1)) & 1);
                crc = ((crc << 1) & mask) ^ (bit ? poly : 0);
            }
        }
    }
    if (refout) crc = reflect(crc, width);
    return (crc ^ xorout) & mask;
}

static bool intParam(Value v, const char* name, uint64_t* out) {
    if (!IS_INT(v)) return vm_raise(vm.typeError, "crc(): %s must be an int", name);
    *out = (uint64_t)AS_INT(v);
    return true;
}

/* crc._compute(data, width, poly, init, refin, refout, xorout) */
NATIVE(crc_compute) {
    UNUSED;
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "crc()", &data, &len)) return false;
    uint64_t width, poly, init, xorout;
    if (!intParam(args[1], "width", &width) || !intParam(args[2], "poly", &poly) || !intParam(args[3], "init", &init) ||
        !intParam(args[6], "xorout", &xorout)) {
        free(data);
        return false;
    }
    if (width < 1 || width > 64) {
        free(data);
        return vm_raise(vm.valueError, "crc(): width must be 1..64");
    }
    uint64_t r = crcCompute(data, len, (int)width, poly, init, !isFalsey(args[4]), !isFalsey(args[5]), xorout);
    free(data);
    RETURN((int64_t)r < 0 ? FLOAT_VAL((double)r) : INT_VAL((int64_t)r));
}

/* binascii.crc32(data, value=0): zlib's CRC-32, continued from value */
NATIVE(ba_crc32) {
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "crc32()", &data, &len)) return false;
    uint32_t start = argc > 1 && IS_INT(args[1]) ? (uint32_t)AS_INT(args[1]) : 0;
    uint32_t crc = ~start;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1));
    }
    free(data);
    RETURN(INT_VAL((int64_t)(uint32_t)~crc));
}

/* binascii.crc_hqx(data, value): CRC-CCITT (XModem when value is 0) */
NATIVE(ba_crc_hqx) {
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "crc_hqx()", &data, &len)) return false;
    uint64_t r = crcCompute(data, len, 16, 0x1021, argc > 1 && IS_INT(args[1]) ? (uint64_t)AS_INT(args[1]) : 0, false, false, 0);
    free(data);
    RETURN(INT_VAL((int64_t)r));
}

/* binascii.hexlify(data, sep="") -> hex str */
NATIVE(ba_hexlify) {
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "hexlify()", &data, &len)) return false;
    const char* sep = argc > 1 && IS_STRING(args[1]) ? AS_CSTRING(args[1]) : "";
    size_t seplen = strlen(sep);
    size_t cap = (size_t)len * (2 + seplen) + 1;
    char* out = (char*)malloc(cap);
    size_t n = 0;
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < len; i++) {
        if (i && seplen) { memcpy(out + n, sep, seplen); n += seplen; }
        out[n++] = hex[data[i] >> 4];
        out[n++] = hex[data[i] & 15];
    }
    free(data);
    ObjString* s = copyString(out, (int)n);
    free(out);
    RETURN(OBJ_VAL(s));
}

static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* binascii.unhexlify("a1b2") -> [161, 178]; spaces between bytes are allowed */
NATIVE(ba_unhexlify) {
    UNUSED;
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "unhexlify() needs a str of hex digits");
    ObjString* s = AS_STRING(args[0]);
    unsigned char* out = (unsigned char*)malloc((size_t)s->length / 2 + 1);
    int n = 0, pending = -1;
    for (int i = 0; i < s->length; i++) {
        char c = s->chars[i];
        if (c == ' ' || c == ':' || c == '-' || c == '\n' || c == '\t') {
            if (pending >= 0) { free(out); return vm_raise(vm.valueError, "odd-length hex group"); }
            continue;
        }
        int d = hexDigit(c);
        if (d < 0) { free(out); return vm_raise(vm.valueError, "non-hexadecimal digit found"); }
        if (pending < 0) pending = d;
        else { out[n++] = (unsigned char)(pending * 16 + d); pending = -1; }
    }
    if (pending >= 0) { free(out); return vm_raise(vm.valueError, "odd-length string"); }
    *result = byteList(out, (size_t)n);
    free(out);
    return true;
}

/* ------------------------------------------------------------------ */
/* COBS framing: no zero bytes inside a frame, so 0 can end it          */
/* ------------------------------------------------------------------ */

NATIVE(crc_cobs_encode) {
    UNUSED;
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "cobs_encode()", &data, &len)) return false;
    unsigned char* out = (unsigned char*)malloc((size_t)len + (size_t)len / 254 + 2);
    int code_at = 0, n = 1;
    unsigned char code = 1;
    for (int i = 0; i < len; i++) {
        if (data[i] == 0) {
            out[code_at] = code;
            code_at = n++;
            code = 1;
        } else {
            out[n++] = data[i];
            if (++code == 0xFF) {
                out[code_at] = code;
                code_at = n++;
                code = 1;
            }
        }
    }
    out[code_at] = code;
    free(data);
    *result = byteList(out, (size_t)n);
    free(out);
    return true;
}

NATIVE(crc_cobs_decode) {
    UNUSED;
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[0], "cobs_decode()", &data, &len)) return false;
    if (len > 0 && data[len - 1] == 0) len--;   /* a trailing frame delimiter */
    unsigned char* out = (unsigned char*)malloc((size_t)len + 1);
    int n = 0;
    for (int i = 0; i < len;) {
        int code = data[i++];
        if (code == 0 || i + code - 1 > len) {
            free(data);
            free(out);
            return vm_raise(vm.valueError, "invalid COBS data");
        }
        for (int k = 1; k < code; k++) out[n++] = data[i++];
        if (code < 0xFF && i < len) out[n++] = 0;
    }
    free(data);
    *result = byteList(out, (size_t)n);
    free(out);
    return true;
}

/* ------------------------------------------------------------------ */
/* modules                                                             */
/* ------------------------------------------------------------------ */

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static ObjModule* initStruct(void) {
    ObjModule* m = makeModule("struct");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    structError = defineNativeClass(g, "error", vm.errorClass);
    vm_addObjRoot((Obj**)&structError);
    defineNative(g, "calcsize", st_calcsize, 1, 1);
    defineNative(g, "pack", st_pack, 1, -1);
    defineNative(g, "unpack", st_unpack, 2, 2);
    defineNative(g, "unpack_from", st_unpack_from, 2, 3);
    defineNative(g, "pack_into", st_pack_into, 3, -1);
    defineNative(g, "iter_unpack", st_iter_unpack, 2, 2);
    vm_pop();
    return m;
}

static ObjModule* initBinascii(void) {
    ObjModule* m = makeModule("binascii");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    defineNative(g, "crc32", ba_crc32, 1, 2);
    defineNative(g, "crc_hqx", ba_crc_hqx, 2, 2);
    defineNative(g, "hexlify", ba_hexlify, 1, 2);
    defineNative(g, "b2a_hex", ba_hexlify, 1, 2);
    defineNative(g, "unhexlify", ba_unhexlify, 1, 1);
    defineNative(g, "a2b_hex", ba_unhexlify, 1, 1);
    vm_pop();
    return m;
}

static ObjModule* initCrc(void) {
    ObjModule* m = makeModule("crc");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    defineNative(g, "_compute", crc_compute, 7, 7);
    defineNative(g, "cobs_encode", crc_cobs_encode, 1, 1);
    defineNative(g, "cobs_decode", crc_cobs_decode, 1, 1);
    vm_pop();
    return m;
}

void registerBinary(void) {
    registerNativeModule("struct", initStruct);
    registerNativeModule("binascii", initBinascii);
    registerNativeModule("crc", initCrc);
}
